#include <common.h>
#include <stdatomic.h>

enum {
  PAGE_SHIFT = 12,
  PAGE_BYTES = 1 << PAGE_SHIFT,
  MAX_SHIFT = 24,
  MAX_ORDER = MAX_SHIFT - PAGE_SHIFT,
  MIN_SHIFT = 3,
  NCPU = 8,
  // M5's per-shard budget, here measured in whole physical pages.
  CACHE_PAGES = 65536 / PAGE_BYTES,
  PAGE_BATCH = CACHE_PAGES / 2,
};

typedef struct FreeNode {
  struct FreeNode *next;
} FreeNode;

_Static_assert(sizeof(FreeNode) <= (1 << MIN_SHIFT),
               "smallest slot must fit next");

// M5's test-and-test-and-set lock. L1 enables TRM and MPE only.
typedef struct {
  atomic_int held;
} SpinLock;

static void spin_lock(SpinLock *lock) {
  for (;;) {
    if (!atomic_load_explicit(&lock->held, memory_order_relaxed) &&
        !atomic_exchange_explicit(&lock->held, 1, memory_order_acquire))
      return;
#if defined(__i386__) || defined(__x86_64__)
    __asm__ volatile("pause");
#endif
  }
}

static void spin_unlock(SpinLock *lock) {
  atomic_store_explicit(&lock->held, 0, memory_order_release);
}

// 定义页面
// 用于物理内存管理，buddy 分配器和 slab 分配器的页面描述符
// 用链表组织，包含空闲槽的链表，活跃槽的数量，空闲块的阶，位移和所有者信息
// shift 表示页面中槽的大小，owner 表示拥有该页面的 CPU
// free_order 标识页面是否为空闲块的头部，空闲块的大小
typedef struct Page {
  struct Page *prev, *next; // Links for buddy, CPU cache, or partial slabs
  FreeNode *holes;          // Freed slots in the already-issued part of a slab
  uint16_t
      live; // Number of slots in use on this page (0 for free buddy blocks)
  uint8_t free_order;   // Under buddy_lock: order + 1 on free heads, else 0
  uint8_t shift, owner; // Immutable while any allocation on this page lives
} Page;

// 定义分片
// 每个 CPU 拥有一个分片，包含一个自旋锁、一个部分 slab
// 链表、一个缓存链表和一个缓存计数器 分片用于减少锁竞争，提高并发性能
typedef struct {
  SpinLock lock; // 自旋锁，用于保护分片的状态
  Page *partial[PAGE_SHIFT - MIN_SHIFT]; // 部分 slab 链表，按槽大小索引
  Page *cache;     // 缓存链表，用于存储空闲页面
  unsigned cached; // 缓存计数器，表示缓存链表中页面的数量
} __attribute__((aligned(64))) Shard;

static Shard shards[NCPU];  // 每个 CPU 拥有一个分片
static SpinLock buddy_lock; // 自旋锁，用于保护 buddy 分配器的状态
static Page *free_blocks[MAX_ORDER +
                         1]; // 空闲块链表，按阶索引，表示每个阶的空闲块链表头部
static Page *pages;                  // Descriptor array inside the AM heap
static uintptr_t first_pfn, end_pfn; // 标识符，表示物理页帧号的范围

// 计算页面的页帧号
static uintptr_t page_number(Page *page) {
  return first_pfn + (size_t)(page - pages);
}

// 将页帧号转为页面地址
static void *page_address(Page *page) {
  return (void *)(page_number(page) << PAGE_SHIFT);
}

// 将页面链接到链表头部
static void link_page(Page **head, Page *page) {
  page->next = *head;
  page->prev = NULL;
  if (*head)
    (*head)->prev = page;
  *head = page;
}

// 从链表中移除页面
static void unlink_page(Page **head, Page *page) {
  if (page->prev)
    page->prev->next = page->next;
  else
    *head = page->next;
  if (page->next)
    page->next->prev = page->prev;
}

// 将页面发布到空闲块链表中，表示该页面的空闲阶为 order + 1
static void publish_block(Page *page, unsigned order) {
  page->free_order = order + 1;
  link_page(&free_blocks[order], page);
}

