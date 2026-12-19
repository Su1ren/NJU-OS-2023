#include <os.h>
#include <syscall.h>

#include "initcode.inc"

static spinlock_t proc_lock, ref_lock;
static uint16_t *page_refcnt;
extern spinlock_t sched_lock; // 全局调度锁，保护全局线程队列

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

static void uproc_init(void) {
  kmt->spin_init(&proc_lock, "proc_lock");
  kmt->spin_init(&ref_lock, "ref_lock");
  // 创建第一个用户进程
  proc_t *init_proc = (proc_t *)pmm->alloc(sizeof(proc_t));
  panic_on(!init_proc, "uproc_init: failed to allocate init proc");
  memset(init_proc, 0, sizeof(*init_proc));
  init_proc->pid = 1;
  init_proc->state = PROC_EMBRYO;
  init_proc->task = NULL;
  init_proc->vmas = NULL;
  init_proc->parent = NULL;
  init_proc->alive_children = 0;
  init_proc->child_exit_code = -1;
  init_proc->has_exited_child = false;
  kmt->sem_init(&init_proc->wait_sem, "wait_sem", 0);
  kmt->sem_init(&init_proc->sleep_sem, "sleep_sem", 0);

  // 分配物理页引用计数表
  // 根据 heap.end 动态分配 page_refcnt 表
  uintptr_t heap_end = (uintptr_t)heap.end;
  int num_pages = heap_end / PGSIZE;
  page_refcnt = (uint16_t *)pmm->alloc(num_pages * sizeof(uint16_t));
  panic_on(!page_refcnt, "uproc_init: failed to allocate page_refcnt");
  memset(page_refcnt, 0, num_pages * sizeof(uint16_t));

  refcount_selfcheck();
  vme_init(vme_pgalloc, vme_pgfree);

  // 建立用户页表
  protect(&init_proc->as);
  // 从 initcode.inc 中加载用户程序到用户地址空间
  uintptr_t code_va = (uintptr_t)init_proc->as.area.start;
  // 按 _init_len 循环分配物理页并写入
  void *_init_start = (void *)_init;
  for (uintptr_t offset = 0; offset < _init_len; offset += PGSIZE) {
    void *pa = upage_alloc_zero();
    panic_on(!pa, "uproc_init: failed to allocate page for init code");
    memcpy(pa, _init_start + offset,
           (_init_len - offset < PGSIZE) ? (_init_len - offset) : PGSIZE);
    map(&init_proc->as, (void *)(code_va + offset), pa, PTE_P | PTE_W | PTE_U);
    // 登记一条 VMA，表示 initcode 的虚拟内存区域
    vma_t *vma = (vma_t *)pmm->alloc(sizeof(vma_t));
    panic_on(!vma, "uproc_init: failed to allocate vma");
    vma->start = code_va + offset;
    vma->end = code_va + offset + PGSIZE;
    vma->prot = PROT_READ | PROT_WRITE | MAP_PRIVATE;
    vma->flags = MAP_ANONYMOUS;
    vma->next = init_proc->vmas;
    init_proc->vmas = vma;
  }
  // 映射初始用户栈
  void *stack_pa = upage_alloc_zero();
  panic_on(!stack_pa, "uproc_init: failed to allocate user stack");
  // 映射到物理页
  uintptr_t stack_va = (uintptr_t)init_proc->as.area.end - PGSIZE;
  map(&init_proc->as, (void *)stack_va, stack_pa, PTE_P | PTE_W | PTE_U);
  // 登记一条 VMA，表示用户栈的虚拟内存区域
  vma_t *stack_vma = (vma_t *)pmm->alloc(sizeof(vma_t));
  panic_on(!stack_vma, "uproc_init: failed to allocate stack vma");
  stack_vma->start = stack_va;
  stack_vma->end = stack_va + PGSIZE;
  stack_vma->prot = PROT_READ | PROT_WRITE | MAP_PRIVATE;
  stack_vma->flags = MAP_ANONYMOUS;
  stack_vma->next = init_proc->vmas;
  init_proc->vmas = stack_vma;

  // 构造 Ring 3 用户态的初始上下文
  task_t *init_task = (task_t *)pmm->alloc(sizeof(task_t));
  panic_on(!init_task, "uproc_init: failed to allocate init task");
  memset(init_task, 0, sizeof(*init_task));
  init_task->name = "init_task";
  init_task->state = TASK_RUNNABLE;
  init_task->on_cpu = false;
  init_task->on_runq = false;
  init_task->in_waitq = false;
  init_task->is_idle = false;
  init_task->last_cpu = -1;
  init_task->cpu_seen_mask = 0;
  init_task->magic = TASK_MAGIC;
  init_task->stack_base = (void *)stack_va;
  init_task->kstack.start = (char *)stack_va;
  init_task->kstack.end = (char *)stack_va + PGSIZE;
  init_task->proc = init_proc;
  init_task->context =
      ucontext(&init_proc->as, init_task->kstack, (void *)code_va);
  panic_on(!sane_context(init_task, init_task->context),
           "uproc_init: invalid initial context");
  panic_on(!check_stack_canary(init_task), "uproc_init: canary corrupted");
  init_proc->task = init_task;
  // 放入全局进程表
  kmt->spin_lock(&proc_lock);
  init_proc->state = PROC_ALIVE;
  kmt->spin_unlock(&proc_lock);
  // 放入全局就绪队列
  kmt->spin_lock(&sched_lock);
  kmt_enqueue_utask(init_task);
  panic_on(!task_check(init_task), "uproc_init: invalid task after enqueue");
  kmt->spin_unlock(&sched_lock);
}

static Context *uproc_syscall_handler(Event ev, Context *ctx) {
  task_t *cur = percpu[cpu_current()].current;
  panic_on(!cur || !cur->proc,
           "uproc_syscall_handler: no current task or proc");
  cur->context = ctx; // 记录最外层 trap frame，供系统调用返回时恢复

  // 开启中断
  iset(true);
  long ret = 1;
  switch (ctx->GPRx) {
  case SYS_kputc:
    ret = uproc->kputc(cur, ctx->GPR1);
    break;
  case SYS_getpid:
    ret = uproc->getpid(cur);
    break;
  case SYS_uptime:
    ret = uproc->uptime(cur);
    break;
  case SYS_sleep:
    ret = uproc->sleep(cur, ctx->GPR1);
    break;
  case SYS_kill:
    ret = uproc->kill(cur, ctx->GPR1);
    break;
  case SYS_wait:
    ret = uproc->wait(cur, (int *)ctx->GPR1);
    break;
  case SYS_mmap:
    ret =
        uproc->mmap(cur, (void *)ctx->GPR1, ctx->GPR2, ctx->GPR3, ctx->GPR4, );
    break;
  case SYS_munmap:
    ret = uproc->munmap(cur, (void *)ctx->GPR1, ctx->GPR2);
    break;
  case SYS_fork:
    ret = uproc->fork(cur);
    break;
  case SYS_execve:
    ret = uproc->execve(cur, (const char *)ctx->GPR1, (char *const *)ctx->GPR2);
    break;
  default:
    ret = -1;
    break;
  }
  // 关闭中断
  iset(false);
  panic_on(percpu[cpu_current()].noff != 0,
           "uproc_syscall_handler: interrupt nesting mismatch");
  cur->context = ctx; // 恢复最外层 trap frame，供系统调用返回时恢复
  ctx->GPRx = ret; // 将系统调用返回值写入 GPR
  return NULL;     // 返回 NULL，由 kmt_schedule 选择下一个线程运行
}

MODULE_DEF(uproc) = {
    .init = uproc_init,
};
