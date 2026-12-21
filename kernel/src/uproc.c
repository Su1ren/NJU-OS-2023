#include <os.h>
#include <syscall.h>
#include <user.h>

#include "initcode.inc"

#define USER_STACK_PAGES 4 // 初始用户栈 16 KiB，ucontext 的 rsp 在用户区顶端

static spinlock_t proc_lock, ref_lock, sleep_lock;
static uint16_t *page_refcnt;
extern spinlock_t sched_lock; // 全局调度锁，保护全局线程队列
static uintptr_t kernel_cr3;  // 内核页表根地址（vme_init 后保存）
static proc_t *
    *pid_table; // 进程 PID 映射表，pid_table[pid] = proc_t*，用于快速查找进程
static int pid_cursor = 1; // 循环分配游标

// x86-64 页表项标志与地址掩码（am.h 不暴露 x86 内部 PTE 宏）
#define UPAGE_PTE_P 0x001ULL
#define UPAGE_PTE_W 0x002ULL
#define UPAGE_PTE_U 0x004ULL
#define MAX_PID 32767
#define UPAGE_PTE_ADDR_MASK                                                    \
  (~0xfffULL) // 低 12 位为标志位，高 52 位为物理页帧号

static inline uintptr_t uproc_get_cr3(void) {
  uintptr_t val;
  asm volatile("mov %%cr3, %0" : "=r"(val));
  return val;
}