// Buddy helpers run under buddy_lock (or at single-CPU boot).
// 从空闲块链表取一个指定阶的空闲块，如果没有找到更高阶的空闲块，则返回 NULL
static Page *take_block(unsigned order) {
  unsigned found = order;
  while (found <= MAX_ORDER && !free_blocks[found])
    found++;
  if (found > MAX_ORDER)
    return NULL;
  // 取出空闲块链表中的页面，并将其从链表中移除
  Page *page = free_blocks[found];
  unlink_page(&free_blocks[found], page);
  page->free_order = 0;
  // 高于 order 且低于 found
  // 的阶的空闲块需要拆分成更小的块，并发布到空闲块链表中
  while (found > order) {
    found--;
    publish_block(page + (1u << found), found);
  }
  return page;
}

// 将页面归还到空闲块链表中，并尝试与其伙伴页面合并成更大的块
static void return_block(Page *page, unsigned order) {
  uintptr_t pfn = page_number(page);
  // 计算伙伴页面的页帧号，如果伙伴页面在空闲块链表中，则将其从链表中移除，并尝试继续合并
  while (order < MAX_ORDER) {
    // 计算伙伴页面的页帧号
    uintptr_t other = pfn ^ (1u << order);
    if (other < first_pfn || other >= end_pfn)
      break;
    // 检查伙伴页面是否为空闲块
    Page *buddy = &pages[other - first_pfn];
    // 如果伙伴页面的空闲阶不等于 order + 1，则不能合并，退出循环
    if (buddy->free_order != order + 1)
      break;
    // 将伙伴页面从空闲块链表中移除，并尝试继续合并
    unlink_page(&free_blocks[order], buddy);
    buddy->free_order = 0;
    // 计算新的页帧号和页面地址，继续尝试合并
    if (other < pfn) {
      pfn = other;
      page = buddy;
    }
    order++;
  }
  publish_block(page, order);
}

// The only nested lock order is shard -> buddy. Refill and trim one batch
// per acquisition, just as M5 moves free nodes between bins and pools.
// 从分片的缓存中取出一个页面，如果缓存为空，则从 buddy
// 分配器中获取一批页面，并将其加入缓存
static Page *take_page(Shard *shard) {
  if (!shard->cache) {
    spin_lock(&buddy_lock);
    // 取出一批页面，并将其加入分片的缓存链表中
    for (unsigned i = 0; i < PAGE_BATCH; i++) {
      Page *page = take_block(0);
      if (!page)
        break;
      page->next = shard->cache;
      shard->cache = page;
      shard->cached++;
    }
    spin_unlock(&buddy_lock);
  }
  Page *page = shard->cache;
  if (page) {
    shard->cache = page->next;
    shard->cached--;
  }
  return page;
}

// 修剪分片的缓存，保留指定数量的页面
static void trim_cache(Shard *shard, unsigned keep) {
  spin_lock(&buddy_lock);
  while (shard->cached > keep) {
    Page *page = shard->cache;
    shard->cache = page->next;
    shard->cached--;
    return_block(page, 0);
  }
  spin_unlock(&buddy_lock);
}

// 将页面归还到分片的缓存中，如果缓存超过指定数量，则将多余的页面归还到 buddy
// 分配器中
static void return_page(Shard *shard, Page *page) {
  page->next = shard->cache;
  shard->cache = page;
  if (++shard->cached > CACHE_PAGES)
    trim_cache(shard, PAGE_BATCH);
}

// Each non-full, non-empty slab appears once on its owner's partial list.
// 给定分片和
// CPU，分配一个指定大小的槽，如果没有可用的槽，则从分片的缓存中获取一个页面，并将其拆分成多个槽
static void *alloc_slot(Shard *shard, unsigned cpu, unsigned shift) {
  // 计算槽的大小和页面的索引
  Page **partial = &shard->partial[shift - MIN_SHIFT];
  Page *page = *partial;
  // 如果没有可用的页面，则从分片的缓存中获取一个页面，并将其拆分成多个槽
  if (!page) {
    page = take_page(shard);
    if (!page)
      return NULL;
    // 初始化页面的元数据，包括所有者、槽大小、空闲槽链表和活跃槽计数器
    page->owner = cpu;
    page->shift = shift;
    page->holes = NULL;
    page->live = 0;
    link_page(partial, page);
  }
  // 分配一个槽，如果页面中有空闲槽，则从空闲槽链表中取出一个槽，否则从页面的前缀中分配一个新的槽
  void *ptr;
  if (page->holes) {
    ptr = page->holes;
    page->holes = page->holes->next;
  } else {
    // No holes: the live slots form a prefix of the page.
    ptr = (char *)page_address(page) + (page->live << shift);
  }
  // 增加页面的活跃槽计数器，如果页面已经满了，则将其从部分 slab 链表中移除
  if (++page->live == (PAGE_BYTES >> shift))
    unlink_page(partial, page);
  return ptr;
}

