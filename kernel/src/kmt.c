// 内核线程与同步主体
#include "am.h"
#include <os.h>

percpu_t percpu[MAX_CPU];
spinlock_t sched_lock; // 全局调度锁，保护全局线程队列
static task_t *runq_head, *runq_tail; // 全局线程队列的头尾指针
static task_t *active_head; // 全局活动线程列表，由 sched_lock 保护

static uint32_t next_tid; // 下一个线程 ID，0 保留给 idle 线程
static Context *kmt_schedule(Event ev, Context *ctx);

// 三个纯谓词检查器：调用方负责 panic_on(!...)。
// task_check 只在“一次状态迁移已经完成、且处于锁内”时调用。
// 检查线程控制块的基本一致性。
bool task_check(task_t *t) {
  if (!t || t->magic != TASK_MAGIC)
    return false;
  if ((unsigned)t->state > TASK_DEAD)
    return false;
  if (t->last_cpu < -1 || t->last_cpu >= MAX_CPU)
    return false;
  if (t->cpu_seen_mask & ~((1u << MAX_CPU) - 1u))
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
  if (t->is_idle && t->tid != 0)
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

static void task_copy_name(task_t *task, const char *name) {
  size_t n = strlen(name);
  if (n >= MAX_NAME_LEN)
    n = MAX_NAME_LEN - 1;
  memcpy(task->name_buf, name, n);
  task->name_buf[n] = '\0';
  task->name = task->name_buf;
}

// 检查线程的上下文结构体的基本一致性。
// 支持双特权级别（内核/用户）和多架构（x86_64/i386）。
bool sane_context(task_t *t, Context *ctx) {
  if (!ctx || (uintptr_t)ctx % _Alignof(Context))
    return false;
  bool is_user = ((ctx->cs & DPL_USER) == DPL_USER);
  if (is_user && ctx->cs != USER_CS)
    return false;
  if (!is_user && ctx->cs != KERNEL_CS)
    return false;
#if __x86_64__
  // 检查上下文的 RIP、RFLAGS、RSP 是否合理
  if (is_user && !(ctx->cr3 != NULL && (ctx->rflags & EFLAGS_IF)))
    return false;
  if (!ctx->rip || !(ctx->rflags & EFLAGS_IF) || !ctx->rsp)
    return false;
  // 对于用户态程序，必须保证 RIP、RSP 在用户空间地址范围内
  if (is_user) {
    if (ctx->rip < USER_BASE || ctx->rip >= USER_END)
      return false;
    if (ctx->rsp < USER_BASE || ctx->rsp > USER_END)
      return false;
  }
#else
  if (!ctx->eip || !(ctx->eflags & EFLAGS_IF) || !ctx->esp)
    return false;
  if (is_user) {
    if (ctx->eip < USER_BASE || ctx->eip >= USER_END)
      return false;
    if (ctx->esp < USER_BASE || ctx->esp > USER_END)
      return false;
  }
#endif
  if (!t)
    return true; // 仅做基础检查（线程子系统尚未初始化时）
#ifdef __x86_64__
  panic_on(t && is_user && !(ctx->rsp0 == (uintptr_t)t->kstack.end),
           "invalid user context");
#else
  panic_on(t && is_user && !(ctx->esp0 == (uintptr_t)t->kstack.end),
           "invalid user context");
#endif
  if (!t->is_idle) {
    uintptr_t c = (uintptr_t)ctx;
    if (c < (uintptr_t)t->kstack.start || c >= (uintptr_t)t->kstack.end)
      return false;
    if (!is_user) {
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
  if (cpu->noff == 0) {
    // 必须在重新开中断之前读取并检查状态：一旦 iset(true) 执行，
    // 随后的中断可能在 push_off 中重写 cpu->intena，不能再依赖它。
    bool restore = cpu->intena;
    if (restore) {
      iset(true);
    } else {
      panic_on(ienabled(), "pop_off: interrupt state mismatch");
    }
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

// 以下队列操作必须在持有 sched_lock 时调用。
static void runq_enqueue_locked(task_t *task) {
  panic_on(task->on_runq, "runq_enqueue: task already on runq");
  panic_on(holding(&sched_lock) == false, "runq_enqueue: sched_lock not held");
  task->runq_next = NULL;
  task->on_runq = true;
  if (runq_tail) {
    runq_tail->runq_next = task;
    runq_tail = task;
  } else {
    runq_head = runq_tail = task;
  }
}

static void runq_remove_locked(task_t *task) {
  panic_on(!task->on_runq, "runq_remove: task not on runq");
  task_t *prev = NULL;
  for (task_t *p = runq_head; p; prev = p, p = p->runq_next) {
    if (p == task) {
      if (prev)
        prev->runq_next = p->runq_next;
      else
        runq_head = p->runq_next;
      if (runq_tail == p)
        runq_tail = prev;
      p->runq_next = NULL;
      p->on_runq = false;
      return;
    }
  }
  panic("runq_remove: task not found in runq");
}

static void active_enqueue_locked(task_t *task) {
  panic_on(task->active_next != NULL, "active_enqueue: already enqueued");
  panic_on(holding(&sched_lock) == false,
           "active_enqueue: sched_lock not held");
  task->active_next = active_head;
  active_head = task;
}

static void active_remove_locked(task_t *task) {
  panic_on(holding(&sched_lock) == false, "active_remove: sched_lock not held");
  task_t *prev = NULL;
  for (task_t *p = active_head; p; prev = p, p = p->active_next) {
    if (p == task) {
      if (prev)
        prev->active_next = p->active_next;
      else
        active_head = p->active_next;
      p->active_next = NULL;
      return;
    }
  }
  panic("active_remove: task not found in active list");
}

// 将每个 CPU 的开机执行流 os->run 交给专属 idle 线程
// 用 kmt->create 创造栈，kmt_context_save 保存现场
static Context *kmt_context_save(Event ev, Context *ctx) {
  percpu_t *c = &percpu[cpu_current()];
  if (!c->current) {
    // 将本核的开机执行流交给专属 idle 线程
    panic_on(!c->idle, "kmt_context_save: idle task not initialized");
    c->current = c->idle;
  }
  c->current->context = ctx;
  panic_on(!sane_context(c->current, ctx), "kmt_context_save: invalid context");
  // 校验 c->current 的栈底 canary 是否完好
  panic_on(!check_stack_canary(c->current), "kmt_context_save: stack overflow");
  return NULL;
}

static void kmt_init(void) {
  panic_on(cpu_current() != 0, "kmt_init: non-bootstrap CPU");
  panic_on(ienabled(), "kmt_init: interrupts enabled");

  int ncpu = cpu_count();
  panic_on(ncpu < 1 || ncpu > MAX_CPU, "kmt_init: invalid cpu count");

  kmt_spin_init(&sched_lock, "sched");
  runq_head = runq_tail = NULL;
  active_head = NULL;
  next_tid = 1; // 下一个线程 ID，0 保留给 idle 线程

  // 预先给每个 CPU 创造一个专属 idle 线程
  for (int i = 0; i < ncpu; i++) {
    percpu_t *c = &percpu[i];
    c->noff = 0;
    c->intena = false;
    c->current = NULL;
    c->idle = NULL;
    c->prev = NULL;

    task_t *idle = (task_t *)pmm->alloc(sizeof(task_t));
    panic_on(!idle, "kmt_init: failed to allocate idle task");
    memset(idle, 0, sizeof(*idle));
    idle->name = "idle";
    idle->tid = 0; // idle 线程的 ID 固定为 0
    idle->context = NULL;
    idle->state = TASK_RUNNING;
    idle->on_cpu = true;
    idle->on_runq = false;
    idle->in_waitq = false;
    idle->is_idle = true;
    idle->last_cpu = i;
    idle->cpu_seen_mask = 1u << i;
    idle->stack_base = NULL;
    idle->kstack = RANGE(NULL, NULL);
    idle->runq_next = NULL;
    idle->wait_next = NULL;
    idle->magic = TASK_MAGIC;
    panic_on(!task_check(idle), "kmt_init: invalid idle task");
    c->idle = idle;
  }

  // 上下文保存必须排在最前，调度选择排在最后。
  os->on_irq(IRQ_SEQ_MIN, EVENT_NULL, kmt_context_save);
  os->on_irq(IRQ_SEQ_MAX, EVENT_NULL, kmt_schedule);
}

static int kmt_create(task_t *task, const char *name, void (*entry)(void *arg),
                      void *arg) {
  panic_on(!task, "kmt_create: NULL task");
  panic_on(!name, "kmt_create: NULL name");
  panic_on(!entry, "kmt_create: NULL entry");

  memset(task, 0, sizeof(*task));
  task->active_next = NULL;
  task_copy_name(task, name);
  task->state = TASK_RUNNABLE;
  task->on_cpu = false;
  task->on_runq = false;
  task->in_waitq = false;
  task->is_idle = false;
  task->last_cpu = -1;
  task->cpu_seen_mask = 0;
  task->magic = TASK_MAGIC;
  task->stack_base = pmm->alloc(KSTACK_SIZE);
  panic_on(!task->stack_base, "kmt_create: failed to allocate stack");
  task->kstack.start = (char *)task->stack_base;
  task->kstack.end = (char *)task->stack_base + KSTACK_SIZE;
  task->vfs_ctx = NULL;
  // 在栈底（低地址端）预留两个 canary，防止栈溢出
  uint64_t *canary = (uint64_t *)task->kstack.start;
  canary[0] = STACK_CANARY;
  canary[1] = STACK_CANARY;
  Area kstack = RANGE(task->stack_base, (char *)task->stack_base + KSTACK_SIZE);
  task->context = kcontext(kstack, entry, arg);
  panic_on(!sane_context(task, task->context),
           "kmt_create: invalid initial context");
  panic_on(!check_stack_canary(task), "kmt_create: canary corrupted");

  // 所有字段与初始现场构造完毕后再入全局就绪队列，避免别的核看到半成品。
  kmt->spin_lock(&sched_lock);
  task->state = TASK_RUNNABLE;
  task->tid = next_tid++;
  if (next_tid == 0)
    next_tid = 1; // 避免 tid 回绕到 0（0 保留给 idle）
  active_enqueue_locked(task);
  runq_enqueue_locked(task);
  panic_on(!task_check(task), "kmt_create: invalid task after enqueue");
  kmt->spin_unlock(&sched_lock);
  return 0;
}

static void kmt_teardown(task_t *task) {
  panic_on(!task, "kmt_teardown: NULL task");
  panic_on(task->magic != TASK_MAGIC,
           "kmt_teardown: invalid or already freed task");

  // 检查与摘链都在 sched_lock 内，防止调度器并发选中该线程。
  kmt->spin_lock(&sched_lock);
  int c = cpu_current();
  panic_on(c < 0 || c >= MAX_CPU, "kmt_teardown: invalid cpu");
  panic_on(task->is_idle, "kmt_teardown: cannot teardown idle task");
  panic_on(task == percpu[c].current,
           "kmt_teardown: cannot teardown current task");
  panic_on(task->on_cpu, "kmt_teardown: cannot teardown running task");
  panic_on(task->state == TASK_BLOCKED || task->in_waitq,
           "kmt_teardown: cannot teardown blocked task");
  panic_on(!task_check(task), "kmt_teardown: invalid task before teardown");

  // 从未被调度过的线程仍在就绪队列中，需要先摘链。
  if (task->on_runq) {
    runq_remove_locked(task);
  }
  // 从全局活动线程列表摘除，避免被 kmt_task_snapshot 遍历到。
  active_remove_locked(task);
  task->state = TASK_DEAD;
  task->context = NULL;
  task->wait_next = NULL;
  panic_on(!task_check(task), "kmt_teardown: invalid task after dequeue");

  void *stack = task->stack_base;
  task->stack_base = NULL;
  task->kstack.start = NULL;
  task->kstack.end = NULL;
  task->magic = TASK_POISON;
  kmt->spin_unlock(&sched_lock);

  // 线程已不可调度：回收其 VFS 上下文（可能需等待 vfs_lock，故必须在
  // sched_lock 之外调用，保持 sched_lock -> vfs_lock 的锁序不存在）。
  vfs_task_cleanup(task);

  // 此时该线程已从所有队列移除且绝不可能再被调度，安全归还内核栈。
  if (stack) {
    pmm->free(stack);
  }
}

// 从全局就绪队列挑选第一个 state == RUNNABLE 且 on_cpu == 0 的线程。
// 调用方必须持有 sched_lock。on_cpu == 1 的线程说明其原宿主核刚切走、
// 尚未在下一次 trap 中彻底离开其内核栈，任何 CPU 都不得恢复它。
static task_t *pick_next_available_runnable(int cpu) {
  unsigned int bit = 1u << cpu;
  // 优先选从未在本核运行过的线程（保证 Hard Test 跨核全覆盖），其次避开
  // 上次就在本核运行的线程，最后回退到普通 FIFO。
  for (int pass = 0; pass < 3; pass++) {
    for (task_t *task = runq_head; task; task = task->runq_next) {
      if (task->state != TASK_RUNNABLE || task->on_cpu)
        continue;
      if (pass == 0 && (task->cpu_seen_mask & bit))
        continue;
      if (pass == 1 && task->last_cpu == cpu)
        continue;
      runq_remove_locked(task);
      return task;
    }
  }
  return NULL;
}

// 调度器回调：注册在 (IRQ_SEQ_MAX, EVENT_NULL)，每次 trap 末尾执行。
static Context *kmt_schedule(Event ev, Context *ctx) {
  (void)ev;
  (void)ctx;
  kmt->spin_lock(&sched_lock);
  int cpu = cpu_current();
  percpu_t *c = &percpu[cpu];

  // 1. 本核已运行在新线程栈上，释放上一次被切走线程的栈占用。
  if (c->prev) {
    c->prev->on_cpu = false;
    c->prev = NULL;
  }

  task_t *cur = c->current;
  panic_on(!cur, "kmt_schedule: no current task");

  // 2. 当前线程若只是被抢占/主动 yield（仍为 RUNNING），放回队尾。
  if (cur != c->idle && cur->state == TASK_RUNNING) {
    cur->state = TASK_RUNNABLE;
    runq_enqueue_locked(cur);
  }

  // 3. 挑选下一个可运行线程；没有则退回本核专属 idle。
  task_t *next = pick_next_available_runnable(cpu);
  if (!next) {
    next = c->idle;
  }

  // 4. 交接栈保护所有权：cur 的 on_cpu 保持到本核下一次 trap 开头才清零。
  if (next != cur) {
    if (cur != c->idle) {
      c->prev = cur;
    } else {
      cur->on_cpu = false;
    }
    next->on_cpu = true;
  }
  next->state = TASK_RUNNING;
  next->last_cpu = cpu;
  next->cpu_seen_mask |= 1u << cpu;
  c->current = next;
  panic_on(!task_check(next), "kmt_schedule: invalid next task");

  kmt->spin_unlock(&sched_lock);

  panic_on(!sane_context(next, next->context),
           "kmt_schedule: invalid next context");
  return next->context;
}

static task_t *sem_queue_pop(sem_t *sem) {
  task_t *task = sem->head;
  if (task) {
    sem->head = task->wait_next;
    if (!sem->head)
      sem->tail = NULL;
    task->wait_next = NULL;
    task->in_waitq = false;
  }
  return task;
}

static void sem_queue_push(sem_t *sem, task_t *task) {
  task->wait_next = NULL;
  task->in_waitq = true;
  if (sem->tail) {
    sem->tail->wait_next = task;
    sem->tail = task;
  } else {
    sem->head = sem->tail = task;
  }
}

static void enqueue_runnable(task_t *task) {
  panic_on(task->state != TASK_RUNNABLE, "enqueue_runnable: task not runnable");
  panic_on(task->on_runq, "enqueue_runnable: task already on runq");
  runq_enqueue_locked(task);
}

static void kmt_sem_init(sem_t *sem, const char *name, int value) {
  panic_on(!sem, "sem_init: NULL sem");
  panic_on(!name, "sem_init: NULL name");
  memset(sem, 0, sizeof(*sem));
  sem->name = name;
  sem->count = value;
  kmt->spin_init(&sem->lock, name);
}

static void kmt_sem_wait(sem_t *sem) {
  // 只有走到阻塞路径时才要求中断开启；如果资源已经可用，关中断的
  // 初始化上下文（如 dev->init 中 tty_init -> welcome -> tty_write）
  // 也可以安全走快路径。
  bool can_sleep = ienabled();
  kmt->spin_lock(&sem->lock);
  while (sem->count <= 0) {
    panic_on(!can_sleep,
             "sem_wait: cannot block with interrupts disabled / in irq");
    // 登记到信号量等待队列，切换到其他线程。
    kmt->spin_lock(&sched_lock);
    task_t *cur = percpu[cpu_current()].current;
    panic_on(cur == percpu[cpu_current()].idle,
             "sem_wait: idle task cannot wait");
    cur->state = TASK_BLOCKED;
    sem_queue_push(sem, cur);
    kmt->spin_unlock(&sched_lock);
    kmt->spin_unlock(&sem->lock);
    yield(); // 让出 CPU，等待其他线程 signal

    // 回到这里说明当前线程被唤醒，重新尝试获取信号量。
    kmt->spin_lock(&sem->lock);
  }
  // 成功获取信号量，减少计数并返回。
  sem->count--;
  kmt->spin_unlock(&sem->lock);
}

static void kmt_sem_signal(sem_t *sem) {
  kmt->spin_lock(&sem->lock);
  sem->count++;
  // 唤醒等待队列中的第一个线程（FIFO）
  if (sem->head) {
    kmt->spin_lock(&sched_lock);
    task_t *woken = sem_queue_pop(sem);
    if (woken) {
      woken->state = TASK_RUNNABLE;
      enqueue_runnable(woken); // 放回全局就绪队列
    }
    kmt->spin_unlock(&sched_lock);
  }
  kmt->spin_unlock(&sem->lock);
}

void kmt_create_ustack(task_t *task, const char *name) {
  panic_on(!task, "kmt_alloc_ustack: NULL task");
  panic_on(!name, "kmt_alloc_ustack: NULL name");
  // 分配栈空间
  task->stack_base = pmm->alloc(KSTACK_SIZE);
  panic_on(!task->stack_base,
           "kmt_alloc_ustack: failed to allocate user stack");
  // task 初始化
  task->kstack.start = (char *)task->stack_base;
  task->kstack.end = (char *)task->stack_base + KSTACK_SIZE;
  task_copy_name(task, name);
  task->magic = TASK_MAGIC;
  task->state = TASK_RUNNABLE;
  task->on_cpu = false;
  task->on_runq = false;
  task->in_waitq = false;
  task->is_idle = false;
  task->last_cpu = -1;
  task->cpu_seen_mask = 0;
  task->runq_next = NULL;
  task->wait_next = NULL;
  task->active_next = NULL;
  task->uctx = NULL;
  task->proc = NULL;
  task->vfs_ctx = NULL;
  kmt->spin_lock(&sched_lock);
  task->tid = next_tid++;
  if (next_tid == 0)
    next_tid = 1; // 避免 tid 回绕到 0（0 保留给 idle）
  active_enqueue_locked(task);
  kmt->spin_unlock(&sched_lock);
  uint64_t *canary = (uint64_t *)task->kstack.start;
  canary[0] = STACK_CANARY;
  canary[1] = STACK_CANARY;
}

void kmt_enqueue_utask(task_t *task) {
  panic_on(!task, "kmt_enqueue_utask: NULL task");
  panic_on(!sane_context(task, task->context),
           "kmt_enqueue_utask: invalid context");
  panic_on(task->proc == NULL, "kmt_enqueue_utask: task has no proc");
  kmt->spin_lock(&sched_lock);
  runq_enqueue_locked(task);
  panic_on(!task_check(task), "kmt_enqueue_utask: invalid task after enqueue");
  kmt->spin_unlock(&sched_lock);
}

static void task_info_copy_name(char *dst, const char *src) {
  size_t n = strlen(src);
  if (n >= MAX_NAME_LEN)
    n = MAX_NAME_LEN - 1;
  memcpy(dst, src, n);
  dst[n] = '\0';
}

size_t kmt_task_snapshot(struct kmt_stack_info *buf, size_t buf_len) {
  size_t total = 0;
  // 遍历全局活动线程列表：返回非 idle 线程总数，最多填充 buf_len 条
  kmt->spin_lock(&sched_lock);
  for (task_t *task = active_head; task; task = task->active_next) {
    if (task->is_idle)
      continue; // 忽略 idle 线程
    if (buf && total < buf_len) {
      buf[total].tid = task->tid;
      task_info_copy_name(buf[total].name, task->name);
      buf[total].state = task->state;
    }
    total++;
  }
  kmt->spin_unlock(&sched_lock);
  return total;
}

bool kmt_task_lookup(uint32_t tid, struct kmt_stack_info *info) {
  if (!info || tid == 0) {
    return false; // 无效参数
  }
  // 遍历全局活动线程列表，查找指定 tid 的线程
  kmt->spin_lock(&sched_lock);
  for (task_t *task = active_head; task; task = task->active_next) {
    if (task->tid == tid && !task->is_idle) {
      info->tid = task->tid;
      task_info_copy_name(info->name, task->name);
      info->state = task->state;
      kmt->spin_unlock(&sched_lock);
      return true;
    }
  }
  kmt->spin_unlock(&sched_lock);
  return false; // 未找到指定 tid 的线程
}

uint32_t kmt_active_count(void) {
  uint32_t count = 0;
  kmt->spin_lock(&sched_lock);
  for (task_t *task = active_head; task; task = task->active_next) {
    if (!task->is_idle) {
      count++;
    }
  }
  kmt->spin_unlock(&sched_lock);
  return count;
}

MODULE_DEF(kmt) = {
    .init = kmt_init,
    .create = kmt_create,
    .teardown = kmt_teardown,
    .spin_init = kmt_spin_init,
    .spin_lock = kmt_spin_lock,
    .spin_unlock = kmt_spin_unlock,
    .sem_init = kmt_sem_init,
    .sem_wait = kmt_sem_wait,
    .sem_signal = kmt_sem_signal,
};