static inline void uproc_set_cr3(uintptr_t cr3) {
  asm volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

// 修改叶 *pte 后，刷新 TLB 以确保页表修改生效
static inline void invlpg(uintptr_t va) {
  asm volatile("invlpg (%0)" ::"r"(va) : "memory");
}

// 全局睡眠队列，所有线程的 sleep() 都在这里排队
static proc_t *sleep_list = NULL;
static proc_t *graveyard_list =
    NULL; // 垃圾进程队列，所有已经退出的进程都在这里排队

static Context *uproc_syscall_handler(Event ev, Context *ctx);
static uint64_t *uproc_fault_page(proc_t *proc, uintptr_t fault_va, bool write);
static int uproc_exit(task_t *task, int status);

// 虚拟内存页分配
static void *vme_pgalloc(int size) { return pmm->alloc(size); }

// 虚拟内存页释放
static void vme_pgfree(void *ptr) { pmm->free(ptr); }

static void *upage_alloc_zero(void) {
  // 创建一个新页，并将其清零
  void *pa = pmm->alloc(PGSIZE);
  if (!pa) {
    return NULL;
  }
  memset(pa, 0, PGSIZE);
  uintptr_t page_index = (uintptr_t)pa / PGSIZE;
  kmt->spin_lock(&ref_lock);
  page_refcnt[page_index] = 1; // 初始化引用计数为 1
  kmt->spin_unlock(&ref_lock);
  return pa;
}

static void upage_get(void *pa) {
  kmt->spin_lock(&ref_lock);
  panic_on(page_refcnt[(uintptr_t)pa / PGSIZE] == 0,
           "upage_get: page reference count is already zero");
  page_refcnt[(uintptr_t)pa / PGSIZE]++;
  kmt->spin_unlock(&ref_lock);
}

static void upage_put(void *pa) {
  kmt->spin_lock(&ref_lock);
  panic_on(page_refcnt[(uintptr_t)pa / PGSIZE] == 0,
           "upage_put: page reference count is already zero");
  page_refcnt[(uintptr_t)pa / PGSIZE]--;
  // 判断引用计数是否为 0，如果是，则先释放锁再释放物理页
  if (page_refcnt[(uintptr_t)pa / PGSIZE] == 0) {
    kmt->spin_unlock(&ref_lock);
    pmm->free(pa);
  } else {
    kmt->spin_unlock(&ref_lock);
  }
}

#ifdef DEBUG_LOCAL
static int upage_count(void *pa) {
  kmt->spin_lock(&ref_lock);
  int count = page_refcnt[(uintptr_t)pa / PGSIZE];
  kmt->spin_unlock(&ref_lock);
  return count;
}

// 步骤 2 验收自检：物理页引用计数原语的基本生命周期
static void refcount_selfcheck(void) {
  unsigned char *pa = upage_alloc_zero();
  panic_on(!pa, "refcount_selfcheck: upage_alloc_zero failed");
  for (int i = 0; i < PGSIZE; i++) {
    panic_on(pa[i] != 0, "refcount_selfcheck: page not zeroed");
  }
  panic_on(upage_count(pa) != 1, "refcount_selfcheck: initial count != 1");

  upage_get(pa);
  panic_on(upage_count(pa) != 2, "refcount_selfcheck: count after get != 2");

  pa[0] = 0x5a;
  pa[PGSIZE - 1] = 0xa5;
  upage_put(pa);
  panic_on(upage_count(pa) != 1, "refcount_selfcheck: count after put != 1");
  panic_on(pa[0] != 0x5a || pa[PGSIZE - 1] != 0xa5,
           "refcount_selfcheck: page data corrupted before last put");

  upage_put(pa);
  panic_on(upage_count(pa) != 0,
           "refcount_selfcheck: count after last put != 0");
  printf("uproc: page_refcnt selfcheck PASS\n");
}
#endif

// 4 级页表遍历：返回 va 对应的叶子 PTE 指针。
// 注意 as->ptr 低 12 位带有 PTE_P | PTE_U，必须先清除。
static uint64_t *uproc_pte_lookup(AddrSpace *as, uintptr_t va, bool alloc) {
  uintptr_t root =
      (uintptr_t)as->ptr & UPAGE_PTE_ADDR_MASK; // root 是页表根物理页帧地址
  uint64_t *pt = (uint64_t *)root;
  // 4 级页表遍历，逐级索引 va 的页表项
  static const int shifts[3] = {39, 30, 21};

  for (int level = 0; level < 3; level++) {
    uintptr_t idx = (va >> shifts[level]) & 0x1ffu; // 每级页表索引 9 位
    uint64_t entry = pt[idx];
    if (!(entry & UPAGE_PTE_P)) {
      // 页表项不存在，尝试分配新页表
      if (!alloc) {
        return NULL;
      }
      void *page = pmm->alloc(PGSIZE);
      if (!page) {
        return NULL;
      }
      memset(page, 0, PGSIZE);
      // 将新分配的页表项设置为有效，可写，用户态
      entry = (uintptr_t)page | UPAGE_PTE_P | UPAGE_PTE_W | UPAGE_PTE_U;
      pt[idx] = entry;
      // 页表中间层级新增映射后，刷新 va 对应的 TLB 项
      invlpg(va);
    }
    // 更新 pt 指针，指向下一层页表
    pt = (uint64_t *)(entry & UPAGE_PTE_ADDR_MASK);
  }
  return &pt[(va >> 12) & 0x1ffu];
}

// 查找 va 对应的 vma，返回 vma 指针或 NULL
static vma_t *uproc_find_vma(proc_t *proc, uintptr_t va) {
  for (vma_t *v = proc->vmas; v != NULL; v = v->next) {
    if (va >= v->start && va < v->end) {
      return v;
    }
  }
  return NULL;
}

// 检查地址在用户空间范围内一定长度是否可写
static bool uproc_user_range_writable(proc_t *proc, uintptr_t addr,
                                      size_t len) {
  uintptr_t ub = (uintptr_t)proc->as.area.start;
  uintptr_t ue = (uintptr_t)proc->as.area.end;
  if (addr < ub || addr > ue || len > ue - addr) {
    return false;
  }
  uintptr_t cur = addr;
  uintptr_t end = addr + len;
  while (cur < end) {
    vma_t *v = uproc_find_vma(proc, cur);
    if (!v || !(v->prot & PROT_WRITE)) {
      return false;
    }
    cur = v->end;
  }
  return true;
}

// 经页表翻译把内核数据写入用户地址（步骤 8 实现 COW 后需在此处理写时分裂）
static bool uproc_copy_to_user(proc_t *proc, uintptr_t uva, const void *src,
                               size_t len) {
  const unsigned char *s = (const unsigned char *)src;
  while (len > 0) {
    uintptr_t page_va = uva & ~(uintptr_t)(PGSIZE - 1); // uva 对齐到页边界
    // 查询页表，获取物理页帧地址
    uint64_t *pte = uproc_pte_lookup(&proc->as, page_va, false);
    // pte 是页表项指针，指向物理页帧地址；
    // 若页尚未映射（demand paging）或为只读 COW 页，先尝试补页/分裂
    if (!pte || !(*pte & UPAGE_PTE_P) || !(*pte & UPAGE_PTE_W)) {
      pte = uproc_fault_page(proc, page_va, true);
    }
    if (!pte || !(*pte & UPAGE_PTE_P)) {
      return false;
    }
    // pa 是物理页帧地址 + uva 的页内偏移量，chunk 是本页剩余可写字节数
    uintptr_t pa = (*pte & UPAGE_PTE_ADDR_MASK) | (uva & (PGSIZE - 1));
    size_t chunk = PGSIZE - (uva & (PGSIZE - 1));
    if (chunk > len) {
      chunk = len;
    }
    memcpy((void *)pa, s, chunk);
    uva += chunk;
    s += chunk;
    len -= chunk;
  }
  return true;
}

static void uproc_tlb_flush(AddrSpace *as, uintptr_t va) {
  // 只有该地址空间正在当前 CPU 生效时，才需要刷新当前 TLB
  uintptr_t root = (uintptr_t)as->ptr & UPAGE_PTE_ADDR_MASK;
  if ((uproc_get_cr3() & UPAGE_PTE_ADDR_MASK) == root) {
    invlpg(va);
  }
}

static void graveyard_reap(void) {
  // 先在 proc_lock 下把已彻底离开内核栈的死亡线程摘到本地链表
  proc_t *reap_list = NULL;
  kmt->spin_lock(&proc_lock);
  proc_t **pp = &graveyard_list;
  while (*pp) {
    proc_t *proc = *pp;
    task_t *task = proc->task;
    // on_cpu 仍为 true 说明宿主核还没进入下一次 trap，绝不能释放其内核栈
    if (task && task->on_cpu) {
      pp = &proc->next;
      continue;
    }
    *pp = proc->next;
    proc->next = reap_list;
    reap_list = proc;
  }
  kmt->spin_unlock(&proc_lock);

  // 锁外释放，避免持有 proc_lock 时调用 pmm->free
  while (reap_list) {
    proc_t *proc = reap_list;
    reap_list = proc->next;
    task_t *task = proc->task;
    if (task) {
      if (task->stack_base) {
        pmm->free(task->stack_base);
        task->stack_base = NULL;
      }
      pmm->free(task);
    }
    pmm->free(proc);
  }
}

/* ---------------- MODULE(uproc) 接口 ---------------- */

// 定时中断唤醒，遍历睡眠队列，唤醒所有到期的线程
static Context *uproc_timer_wakeup(Event ev, Context *ctx) {
  panic_on(ev.event != EVENT_IRQ_TIMER,
           "uproc_timer_wakeup: not a timer event");
  uint64_t now_us = io_read(AM_TIMER_UPTIME).us;
  kmt->spin_lock(&sleep_lock);
  // 遍历睡眠队列，唤醒所有到期的线程
  proc_t **prev = &sleep_list;
  // 本地链表保存唤醒的线程，避免在遍历过程中修改链表结构
  // 锁释放后统一唤醒，避免 UAF
  proc_t *wakeup_list = NULL;
  for (proc_t *proc = sleep_list; proc != NULL;) {
    if (proc->wake_us <= now_us || proc->state == PROC_DYING) {
      // 从睡眠队列中移除该线程
      *prev = proc->sleep_next;
      // 将该线程加入唤醒列表
      proc->sleep_next = wakeup_list;
      wakeup_list = proc;
      proc = *prev; // 继续遍历下一个线程
    } else {
      // 继续遍历下一个线程
      prev = &proc->sleep_next;
      proc = proc->sleep_next;
    }
  }
  kmt->spin_unlock(&sleep_lock);
  // 唤醒所有到期的线程
  for (proc_t *proc = wakeup_list; proc != NULL;) {
    proc_t *next = proc->sleep_next;
    proc->sleep_next = NULL;
    kmt->sem_signal(&proc->sleep_sem);
    proc = next;
  }
  // 定时路径顺带回收已经死亡并脱离宿主核的进程
  graveyard_reap();
  // 返回 NULL，表示不切换上下文，由当前线程继续运行
  return NULL;
}

// 将 user.h 的 PROT_* 翻译为 x86-64 PTE 权限位（地址位由调用方保留）
static uint64_t upage_pte_prot_bits(int prot) {
  if (!(prot & (PROT_READ | PROT_WRITE))) {
    // PROT_NONE：清除 PTE_P，用户访问时触发 #PF
    return 0;
  }
  uint64_t bits = UPAGE_PTE_P | UPAGE_PTE_U; // 用户态可读即 P|U
  if (prot & PROT_WRITE) {
    bits |= UPAGE_PTE_W;
  }
  return bits;
}

#ifdef DEBUG_LOCAL
// 修改已有页的权限并刷新 TLB（仅调试自检使用）
static void uproc_prot_translate(AddrSpace *as, uintptr_t va, int prot) {
  uint64_t *pte = uproc_pte_lookup(as, va, false);
  panic_on(!pte, "uproc_prot_translate: pte lookup failed");
  uint64_t pa = *pte & UPAGE_PTE_ADDR_MASK;
  panic_on(pa == 0, "uproc_prot_translate: unmapped page");
  *pte = pa | upage_pte_prot_bits(prot);
  uproc_tlb_flush(as, va);
}
#endif

// 处理一次用户页错误：校验 VMA 权限、按需补页；写只读私有页时执行 COW 分裂。
// 返回满足访问权限的叶子 PTE；非法访问或内存不足时返回 NULL。
static uint64_t *uproc_fault_page(proc_t *proc, uintptr_t fault_va,
                                  bool write) {
  AddrSpace *as = &proc->as;
  uintptr_t pgsize = (uintptr_t)as->pgsize;
  uintptr_t page_va = ROUNDDOWN(fault_va, pgsize); // 找到页对齐的虚拟地址
  vma_t *vma = uproc_find_vma(proc, page_va);
  if (!vma) {
    return NULL;
  }
  // 检查访问权限：写访问必须有 PROT_WRITE，读访问必须有 PROT_READ 或 PROT_WRITE
  if (write) {
    if (!(vma->prot & PROT_WRITE)) {
      return NULL;
    }
  } else {
    if (!(vma->prot & (PROT_READ | PROT_WRITE))) {
      return NULL;
    }
  }

  uint64_t *pte = uproc_pte_lookup(as, page_va, false);
  // 页不存在或不可访问：按 VMA 权限补页（demand paging）
  if (!pte || !(*pte & UPAGE_PTE_P)) {
    // Demand paging：首次访问时分配清零物理页并按 VMA 权限建立映射
    void *pa = upage_alloc_zero();
    if (!pa) {
      return NULL;
    }
    pte = uproc_pte_lookup(as, page_va, true);
    if (!pte) {
      upage_put(pa);
      return NULL;
    }
    *pte =
        ((uintptr_t)pa & UPAGE_PTE_ADDR_MASK) | upage_pte_prot_bits(vma->prot);
    uproc_tlb_flush(as, page_va);
    return pte;
  }

  // 页已存在但不可写：MAP_PRIVATE 可写映射走 Copy-on-Write
  if (write && !(*pte & UPAGE_PTE_W)) {
    if (vma->flags != MAP_PRIVATE || !(vma->prot & PROT_WRITE)) {
      return NULL;
    }
    uintptr_t old_pa = *pte & UPAGE_PTE_ADDR_MASK;
    if (old_pa == 0) {
      return NULL;
    }

    // 引用计数为 1 表示已独占，直接原地恢复可写
    kmt->spin_lock(&ref_lock);
    int refcnt = page_refcnt[old_pa / pgsize];
    if (refcnt == 1) {
      *pte |= UPAGE_PTE_W;
      kmt->spin_unlock(&ref_lock);
      uproc_tlb_flush(as, page_va);
      return pte;
    }
    kmt->spin_unlock(&ref_lock);

    // 仍被其他进程共享：分配新页并复制内容后改指新页
    void *new_pa = upage_alloc_zero();
    if (!new_pa) {
      return NULL;
    }
    memcpy(new_pa, (void *)old_pa, pgsize);
    // 释放旧页引用计数，更新页表项为新页并刷新 TLB
    upage_put((void *)old_pa);
    *pte = ((uintptr_t)new_pa & UPAGE_PTE_ADDR_MASK) |
           upage_pte_prot_bits(vma->prot);
    uproc_tlb_flush(as, page_va);
    return pte;
  }

  return pte;
}

// 步骤 8: 页错误回调（Demand Paging + 写时复制 + 非法访存隔离）
static Context *uproc_pagefault_handler(Event ev, Context *ctx) {
  panic_on(ev.event != EVENT_PAGEFAULT,
           "uproc_pagefault_handler: not a page fault");
  // 内核态缺页说明内核代码有 bug，直接 panic 暴露
  if (!ctx || (ctx->cs & 3) != 3) {
    panic("uproc_pagefault_handler: kernel mode page fault");
  }
  task_t *cur = percpu[cpu_current()].current;
  if (!cur || !cur->proc) {
    panic("uproc_pagefault_handler: page fault without user proc");
  }
  if (cur->proc->state == PROC_DYING) {
    uproc_exit(cur, -1);
  }

  bool write = (ev.cause & MMAP_WRITE) != 0;
  uint64_t *pte = uproc_fault_page(cur->proc, (uintptr_t)ev.ref, write);
  if (!pte) {
    // 非法访存：只杀死当前进程，不影响内核和其他进程
    uproc_exit(cur, -1);
  }
  return NULL;
}

static int uproc_kputc(task_t *task, char ch) {
  (void)task;
  putch(ch); // qemu 串口逐字节输出，参考实现无需加锁
  return 0;
}

static int uproc_getpid(task_t *task) {
  panic_on(!task || !task->proc, "uproc_getpid: invalid task");
  return task->proc->pid;
}

static int64_t uproc_uptime(task_t *task) {
  (void)task;
  // AM_TIMER_UPTIME 为自开机起的微秒数，按手册约定返回毫秒
  return (int64_t)(io_read(AM_TIMER_UPTIME).us / 1000);
}

// 步骤 5: 记录退出码、唤醒父进程 wait，并回收地址空间与内核栈。
static int uproc_exit(task_t *task, int status) {
  panic_on(!task || !task->proc, "uproc_exit: invalid task");
  proc_t *proc = task->proc;

  // 退出清理期间关中断，防止在拆卸地址空间时被时钟中断抢占并重新入队
  iset(false);

  kmt->spin_lock(&proc_lock);
  proc->state = PROC_DYING;
  // 从全局 PID 表中移除，避免后续 kill 找到悬空指针或重复杀已退出进程
  if (pid_table && pid_table[proc->pid] == proc) {
    pid_table[proc->pid] = NULL;
  }

  // 从父进程的子进程链表摘除自己，并按需通知父进程
  proc_t *parent = proc->parent;
  if (parent) {
    proc_t **pp = &parent->children;
    while (*pp && *pp != proc) {
      pp = &(*pp)->sibling_next;
    }
    if (*pp == proc) {
      *pp = proc->sibling_next;
    }
    proc->sibling_next = NULL;
    proc->parent = NULL;
    parent->alive_children--;
    if (parent->is_waiting) {
      parent->is_waiting = false;
      parent->child_exit_code = status;
      parent->has_exited_child = true;
      kmt->sem_signal(&parent->wait_sem);
    }
  }

  // 自己的直接子进程全部孤儿化
  proc_t *child = proc->children;
  while (child) {
    proc_t *next = child->sibling_next;
    child->parent = NULL;
    child->sibling_next = NULL;
    child = next;
  }
  proc->children = NULL;
  proc->alive_children = 0;
  kmt->spin_unlock(&proc_lock);

  // 先切回内核页表，再释放用户物理页与页表，避免运行在即将销毁的地址空间上
  uproc_set_cr3(kernel_cr3);

  vma_t *vma = proc->vmas;
  while (vma) {
    for (uintptr_t addr = vma->start; addr < vma->end; addr += PGSIZE) {
      uint64_t *pte = uproc_pte_lookup(&proc->as, addr, false);
      if (pte) {
        uintptr_t pa = *pte & UPAGE_PTE_ADDR_MASK;
        *pte = 0;
        if (pa != 0) {
          upage_put((void *)pa);
        }
      }
    }
    vma_t *next = vma->next;
    pmm->free(vma);
    vma = next;
  }
  proc->vmas = NULL;

  unprotect(&proc->as);

  // 自己仍运行在内核栈上，移入 graveyard_list 等待后续异步回收
  kmt->spin_lock(&proc_lock);
  proc->next = graveyard_list;
  graveyard_list = proc;
  kmt->spin_unlock(&proc_lock);

  kmt->spin_lock(&sched_lock);
  task->state = TASK_DEAD;
  kmt->spin_unlock(&sched_lock);

  iset(true); // 保证 yield 保存的 trap frame 满足 sane_context 的 IF 要求
  yield(); // 切换离开，当前任务之后不会再被选中
  panic("uproc_exit: dead task was scheduled again");
  return -1;
}

// 在 trap 返回用户态前检查当前进程是否已被 kill，若是则在其自身上下文中安全退出
static Context *uproc_check_dying(Event ev, Context *ctx) {
  (void)ev;
  (void)ctx;
  task_t *cur = percpu[cpu_current()].current;
  if (cur && cur->proc && cur->state == TASK_RUNNING &&
      cur->proc->state == PROC_DYING) {
    uproc_exit(cur, -1);
  }
  return NULL;
}

// 步骤 4: 非忙等定时睡眠（sleep 队列 + 时钟中断唤醒）
static int uproc_sleep(task_t *task, int seconds) {
  if (seconds <= 0) {
    return 0;
  }
  // 开启中断以便时钟中断可以唤醒睡眠的线程
  iset(true);
  panic_on(!ienabled(), "uproc_sleep: interrupts must be enabled for sleep");
  // 读取当前时间
  uint64_t now_us = io_read(AM_TIMER_UPTIME).us;
  uint64_t wakeup_us = now_us + (uint64_t)seconds * 1000000ULL;
  // 当前任务进入睡眠队列，设置唤醒时间
  proc_t *proc = task->proc;
  panic_on(!proc, "uproc_sleep: invalid task->proc");
  proc->wake_us = wakeup_us;

  kmt->spin_lock(&sleep_lock);
  // 将任务添加到睡眠队列
  proc->sleep_next = sleep_list;
  sleep_list = proc;
  kmt->spin_unlock(&sleep_lock);

  // 阻塞当前任务，等待唤醒
  kmt->sem_wait(&proc->sleep_sem);
  // 醒来之后，根据唤醒原因判断是否是正常唤醒还是被杀死
  if (proc->state == PROC_DYING) {
    // 被杀死，走清理退出流程，不再返回到用户态
    uproc_exit(task, -1);
  }
  return 0;
}

// 步骤 5: 等待直接子进程结束（wait_sem + 退出码安全回写到用户指针）
static int uproc_wait(task_t *task, int *status) {
  // task 是当前线程，task->proc 是当前线程所属的进程
  panic_on(!task || !task->proc, "uproc_wait: invalid task");
  proc_t *proc = task->proc;

  // status 非空时先校验用户地址合法性，避免消耗子进程后才报错
  if (status &&
      !uproc_user_range_writable(proc, (uintptr_t)status, sizeof(int))) {
    return -1;
  }

  kmt->spin_lock(&proc_lock);
  // 若自身已被 kill，直接走退出路径，避免在等待中永远睡死
  if (proc->state == PROC_DYING) {
    kmt->spin_unlock(&proc_lock);
    uproc_exit(task, -1);
  }
  // 没有存活的直接子进程：立即返回 -1
  if (proc->alive_children == 0) {
    kmt->spin_unlock(&proc_lock);
    return -1;
  }
  proc->is_waiting = true;
  kmt->spin_unlock(&proc_lock);

  int code = 0;
  for (;;) {
    // 阻塞等待子进程退出（子进程在 exit 中 signal wait_sem）
    kmt->sem_wait(&proc->wait_sem);

    kmt->spin_lock(&proc_lock);
    // 若自身被标记为将死（后续 kill 唤醒），直接走退出清理
    if (proc->state == PROC_DYING) {
      kmt->spin_unlock(&proc_lock);
      uproc_exit(task, -1);
    }
    // 如果等待到有子进程退出，读取退出码并清理标记，返回到用户态
    if (proc->has_exited_child) {
      code = proc->child_exit_code;
      proc->has_exited_child = false;
      proc->is_waiting = false;
      kmt->spin_unlock(&proc_lock);
      break;
    }
    // 非子进程退出导致的伪唤醒：重新登记等待
    proc->is_waiting = true;
    kmt->spin_unlock(&proc_lock);
  }

  if (status) {
    if (!uproc_copy_to_user(proc, (uintptr_t)status, &code, sizeof(code))) {
      return -1;
    }
  }
  return 0;
}

// 步骤 5: 按 PID 查找并终止目标进程（含自杀）
static int uproc_kill(task_t *task, int pid) {
  panic_on(!task || !task->proc, "uproc_kill: invalid task");
  proc_t *self = task->proc;

  // 自杀：直接走退出清理路径（永不返回）
  if (pid == self->pid) {
    uproc_exit(task, -1);
    return 0;
  }
  if (pid <= 0 || pid > MAX_PID) {
    return -1;
  }

  kmt->spin_lock(&proc_lock);
  proc_t *target = pid_table[pid];
  // 不存在、已退出或正在退出（含纯内核线程不在表中）均返回 -1
  if (!target || target->state != PROC_ALIVE) {
    kmt->spin_unlock(&proc_lock);
    return -1;
  }

  // 只标记为将死，由目标进程在安全时机自行执行 uproc_exit
  target->state = PROC_DYING;
  // 若目标进程正在 sleep 或 wait，则唤醒它，让它自己退出
  if (target->is_waiting) {
    target->is_waiting = false;
    kmt->sem_signal(&target->wait_sem);
  }
  kmt->spin_unlock(&proc_lock);
  return 0;
}

// 解除单页映射并扣减物理页引用计数（若 PTE 中存在物理页帧号）
static void uproc_unmap_page(proc_t *proc, uintptr_t va) {
  uint64_t *pte = uproc_pte_lookup(&proc->as, va, false);
  if (!pte) {
    return;
  }
  uintptr_t pa = *pte & UPAGE_PTE_ADDR_MASK;
  *pte = 0;
  if (pa != 0) {
    upage_put((void *)pa);
    uproc_tlb_flush(&proc->as, va);
  }
}

// 向进程页表安装一个页映射并刷新 TLB
static bool uproc_map_page(proc_t *proc, uintptr_t va, void *pa, int prot) {
  uint64_t *pte = uproc_pte_lookup(&proc->as, va, true);
  if (!pte) {
    return false;
  }
  panic_on((*pte & UPAGE_PTE_ADDR_MASK) != 0,
           "uproc_map_page: page already mapped");
  *pte = ((uintptr_t)pa & UPAGE_PTE_ADDR_MASK) | upage_pte_prot_bits(prot);
  uproc_tlb_flush(&proc->as, va);
  return true;
}

// 步骤 7: VMA 管理与 MAP_PRIVATE / MAP_SHARED / MAP_UNMAP
// 用户虚拟地址空间的动态区间分配、属性维护和局部裁剪（UNMAP）
static void *uproc_mmap(task_t *task, void *addr, int length, int prot,
                        int flags) {
  panic_on(!task || !task->proc, "uproc_mmap: invalid task");
  proc_t *proc = task->proc;
  AddrSpace *as = &proc->as;
  uintptr_t pgsize = (uintptr_t)as->pgsize;
  uintptr_t area_start = (uintptr_t)as->area.start;
  uintptr_t area_end = (uintptr_t)as->area.end;

  if (flags == MAP_PRIVATE || flags == MAP_SHARED) {
    if (length <= 0) {
      return NULL;
    }
    uintptr_t request = (uintptr_t)addr;
    if (request > area_end) {
      return NULL;
    }
    // addr 不是对齐地址时向上对齐，保证返回地址 >= addr
    uintptr_t hint =
        request <= area_start ? area_start : ROUNDUP(request, pgsize);
    if (hint < area_start || hint >= area_end) {
      return NULL;
    }
    size_t size = ROUNDUP((size_t)length, (size_t)pgsize);
    if (size > (size_t)(area_end - hint)) {
      return NULL;
    }

    // 在按地址升序的 VMA 链表中查找第一个满足 [base, base+size) 的空洞
    uintptr_t base = hint;
    vma_t *prev = NULL;
    vma_t *v = proc->vmas;
    while (v) {
      if (base + size <= v->start) {
        break;
      }
      if (base >= v->end) {
        prev = v;
        v = v->next;
        continue;
      }
      // 与当前 VMA 重叠，向后移动到其末尾重新检查
      base = ROUNDUP(v->end, pgsize);
      prev = v;
      v = v->next;
      if (base > area_end || size > area_end - base) {
        return NULL;
      }
    }
    if (base > area_end || size > area_end - base) {
      return NULL;
    }

    vma_t *new_vma = (vma_t *)pmm->alloc(sizeof(vma_t));
    if (!new_vma) {
      return NULL;
    }
    new_vma->start = base;
    new_vma->end = base + size;
    new_vma->prot = prot;
    new_vma->flags = flags;
    new_vma->next = NULL;

    // MAP_PRIVATE 采用 demand paging：只建立 VMA，首次访问由 #PF 补页。
    // MAP_SHARED 立即分配清零物理页（fork 时父子可直接共享同一物理页）。
    // PROT_NONE 两种情况均不分配物理页，访问时由 #PF 判定为非法访问。
    uint64_t pte_bits = upage_pte_prot_bits(prot);
    if (flags == MAP_SHARED && pte_bits != 0) {
      for (uintptr_t va = base; va < base + size; va += pgsize) {
        void *pa = upage_alloc_zero();
        // 如果分配失败，需要回滚已经建立的映射
        if (!pa || !uproc_map_page(proc, va, pa, prot)) {
          if (pa) {
            upage_put(pa);
          }
          // 回滚已经建立的映射
          for (uintptr_t rb = base; rb < va; rb += pgsize) {
            uproc_unmap_page(proc, rb);
          }
          pmm->free(new_vma);
          return NULL;
        }
      }
    }

    new_vma->next = v;
    if (prev) {
      prev->next = new_vma;
    } else {
      proc->vmas = new_vma;
    }
    return (void *)base;
  }

  if (flags == MAP_UNMAP) {
    if (length <= 0 || addr == NULL) {
      return (void *)-1;
    }
    uintptr_t raw_start = (uintptr_t)addr;
    if (raw_start < area_start || raw_start >= area_end ||
        (uintptr_t)length > area_end - raw_start) {
      return (void *)-1;
    }
    uintptr_t ustart = ROUNDUP(raw_start, pgsize);
    uintptr_t uend = ROUNDUP(raw_start + (uintptr_t)length, pgsize);
    if (ustart >= uend || uend > area_end) {
      return (void *)-1;
    }

    // 第一遍：只做校验，要求 [ustart, uend) 每一页都连续地被 VMA 覆盖
    {
      uintptr_t cur = ustart;
      vma_t *scan = proc->vmas;
      while (cur < uend) {
        while (scan && scan->end <= cur) {
          scan = scan->next;
        }
        if (!scan || scan->start > cur) {
          return (void *)-1;
        }
        cur = MIN(scan->end, uend);
      }
    }

    // 若单个 VMA 被从中间挖洞，需要额外分配一个右半 VMA 节点；
    // 在任何修改之前分配，保证校验/分配失败时不破坏现有映射。
    vma_t *split_node = NULL;
    for (vma_t *scan = proc->vmas; scan; scan = scan->next) {
      if (scan->end <= ustart) {
        continue;
      }
      if (scan->start >= uend) {
        break;
      }
      if (scan->start < ustart && scan->end > uend) {
        split_node = (vma_t *)pmm->alloc(sizeof(vma_t));
        if (!split_node) {
          return (void *)-1;
        }
        break;
      }
    }

    // 第二遍：逐页解除 PTE、扣减物理页引用，并裁剪/删除/拆分 VMA
    vma_t **link = &proc->vmas;
    vma_t *v = proc->vmas;
    while (v && v->end <= ustart) {
      link = &v->next;
      v = v->next;
    }
    while (v && v->start < uend) {
      uintptr_t os = MAX(v->start, ustart);
      uintptr_t oe = MIN(v->end, uend);
      for (uintptr_t va = os; va < oe; va += pgsize) {
        uproc_unmap_page(proc, va);
      }

      if (v->start >= ustart && v->end <= uend) {
        // 整段 VMA 被删除
        vma_t *dead = v;
        *link = v->next;
        v = v->next;
        pmm->free(dead);
      } else if (v->start < ustart && v->end > uend) {
        // 中间挖洞：拆成左右两个 VMA
        vma_t *right = split_node;
        split_node = NULL;
        right->start = uend;
        right->end = v->end;
        right->prot = v->prot;
        right->flags = v->flags;
        right->next = v->next;
        v->end = ustart;
        v->next = right;
        link = &right->next;
        v = right->next;
      } else if (v->start < ustart) {
        // 只删除 VMA 的尾部 [ustart, v->end)
        v->end = ustart;
        link = &v->next;
        v = v->next;
      } else {
        // 只删除 VMA 的头部 [v->start, uend)
        v->start = uend;
        link = &v->next;
        v = v->next;
      }
    }
    if (split_node) {
      pmm->free(split_node);
    }
    return NULL;
  }

  return (void *)-1;
}

// 在 proc_lock 下循环分配一个空闲 PID，避免立即复用刚退出进程的 PID
static int pid_alloc_locked(void) {
  for (int i = 0; i < MAX_PID; i++) {
    pid_cursor++;
    if (pid_cursor > MAX_PID) {
      pid_cursor = 1;
    }
    if (!pid_table[pid_cursor]) {
      return pid_cursor;
    }
  }
  return -1;
}

// fork 失败时回收子进程已经建立的 VMA、页表、内核栈与结构体
static void fork_free_child(proc_t *child, task_t *child_task) {
  if (child) {
    vma_t *v = child->vmas;
    while (v) {
      for (uintptr_t va = v->start; va < v->end; va += PGSIZE) {
        uint64_t *pte = uproc_pte_lookup(&child->as, va, false);
        if (pte) {
          uintptr_t pa = *pte & UPAGE_PTE_ADDR_MASK;
          *pte = 0;
          if (pa != 0) {
            upage_put((void *)pa);
          }
        }
      }
      vma_t *next = v->next;
      pmm->free(v);
      v = next;
    }
    child->vmas = NULL;
    if (child->as.ptr) {
      unprotect(&child->as);
    }
  }
  if (child_task) {
    if (child_task->stack_base) {
      pmm->free(child_task->stack_base);
      child_task->stack_base = NULL;
    }
    pmm->free(child_task);
  }
  if (child) {
    pmm->free(child);
  }
}

// fork 失败回滚：若本次 fork 清掉了父进程私有页的 PTE_W，
// 且物理页现在只剩父进程独占，则恢复可写并刷新 TLB。
static void fork_restore_parent(proc_t *parent) {
  bool dirty = false;
  for (vma_t *v = parent->vmas; v; v = v->next) {
    if (v->flags != MAP_PRIVATE || !(v->prot & PROT_WRITE)) {
      continue;
    }
    for (uintptr_t va = v->start; va < v->end; va += PGSIZE) {
      uint64_t *pte = uproc_pte_lookup(&parent->as, va, false);
      if (!pte || !(*pte & UPAGE_PTE_P) || (*pte & UPAGE_PTE_W)) {
        continue;
      }
      uintptr_t pa = *pte & UPAGE_PTE_ADDR_MASK;
      if (pa == 0) {
        continue;
      }
      kmt->spin_lock(&ref_lock);
      if (page_refcnt[pa / PGSIZE] == 1) {
        *pte |= UPAGE_PTE_W;
        dirty = true;
      }
      kmt->spin_unlock(&ref_lock);
    }
  }
  if (dirty) {
    uintptr_t root = (uintptr_t)parent->as.ptr & UPAGE_PTE_ADDR_MASK;
    if ((uproc_get_cr3() & UPAGE_PTE_ADDR_MASK) == root) {
      uproc_set_cr3(root);
    }
  }
}

// 步骤 8: fork + 写时复制（COW）
static int uproc_fork(task_t *task) {
  panic_on(!task || !task->proc, "uproc_fork: invalid task");
  proc_t *parent = task->proc;

  // 步骤 1: 分配并初始化子进程 proc_t 与 task_t
  proc_t *child = (proc_t *)pmm->alloc(sizeof(proc_t));
  if (!child) {
    return -1;
  }
  memset(child, 0, sizeof(*child));
  child->state = PROC_EMBRYO;
  child->child_exit_code = -1;
  kmt->sem_init(&child->wait_sem, "wait_sem", 0);
  kmt->sem_init(&child->sleep_sem, "sleep_sem", 0);

  task_t *child_task = (task_t *)pmm->alloc(sizeof(task_t));
  if (!child_task) {
    pmm->free(child);
    return -1;
  }
  memset(child_task, 0, sizeof(*child_task));
  kmt_create_ustack(child_task, "child");
  child_task->proc = child;
  child->task = child_task;

  // 为用户进程建立独立的四级页表
  protect(&child->as);

  // 步骤 2a: 深拷贝父进程的 VMA 链表
  vma_t *prev = NULL;
  for (vma_t *v = parent->vmas; v; v = v->next) {
    vma_t *new_vma = (vma_t *)pmm->alloc(sizeof(vma_t));
    if (!new_vma) {
      fork_free_child(child, child_task);
      return -1;
    }
    memcpy(new_vma, v, sizeof(vma_t));
    new_vma->next = NULL;
    if (prev) {
      prev->next = new_vma;
    } else {
      child->vmas = new_vma;
    }
    prev = new_vma;
  }

  // 步骤 2b: 按 flags 分流克隆已映射的用户叶子页
  bool parent_tlb_dirty = false;
  for (vma_t *v = parent->vmas; v; v = v->next) {
    for (uintptr_t va = v->start; va < v->end; va += PGSIZE) {
      uint64_t *parent_pte = uproc_pte_lookup(&parent->as, va, false);
      if (!parent_pte || !(*parent_pte & UPAGE_PTE_P)) {
        continue; // 懒加载页或未映射页直接跳过，子进程访问时再缺页分配
      }
      uintptr_t pa = *parent_pte & UPAGE_PTE_ADDR_MASK;

      // 先给子进程建立叶子 PTE（可能顺带分配中间页表页）
      uint64_t *child_pte = uproc_pte_lookup(&child->as, va, true);
      if (!child_pte) {
        fork_restore_parent(parent);
        fork_free_child(child, child_task);
        return -1;
      }

      upage_get((void *)pa);
      uint64_t pte_bits = upage_pte_prot_bits(v->prot);
      if (v->flags == MAP_SHARED) {
        // 共享页：父子权限都不变，均直接映射到同一物理页
        *child_pte = pa | pte_bits;
      } else {
        // 私有页：父进程与子进程都先降级为只读，写时再触发 COW 分裂
        if (*parent_pte & UPAGE_PTE_W) {
          *parent_pte &= ~UPAGE_PTE_W;
          parent_tlb_dirty = true;
        }
        *child_pte = pa | (pte_bits & ~UPAGE_PTE_W);
      }
    }
  }

  // 步骤 3: 父进程页表已被修改，重装 CR3 刷新父进程 TLB
  if (parent_tlb_dirty) {
    uintptr_t parent_root = (uintptr_t)parent->as.ptr & UPAGE_PTE_ADDR_MASK;
    if ((uproc_get_cr3() & UPAGE_PTE_ADDR_MASK) == parent_root) {
      uproc_set_cr3(parent_root);
    }
  }

  // 步骤 4: 复制父进程的用户态 trap frame 到子进程内核栈顶
  Context *p_uctx = task->uctx;
  panic_on(!p_uctx, "uproc_fork: parent has no user trap frame");
  Context *c_uctx =
      (Context *)((char *)child_task->kstack.end - sizeof(Context));
  *c_uctx = *p_uctx;
  c_uctx->GPRx = 0; // 子进程 fork 返回 0
  c_uctx->cr3 = child->as.ptr;
  c_uctx->rsp0 = (uintptr_t)child_task->kstack.end;
  child_task->context = c_uctx;
  child_task->uctx = c_uctx;
  panic_on(!sane_context(child_task, child_task->context),
           "uproc_fork: invalid child context");
  panic_on(!check_stack_canary(child_task),
           "uproc_fork: child stack canary corrupted");

  // 步骤 5: 分配 PID，登记父子关系与全局 PID 表，最后入调度队列
  kmt->spin_lock(&proc_lock);
  int pid = pid_alloc_locked();
  if (pid < 0) {
    kmt->spin_unlock(&proc_lock);
    fork_restore_parent(parent);
    fork_free_child(child, child_task);
    return -1;
  }
  child->pid = pid;
  child->state = PROC_ALIVE;
  child->parent = parent;
  child->sibling_next = parent->children;
  parent->children = child;
  parent->alive_children++;
  pid_table[pid] = child;
  kmt->spin_unlock(&proc_lock);

  kmt_enqueue_utask(child_task);

  // 步骤 6: 父进程返回子进程 PID（子进程上下文 GPRx 已设为 0）
  return pid;
}

static void uproc_init(void) {
  kmt->spin_init(&proc_lock, "proc_lock");
  kmt->spin_init(&sleep_lock, "sleep_lock");
  kmt->spin_init(&ref_lock, "ref_lock");
  // 初始化 PID 映射表
  pid_table = (proc_t **)pmm->alloc((MAX_PID + 1) * sizeof(proc_t *));
  panic_on(!pid_table, "uproc_init: failed to allocate pid_table");
  memset(pid_table, 0, (MAX_PID + 1) * sizeof(proc_t *));
  pid_cursor = 1; // 初始化 PID 分配游标为 1，保留 0 给内核进程
  // 创建第一个用户进程
  proc_t *init_proc = (proc_t *)pmm->alloc(sizeof(proc_t));
  panic_on(!init_proc, "uproc_init: failed to allocate init proc");
  memset(init_proc, 0, sizeof(*init_proc));
  init_proc->pid = 1;
  init_proc->state = PROC_EMBRYO;
  init_proc->task = NULL;
  init_proc->vmas = NULL;
  init_proc->parent = NULL;
  init_proc->children = NULL;
  init_proc->sibling_next = NULL;
  init_proc->alive_children = 0;
  init_proc->child_exit_code = -1;
  init_proc->has_exited_child = false;
  init_proc->is_waiting = false;
  init_proc->sleep_next = NULL;
  // 记录第一个用户进程在 PID 映射表中
  pid_table[init_proc->pid] = init_proc;
  kmt->sem_init(&init_proc->wait_sem, "wait_sem", 0);
  kmt->sem_init(&init_proc->sleep_sem, "sleep_sem", 0);

  // 根据 heap.end 动态分配物理页引用计数表（以 PFN 为下标）
  size_t num_pages = (uintptr_t)heap.end / PGSIZE;
  page_refcnt = (uint16_t *)pmm->alloc(num_pages * sizeof(uint16_t));
  panic_on(!page_refcnt, "uproc_init: failed to allocate page_refcnt");
  memset(page_refcnt, 0, num_pages * sizeof(uint16_t));

#ifdef DEBUG_LOCAL
  refcount_selfcheck();
#endif
  vme_init(vme_pgalloc, vme_pgfree);
  // 保存内核页表根地址（vme_init 已切换到内核 PML4，后续退出时切回）
  kernel_cr3 = uproc_get_cr3();

  // 为用户进程建立独立的四级页表（protect 复制内核 PML4 项）
  protect(&init_proc->as);

  // 加载位置无关的 _init（可能跨多页，不能假设只有 1 页）
  uintptr_t code_va = (uintptr_t)init_proc->as.area.start;
#ifdef DEBUG_LOCAL
  uintptr_t code_first_pa = 0;
#endif
  size_t code_size = ROUNDUP((size_t)_init_len, PGSIZE);
  for (size_t off = 0; off < code_size; off += PGSIZE) {
    void *pa = upage_alloc_zero();
    panic_on(!pa, "uproc_init: failed to allocate page for init code");
#ifdef DEBUG_LOCAL
    if (off == 0) {
      code_first_pa = (uintptr_t)pa;
    }
#endif
    size_t remain = (size_t)_init_len > off ? (size_t)_init_len - off : 0;
    size_t copylen = remain < PGSIZE ? remain : PGSIZE;
    if (copylen)
      memcpy(pa, (const char *)_init + off, copylen);
    // 注意：AM map() 接收 MMAP_* 权限位，不是 user.h 的 PROT_* 常量
    map(&init_proc->as, (void *)(code_va + off), pa, MMAP_READ | MMAP_WRITE);

#ifdef DEBUG_LOCAL
    // 步骤 6 自检：walker 查出的物理地址必须与加载时分配的 pa 一致
    uint64_t *pte = uproc_pte_lookup(&init_proc->as, code_va + off, false);
    panic_on(!pte || !(*pte & UPAGE_PTE_P), "uproc_init: code PTE missing");
    panic_on((*pte & UPAGE_PTE_ADDR_MASK) != (uintptr_t)pa,
             "uproc_init: code PTE physical address mismatch");
    panic_on((*pte & (UPAGE_PTE_P | UPAGE_PTE_W | UPAGE_PTE_U)) !=
                 (UPAGE_PTE_P | UPAGE_PTE_W | UPAGE_PTE_U),
             "uproc_init: code PTE flags mismatch");
#endif
  }
  vma_t *code_vma = (vma_t *)pmm->alloc(sizeof(vma_t));
  panic_on(!code_vma, "uproc_init: failed to allocate code vma");
  code_vma->start = code_va;
  code_vma->end = code_va + code_size;
  code_vma->prot = PROT_READ | PROT_WRITE;
  code_vma->flags = MAP_PRIVATE;

  // 映射初始用户栈：ucontext 把初始 rsp 硬编码为 as.area.end（用户区顶端）
  uintptr_t stack_end = (uintptr_t)init_proc->as.area.end;
  uintptr_t stack_start = stack_end - USER_STACK_PAGES * PGSIZE;
  for (uintptr_t va = stack_start; va < stack_end; va += PGSIZE) {
    void *pa = upage_alloc_zero();
    panic_on(!pa, "uproc_init: failed to allocate user stack");
    map(&init_proc->as, (void *)va, pa, MMAP_READ | MMAP_WRITE);

#ifdef DEBUG_LOCAL
    // 步骤 6 自检：每个栈页的 PTE 物理地址同样需与分配的 pa 一致
    uint64_t *pte = uproc_pte_lookup(&init_proc->as, va, false);
    panic_on(!pte || !(*pte & UPAGE_PTE_P), "uproc_init: stack PTE missing");
    panic_on((*pte & UPAGE_PTE_ADDR_MASK) != (uintptr_t)pa,
             "uproc_init: stack PTE physical address mismatch");
#endif
  }
  vma_t *stack_vma = (vma_t *)pmm->alloc(sizeof(vma_t));
  panic_on(!stack_vma, "uproc_init: failed to allocate stack vma");
  stack_vma->start = stack_start;
  stack_vma->end = stack_end;
  stack_vma->prot = PROT_READ | PROT_WRITE;
  stack_vma->flags = MAP_PRIVATE;
  stack_vma->next = NULL;

  // VMA 按虚拟地址升序排列
  code_vma->next = stack_vma;
  init_proc->vmas = code_vma;

#ifdef DEBUG_LOCAL
  // 步骤 6 自检：验证 PROT 权限翻译、PTE 读写改与 TLB 刷新接口
  panic_on(uproc_pte_lookup(&init_proc->as, code_va + 0x200000, false) != NULL,
           "uproc_init: unexpected PTE for unmapped page");
  uproc_prot_translate(&init_proc->as, code_va, PROT_READ);
  uint64_t *code_pte = uproc_pte_lookup(&init_proc->as, code_va, false);
  panic_on(!code_pte || !(*code_pte & UPAGE_PTE_P) ||
               !(*code_pte & UPAGE_PTE_U) || (*code_pte & UPAGE_PTE_W),
           "uproc_init: PROT_READ translation mismatch");
  uproc_prot_translate(&init_proc->as, code_va, PROT_NONE);
  code_pte = uproc_pte_lookup(&init_proc->as, code_va, false);
  panic_on(!code_pte || (*code_pte & UPAGE_PTE_P),
           "uproc_init: PROT_NONE translation mismatch");
  uproc_prot_translate(&init_proc->as, code_va, PROT_READ | PROT_WRITE);
  code_pte = uproc_pte_lookup(&init_proc->as, code_va, false);
  panic_on(!code_pte ||
               (*code_pte & (UPAGE_PTE_P | UPAGE_PTE_W | UPAGE_PTE_U)) !=
                   (UPAGE_PTE_P | UPAGE_PTE_W | UPAGE_PTE_U) ||
               (*code_pte & UPAGE_PTE_ADDR_MASK) != code_first_pa,
           "uproc_init: PROT_READ|PROT_WRITE translation mismatch");
  printf("uproc: pte walker & prot translate selfcheck PASS\n");
#endif

  // 为该进程创建调度线程。内核栈必须由 kmt_create_ustack 另行分配，
  // 不能与用户栈共用（ucontext 的 Context 将放在内核栈顶端）。
  task_t *init_task = (task_t *)pmm->alloc(sizeof(task_t));
  panic_on(!init_task, "uproc_init: failed to allocate init task");
  memset(init_task, 0, sizeof(*init_task));
  kmt_create_ustack(init_task, "init");
  init_task->proc = init_proc;
  init_proc->task = init_task;

  // 构造进入 Ring 3 的初始上下文
  init_task->context =
      ucontext(&init_proc->as, init_task->kstack, (void *)code_va);
  panic_on(!sane_context(init_task, init_task->context),
           "uproc_init: invalid initial context");
  panic_on(!check_stack_canary(init_task), "uproc_init: canary corrupted");

  // 放入全局进程表并标记存活
  kmt->spin_lock(&proc_lock);
  init_proc->state = PROC_ALIVE;
  kmt->spin_unlock(&proc_lock);

  // 注册系统调用分发器（seq 0 位于 kmt_context_save 与 kmt_schedule 之间）
  os->on_irq(0, EVENT_SYSCALL, uproc_syscall_handler);
  // 注册页错误处理（demand paging + COW + 非法访存终止）
  os->on_irq(0, EVENT_PAGEFAULT, uproc_pagefault_handler);
  // 注册定时唤醒器（seq 10 位于 kmt_context_save 与 kmt_schedule 之间）
  os->on_irq(10, EVENT_IRQ_TIMER, uproc_timer_wakeup);
  // 在每次 trap 返回调度前检查当前进程是否被 kill（seq 20 < IRQ_SEQ_MAX）
  os->on_irq(20, EVENT_NULL, uproc_check_dying);

  // kmt_enqueue_utask 内部会自行获取 sched_lock，调用方不能重复加锁
  kmt_enqueue_utask(init_task);
  panic_on(!task_check(init_task), "uproc_init: invalid task after enqueue");
}

static Context *uproc_syscall_handler(Event ev, Context *ctx) {
  (void)ev;
  task_t *cur = percpu[cpu_current()].current;
  panic_on(!cur || !cur->proc,
           "uproc_syscall_handler: no current task or proc");

  // 已被 kill 的进程不应再执行新的系统调用，直接自毁
  if (cur->proc->state == PROC_DYING) {
    uproc_exit(cur, -1);
  }

  // 顺带回收已彻底离开宿主核的死亡进程
  graveyard_reap();

  // 记录最外层用户态 trap frame（阻塞/被抢占返回时还要靠它恢复现场）
  cur->uctx = ctx;
  cur->context = ctx;

  // 系统调用执行期间不持有自旋锁，按手册要求允许被中断/抢占
  iset(true);
  long ret = -1;
  switch ((int)ctx->GPRx) {
  case SYS_kputc:
    ret = uproc->kputc(cur, (char)ctx->GPR1);
    break;
  case SYS_fork:
    ret = uproc->fork(cur);
    break;
  case SYS_exit:
    ret = uproc->exit(cur, (int)ctx->GPR1);
    break;
  case SYS_wait:
    ret = uproc->wait(cur, (int *)ctx->GPR1);
    break;
  case SYS_kill:
    ret = uproc->kill(cur, (int)ctx->GPR1);
    break;
  case SYS_getpid:
    ret = uproc->getpid(cur);
    break;
  case SYS_mmap:
    ret = (long)(uintptr_t)uproc->mmap(cur, (void *)ctx->GPR1, (int)ctx->GPR2,
                                       (int)ctx->GPR3, (int)ctx->GPR4);
    break;
  case SYS_sleep:
    ret = uproc->sleep(cur, (int)ctx->GPR1);
    break;
  case SYS_uptime:
    ret = (long)uproc->uptime(cur);
    break;
  // framework/syscall.h 中保留但本实验不实现的接口：统一返回 -1，绝不崩溃
  case SYS_pipe:
  case SYS_read:
  case SYS_exec:
  case SYS_fstat:
  case SYS_chdir:
  case SYS_dup:
  case SYS_open:
  case SYS_write:
  case SYS_unlink:
  case SYS_link:
  case SYS_mkdir:
  case SYS_close:
  default:
    ret = -1;
    break;
  }
  // 返回 os->trap 主干前恢复关中断，并确认没有泄漏的自旋锁/中断嵌套计数
  iset(false);
  panic_on(percpu[cpu_current()].noff != 0,
           "uproc_syscall_handler: spinlock or interrupt nesting leaked");

  // 系统调用期间若发生嵌套 trap（时钟抢占/阻塞唤醒），cur->context 可能被内层
  // kmt_context_save 改成内核态现场；这里必须恢复为最外层用户 trap frame。
  cur->context = ctx;
  ctx->GPRx = (uint64_t)ret; // 将系统调用返回值写回 rax
  return NULL; // 由 IRQ_SEQ_MAX 的 kmt_schedule 决定最终恢复哪个线程
}

MODULE_DEF(uproc) = {
    .init = uproc_init,
    .kputc = uproc_kputc,
    .fork = uproc_fork,
    .wait = uproc_wait,
    .exit = uproc_exit,
    .kill = uproc_kill,
    .mmap = uproc_mmap,
    .getpid = uproc_getpid,
    .sleep = uproc_sleep,
    .uptime = uproc_uptime,
};