// 分配一个指定大小的槽，如果没有可用的槽，则从 buddy
// 分配器中获取一个页面，并将其拆分成多个槽
static void *alloc_local(unsigned cpu, unsigned shift) {
  Shard *shard = &shards[cpu];
  spin_lock(&shard->lock);
  void *ptr = NULL;
  // 若 shift 小于 PAGE_SHIFT，则从分片的部分 slab 链表中分配一个槽，否则从
  // buddy 分配器中获取一个页面，并将其拆分成多个槽
  if (shift < PAGE_SHIFT) {
    ptr = alloc_slot(shard, cpu, shift);
  } else {
    // 从 buddy 分配器中获取一个页面，并将其拆分成多个槽
    Page *page = take_page(shard);
    if (page) {
      page->shift = PAGE_SHIFT;
      ptr = page_address(page);
    }
  }
  spin_unlock(&shard->lock);
  return ptr;
}

// 分配一个指定大小的块，从 buddy 分配器中获取一个页面
static void *alloc_block(unsigned shift) {
  spin_lock(&buddy_lock);
  // shift - PAGE_SHIFT
  // 表示需要分配的块的阶数，从空闲块链表中取出一个指定阶的空闲块
  Page *page = take_block(shift - PAGE_SHIFT);
  spin_unlock(&buddy_lock);
  if (!page)
    return NULL;
  page->shift = shift;
  return page_address(page);
}

static void *kalloc(size_t size) {
  if (size > (1u << MAX_SHIFT))
    return NULL;
  unsigned shift = MIN_SHIFT;
  // 计算需要分配的块的阶数，直到块的大小大于等于请求的大小
  while ((1u << shift) < size)
    shift++;
  // 获取当前 CPU 的编号，如果 shift 小于等于 PAGE_SHIFT，则从分片的部分 slab
  // 链表中分配一个槽，否则从 buddy 分配器中获取一个页面
  unsigned cpu = cpu_current();
  void *ptr =
      shift <= PAGE_SHIFT ? alloc_local(cpu, shift) : alloc_block(shift);
  if (ptr)
    return ptr;
  // ptr 为空，alloc_xxx 分配失败，尝试从其他 CPU 的分片中分配一个槽
  // Under pressure, let idle CPUs' cached pages coalesce before retrying.
  // 轮询所有 CPU 的分片，如果分片的缓存中有页面，则将其归还到 buddy
  // 分配器中，然后再次尝试分配一个块
  for (unsigned i = 0; i < NCPU; i++) {
    spin_lock(&shards[i].lock);
    if (shards[i].cached)
      trim_cache(&shards[i], 0);
    spin_unlock(&shards[i].lock);
  }
  if (shift > PAGE_SHIFT)
    return alloc_block(shift);
  // Another CPU can also have a partially filled slab of the required class.
  // 尝试从其他 CPU 的分片中分配一个槽，如果成功则返回，否则返回 NULL
  for (unsigned i = 0; i < NCPU; i++) {
    ptr = alloc_local((cpu + i) % NCPU, shift);
    if (ptr)
      break;
  }
  return ptr;
}

