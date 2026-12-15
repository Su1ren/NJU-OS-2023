// 内核线程与同步主体
#include <os.h>

percpu_t percpu[MAX_CPU];
// 三个纯谓词检查器：调用方负责 panic_on(!...)。
// task_check 只在“一次状态迁移已经完成、且处于锁内”时调用。
// 检查线程控制块的基本一致性。
bool task_check(task_t *t) {
  if (!t || t->magic != TASK_MAGIC)
    return false;
  if ((unsigned)t->state > TASK_DEAD)
    return false;
  if (t->on_runq && t->in_waitq)
    return false;
  if (t->state == TASK_RUNNING && !t->on_cpu)
    return false;
  if (t->state == TASK_RUNNABLE && !t->on_runq)
    return false;
  if (t->state == TASK_BLOCKED && !t->in_waitq)
    return false;
  if (t->state == TASK_DEAD && (t->on_cpu || t->on_runq || t->in_waitq))
    return false;
  // idle 是 per-CPU 兜底线程：永不出现在任何队列里，且始终保持 RUNNING。
  if (t->is_idle && (t->state != TASK_RUNNING || t->on_runq || t->in_waitq))
    return false;
  if (!t->is_idle) {
    if (!t->stack_base || !t->kstack.start || !t->kstack.end)
      return false;
    if ((uintptr_t)t->stack_base % 16)
      return false;
    if (t->kstack.end != (char *)t->stack_base + KSTACK_SIZE)
      return false;
  }
  return true;
}
// 检查线程的上下文结构体的基本一致性。
bool sane_context(task_t *t, Context *ctx) {
  if (!ctx || (uintptr_t)ctx % _Alignof(Context))
    return false;
  if (ctx->cs != KERNEL_CS) // 必须是内核代码段
    return false;
#if __x86_64__
  // 检查上下文的 RIP、RFLAGS、RSP 是否合理
  if (!ctx->rip || !(ctx->rflags & EFLAGS_IF) || !ctx->rsp)
    return false;
#else
  if (!ctx->eip || !(ctx->eflags & EFLAGS_IF) || !ctx->esp)
    return false;
#endif
  if (!t)
    return true; // 仅做基础检查（线程子系统尚未初始化时）
  if (!t->is_idle) {
    uintptr_t c = (uintptr_t)ctx;
    if (c < (uintptr_t)t->kstack.start || c >= (uintptr_t)t->kstack.end)
      return false;
#if __x86_64__
    if (ctx->rsp < (uintptr_t)t->kstack.start ||
        ctx->rsp > (uintptr_t)t->kstack.end)
      return false;
#else
    if (ctx->esp < (uintptr_t)t->kstack.start ||
        ctx->esp > (uintptr_t)t->kstack.end)
      return false;
#endif
  }
  return true;
}

bool check_stack_canary(task_t *t) {
  if (!t)
    return false;
  if (t->is_idle || !t->stack_base)
    return true; // idle 使用 AM 的启动栈，没有我们的 canary
  const uint64_t *canary = (const uint64_t *)t->kstack.start;
  return canary[0] == STACK_CANARY && canary[1] == STACK_CANARY;
}

// 关闭中断嵌套计数器，保存中断使能状态
static void push_off(void) {
  bool old = ienabled();
  iset(false);
  panic_on(ienabled(), "push_off: failed to disable interrupts");
  int c = cpu_current();
  panic_on(c < 0 || c >= MAX_CPU, "push_off: invalid CPU id");
  percpu_t *cpu = &percpu[c];
  if (cpu->noff == 0) {
    // 中断最外层关闭时，保存中断使能状态
    cpu->intena = old;
  }
  panic_on(cpu->noff >= 16, "push_off: interrupt nesting too deep");
  cpu->noff++;
}

// 关闭中断嵌套计数器，恢复中断使能状态
static void pop_off(void) {
  panic_on(ienabled(), "pop_off with interrupts enabled");
  int c = cpu_current();
  panic_on(c < 0 || c >= MAX_CPU, "pop_off: bad cpu");
  percpu_t *cpu = &percpu[c];
  panic_on(cpu->noff <= 0, "pop_off: no matching push_off");
  cpu->noff--;
  if (cpu->noff == 0 && cpu->intena) {
    iset(true);
  }
  if (cpu->noff == 0) {
    panic_on(ienabled() != cpu->intena, "pop_off: interrupt state mismatch");
  } else {
    panic_on(ienabled(), "pop_off: interrupts enabled in nested push_off");
  }
}

static bool holding(spinlock_t *lk) {
  panic_on(ienabled(), "holding: interrupts enabled");
  return lk->locked && lk->cpu == cpu_current();
}

static void kmt_spin_init(spinlock_t *lk, const char *name) {
  lk->locked = 0;
  lk->name = name;
  lk->cpu = -1;
}

static void kmt_spin_lock(spinlock_t *lk) {
  // 修改自旋锁状态之前，关闭中断嵌套计数器
  // 防止在临界区内被中断打断，导致死锁。
  push_off();
  panic_on(holding(lk), "kmt_spin_lock: already holding the lock");
  while (atomic_xchg(&lk->locked, 1) != 0) {
// busy wait
#if __x86_64__
    asm volatile("pause");
#endif
  }
  __sync_synchronize(); // memory barrier
  lk->cpu = cpu_current();
}

static void kmt_spin_unlock(spinlock_t *lk) {
  panic_on(!holding(lk), "kmt_spin_unlock: not holding the lock");
  lk->cpu = -1;         // clear owner
  __sync_synchronize(); // 确保临界区内的所有操作在释放锁之前完成
  // 原子地将锁状态设置为未锁定，并恢复中断嵌套计数器
  atomic_xchg(&lk->locked, 0);
  pop_off();
}

MODULE_DEF(kmt) = {
    .spin_init = kmt_spin_init,
    .spin_lock = kmt_spin_lock,
    .spin_unlock = kmt_spin_unlock,
};