#include <os.h>
#include <syscall.h>
#include <user.h>

#include "initcode.inc"

#define USER_STACK_PAGES 4 // 初始用户栈 16 KiB，ucontext 的 rsp 在用户区顶端

static spinlock_t proc_lock, ref_lock;
static uint16_t *page_refcnt;
extern spinlock_t sched_lock; // 全局调度锁，保护全局线程队列

static Context *uproc_syscall_handler(Event ev, Context *ctx);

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

/* ---------------- MODULE(uproc) 接口 ---------------- */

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

// 步骤 3 的最小退出：把线程标记为 TASK_DEAD 后永远切走。
// TODO(步骤 5): 记录退出码、唤醒父进程 wait，并回收地址空间与内核栈。
static int uproc_exit(task_t *task, int status) {
  (void)status;
  panic_on(!task || !task->proc, "uproc_exit: invalid task");

  kmt->spin_lock(&sched_lock);
  task->state = TASK_DEAD; // kmt_schedule 不会再把 TASK_DEAD 放回 runq
  kmt->spin_unlock(&sched_lock);

  iset(true); // 保证 yield 保存的 trap frame 满足 sane_context 的 IF 要求
  yield();    // 切换离开，当前任务之后不会再被选中
  panic("uproc_exit: dead task was scheduled again");
  return -1;
}

// TODO(步骤 4): 非忙等定时睡眠（sleep 队列 + 时钟中断唤醒）
static int uproc_sleep(task_t *task, int seconds) {
  (void)task;
  (void)seconds;
  return -1;
}

// TODO(步骤 5): 等待直接子进程结束（wait_sem + 退出码安全回写到用户指针）
static int uproc_wait(task_t *task, int *status) {
  (void)task;
  (void)status;
  return -1;
}

// TODO(步骤 5): 按 PID 查找并终止目标进程（含自杀）
static int uproc_kill(task_t *task, int pid) {
  (void)task;
  (void)pid;
  return -1;
}

// TODO(步骤 7): VMA 管理与 MAP_PRIVATE / MAP_SHARED / MAP_UNMAP
static void *uproc_mmap(task_t *task, void *addr, int length, int prot,
                        int flags) {
  (void)task;
  (void)addr;
  (void)length;
  (void)prot;
  (void)flags;
  return NULL;
}

// TODO(步骤 8): fork + 写时复制（COW）
static int uproc_fork(task_t *task) {
  (void)task;
  return -1;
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

  // 根据 heap.end 动态分配物理页引用计数表（以 PFN 为下标）
  size_t num_pages = (uintptr_t)heap.end / PGSIZE;
  page_refcnt = (uint16_t *)pmm->alloc(num_pages * sizeof(uint16_t));
  panic_on(!page_refcnt, "uproc_init: failed to allocate page_refcnt");
  memset(page_refcnt, 0, num_pages * sizeof(uint16_t));

  refcount_selfcheck();
  vme_init(vme_pgalloc, vme_pgfree);

  // 为用户进程建立独立的四级页表（protect 复制内核 PML4 项）
  protect(&init_proc->as);

  // 加载位置无关的 _init（可能跨多页，不能假设只有 1 页）
  uintptr_t code_va = (uintptr_t)init_proc->as.area.start;
  size_t code_size = ROUNDUP((size_t)_init_len, PGSIZE);
  for (size_t off = 0; off < code_size; off += PGSIZE) {
    void *pa = upage_alloc_zero();
    panic_on(!pa, "uproc_init: failed to allocate page for init code");
    size_t remain = (size_t)_init_len > off ? (size_t)_init_len - off : 0;
    size_t copylen = remain < PGSIZE ? remain : PGSIZE;
    if (copylen)
      memcpy(pa, (const char *)_init + off, copylen);
    // 注意：AM map() 接收 MMAP_* 权限位，不是 user.h 的 PROT_* 常量
    map(&init_proc->as, (void *)(code_va + off), pa, MMAP_READ | MMAP_WRITE);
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

  // kmt_enqueue_utask 内部会自行获取 sched_lock，调用方不能重复加锁
  kmt_enqueue_utask(init_task);
  panic_on(!task_check(init_task), "uproc_init: invalid task after enqueue");
}

static Context *uproc_syscall_handler(Event ev, Context *ctx) {
  (void)ev;
  task_t *cur = percpu[cpu_current()].current;
  panic_on(!cur || !cur->proc,
           "uproc_syscall_handler: no current task or proc");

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