// 释放一个块，如果块的大小小于 PAGE_BYTES，则将其归还到分片的部分 slab
// 链表中，否则将其归还到 buddy 分配器中
static void kfree(void *ptr) {
  if (!ptr)
    return;
  uintptr_t pfn = (uintptr_t)ptr >> PAGE_SHIFT;
  Page *page = &pages[pfn - first_pfn];
  unsigned shift = page->shift;
  // 归还的块大于一个页面，直接归还到 buddy 分配器中
  if (shift > PAGE_SHIFT) {
    spin_lock(&buddy_lock);
    return_block(page, shift - PAGE_SHIFT);
    spin_unlock(&buddy_lock);
    return;
  }

  // Remote frees of slab slots serialize with allocation on the slab owner.
  // A whole page can go directly into the freeing CPU's cache.
  // 如果块的大小等于一个页面，则将其归还到当前 CPU
  // 的分片中，否则将其归还到拥有该页面的 CPU 的分片中
  Shard *shard = &shards[shift == PAGE_SHIFT ? cpu_current() : page->owner];
  spin_lock(&shard->lock);
  if (shift < PAGE_SHIFT) {
    // 归还的块小于一个页面，找到该页面所在的分片的部分 slab
    // 链表，并将其归还到该链表中
    Page **partial = &shard->partial[shift - MIN_SHIFT];
    // 归还的块是该页面的一个槽，将其加入页面的空闲槽链表中，并减少页面的活跃槽计数器，如果页面已经空闲，则将其从部分
    // slab 链表中移除，并将其归还到分片的缓存中
    if (page->live == (PAGE_BYTES >> shift))
      link_page(partial, page);
    FreeNode *node = ptr;
    node->next = page->holes;
    page->holes = node;
    if (--page->live) {
      spin_unlock(&shard->lock);
      return;
    }
    // 页面已经空闲，将其从部分 slab 链表中移除，并将其归还到分片的缓存中
    unlink_page(partial, page);
  }
  return_page(shard, page);
  spin_unlock(&shard->lock);
}

// 初始化物理内存管理器，计算堆的起始和结束地址，初始化分片和空闲块链表，并将剩余的绝对页帧号划分为自然对齐的
// 2 的幂次方块
static void pmm_init(void) {
  uintptr_t start = (uintptr_t)heap.start, end = (uintptr_t)heap.end;
#ifdef DEBUG_LOCAL
  printf("Got %d MiB heap: [%p, %p)\n", (int)((end - start) >> 20), heap.start,
         heap.end);
#endif
  memset(shards, 0, sizeof(shards));
  memset(free_blocks, 0, sizeof(free_blocks));

  first_pfn = (start >> PAGE_SHIFT) + !!(start & (PAGE_BYTES - 1));
  end_pfn = end >> PAGE_SHIFT;
  if (end_pfn <= first_pfn)
    return;
  pages = (Page *)(first_pfn << PAGE_SHIFT);
  size_t metadata = (end_pfn - first_pfn) * sizeof(*pages);
  first_pfn += (metadata + PAGE_BYTES - 1) >> PAGE_SHIFT;
  memset(pages, 0, metadata);

  // Tile the remaining absolute PFNs with naturally aligned power-of-two
  // runs. In particular, heap.start need not be aligned to 16 MiB.
  for (uintptr_t pfn = first_pfn; pfn < end_pfn;) {
    unsigned order = 0;
    while (order < MAX_ORDER) {
      unsigned span = 2u << order;
      if ((pfn & (span - 1)) || span > end_pfn - pfn)
        break;
      order++;
    }
    publish_block(&pages[pfn - first_pfn], order);
    pfn += 1u << order;
  }
}

// L2 §2.3: pmm may be called from trap handlers, and the allocator itself is
// not reentrant-safe against interrupts on the same CPU. Keep kalloc/kfree
// lock-only, and close interrupts around the public entry points.
static void *kalloc_safe(size_t size) {
  // 检查中断是否可用
  bool i = ienabled();
  // 关闭中断，防止在分配过程中被中断打断，导致分配器状态不一致
  iset(false);
  void *ret = kalloc(size);
  // 若中断之前是开启的，则重新开启中断，不能一直保持中断关闭状态，否则会影响系统的正常运行
  // 否则保持中断关闭状态，防止在分配过程中被中断打断，导致分配器状态不一致
  if (i)
    iset(true);
  return ret;
}

static void kfree_safe(void *ptr) {
  bool i = ienabled();
  iset(false);
  kfree(ptr);
  if (i)
    iset(true);
}

MODULE_DEF(pmm) = {
    .init = pmm_init,
    .alloc = kalloc_safe,
    .free = kfree_safe,
};
