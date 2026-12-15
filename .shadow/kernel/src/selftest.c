// 本地调试/自测：按 SELFTEST_STEP 选择要验收的步骤
#include <os.h>
#include <selftest.h>

#if defined(DEBUG_LOCAL) && !defined(SELFTEST_STEP)
#define SELFTEST_STEP 6
#endif

#if defined(DEBUG_LOCAL) && (SELFTEST_STEP == 4)

// ---------------------------------------------------------------------------
// 步骤 5.4：spinlock 多核与中断嵌套自测
// ---------------------------------------------------------------------------

static spinlock_t step4_a, step4_b;
static volatile int step4_shared;
static int step4_ready, step4_go, step4_done;

// 每个 CPU 每个 IF 状态各 50k 次，4 CPU 总计 400k 次。
#define STEP4_N 50000

static void step4_iter(bool irq_on) {
  panic_on(ienabled() != irq_on, "step4_iter: interrupt state mismatch");
  // 测试嵌套中断关闭计数器的正确性
  kmt->spin_lock(&step4_a);
  panic_on(ienabled(), "step4_iter: interrupt state mismatch after spin_lock");
  kmt->spin_lock(&step4_b);
  panic_on(ienabled(), "step4_iter: interrupt state mismatch after spin_lock");
  step4_shared++;
  kmt->spin_unlock(&step4_b);
  panic_on(ienabled(),
           "step4_iter: interrupt state mismatch after spin_unlock");
  kmt->spin_unlock(&step4_a);
  // 最后的释放锁操作后，应该恢复到进入临界区之前的中断状态
  panic_on(ienabled() != irq_on,
           "step4_iter: interrupt state mismatch after spin_unlock");
}

static void step4_worker(void) {
  // 阶段 1：进入时关闭中断
  iset(false);
  // 迭代 STEP4_N 次
  for (int i = 0; i < STEP4_N; i++) {
    step4_iter(false);
  }

  // 阶段 2：进入时开启中断
  iset(true);
  // 迭代 STEP4_N 次
  for (int i = 0; i < STEP4_N; i++) {
    step4_iter(true);
  }

  // 汇总时关闭中断
  iset(false);
}

static void step4_run(void) {
  int ncpu = cpu_count();

  // 所有 CPU 进入临界区，等待所有 CPU 准备就绪
  __sync_fetch_and_add(&step4_ready, 1); // CPU 0 进入临界区
  if (cpu_current() == 0) {
    // CPU 0 等待所有其他 CPU 就绪
    while (__atomic_load_n(&step4_ready, __ATOMIC_ACQUIRE) < ncpu) {
      // busy wait
      ;
    }
    // 开始执行 step4_worker
    __atomic_store_n(&step4_go, 1, __ATOMIC_RELEASE);
  } else {
    // 其他 CPU 等待 CPU 0 发出的信号
    while (!__atomic_load_n(&step4_go, __ATOMIC_ACQUIRE)) {
      // busy wait
      ;
    }
  }

  // CPU 同步，开始执行 step4_worker
  step4_worker();

  __sync_fetch_and_add(&step4_done, 1); // CPU 0 完成

  if (cpu_current() == 0) {
    // CPU 0 等待所有其他 CPU 完成
    while (__atomic_load_n(&step4_done, __ATOMIC_ACQUIRE) < ncpu) {
      // busy wait
      ;
    }
    int expected = STEP4_N * ncpu * 2;
    panic_on(step4_shared != expected, "step4_run: shared counter mismatch");
    klog("step4_run: shared counter correct, expected %d, got %d", expected,
         step4_shared);
  }
  while (1)
    ;
}

static Context *step4_dummy_return_self(Event ev, Context *ctx) { return ctx; }

static void step4_init(void) {
  kmt->spin_init(&step4_a, "step4_a");
  kmt->spin_init(&step4_b, "step4_b");
  // 阶段 2 会开中断，时钟/设备中断需要一个兜底回调原样返回现场。
  os->on_irq(0x7fffffff, EVENT_NULL, step4_dummy_return_self);
}

#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 5)

// ---------------------------------------------------------------------------
// 步骤 5：os->on_irq / os->trap 事件分发中心冒烟基线
//
// 注册两条回调（故意逆序注册，验证按 seq 升序插入）：
//   seq = 0          EVENT_IRQ_TIMER  -> timer_counter（返回 NULL）
//   seq = INT_MAX    EVENT_NULL       -> dummy_return_self（原样返回 ctx）
// 每个 CPU 打开中断后空转，验证四颗 CPU 都能持续稳定接收时钟中断，
// 且 timer 回调严格先于 EVENT_NULL 兜底回调执行。
// ---------------------------------------------------------------------------

#define STEP5_INT_MAX 0x7fffffff
#define STEP5_REPORT_EVERY 100

static spinlock_t step5_log_lock;
static volatile unsigned long step5_timer_ticks[MAX_CPU];
static volatile unsigned long step5_probe_calls[MAX_CPU];
static volatile unsigned long step5_dummy_calls[MAX_CPU];
static volatile unsigned long step5_other_events[MAX_CPU];
static volatile int step5_timer_seen[MAX_CPU];

static Context *step5_timer_counter(Event ev, Context *ctx) {
  panic_on(ev.event != EVENT_IRQ_TIMER,
           "step5: timer handler got non-timer event");
  panic_on(ienabled(), "step5: timer handler with interrupts enabled");
  panic_on(!ctx, "step5: timer handler got NULL context");
  int c = cpu_current();
  panic_on(c < 0 || c >= MAX_CPU, "step5: invalid CPU in timer handler");
  step5_timer_ticks[c]++;
  step5_timer_seen[c] = 1;
  return NULL;
}

// 与 timer_counter 同 seq=0 的探针回调：验证同 seq 不会被覆盖。
static Context *step5_seq0_probe(Event ev, Context *ctx) {
  panic_on(ev.event != EVENT_IRQ_TIMER,
           "step5: seq0 probe got non-timer event");
  panic_on(ienabled(), "step5: seq0 probe with interrupts enabled");
  int c = cpu_current();
  panic_on(c < 0 || c >= MAX_CPU, "step5: invalid CPU in seq0 probe");
  step5_probe_calls[c]++;
  return NULL;
}

static Context *step5_dummy_return_self(Event ev, Context *ctx) {
  panic_on(ienabled(), "step5: dummy handler with interrupts enabled");
  panic_on(!ctx, "step5: dummy handler got NULL context");
  int c = cpu_current();
  panic_on(c < 0 || c >= MAX_CPU, "step5: invalid CPU in dummy handler");
  step5_dummy_calls[c]++;

  // 两个 seq=0 的回调都必须在 INT_MAX 的兜底回调之前执行完毕
  panic_on(step5_probe_calls[c] != step5_timer_ticks[c],
           "step5: same-seq handlers not both executed before dummy");

  if (ev.event == EVENT_IRQ_TIMER) {
    // seq=0 的 timer_counter 必须先于 seq=INT_MAX 的兜底回调执行
    panic_on(!step5_timer_seen[c],
             "step5: seq ordering violated (dummy ran before timer)");
  } else {
    // event 过滤器生效：timer 专用回调不得被其他事件触发
    panic_on(step5_timer_seen[c],
             "step5: event filter violated (timer ran on other event)");
    step5_other_events[c]++;
  }
  step5_timer_seen[c] = 0;
  return ctx;
}

static void step5_init(void) {
  for (int i = 0; i < MAX_CPU; i++) {
    step5_timer_ticks[i] = 0;
    step5_probe_calls[i] = 0;
    step5_dummy_calls[i] = 0;
    step5_other_events[i] = 0;
    step5_timer_seen[i] = 0;
  }
  kmt->spin_init(&step5_log_lock, "step5 log");

  // 故意先注册 INT_MAX 的兜底回调，再注册两个 seq=0 的 timer 回调：
  // 验证 os_on_irq 按 seq 升序插入，且同 seq 的多个回调互不覆盖。
  os->on_irq(STEP5_INT_MAX, EVENT_NULL, step5_dummy_return_self);
  os->on_irq(0, EVENT_IRQ_TIMER, step5_timer_counter);
  os->on_irq(0, EVENT_IRQ_TIMER, step5_seq0_probe);

  // 步骤 6 起 kmt->init() 会在最前面挂上上下文保存回调，因此检查 step5
  // 自己的三项仍按 seq 升序排在最后。
  panic_on(irq_count < 3, "step5_init: irq_count mismatch");
  int base = irq_count - 3;
  panic_on(irqs[base].seq != 0 || irqs[base + 1].seq != 0 ||
               irqs[base + 2].seq != STEP5_INT_MAX,
           "step5_init: irq table is not sorted by seq");
}

static void step5_run(void) {
  int c = cpu_current();
  panic_on(c < 0 || c >= MAX_CPU, "step5_run: invalid CPU id");

  iset(true); // 打开本核中断，开始接收时钟/设备中断

  unsigned long last_report = 0;
  for (;;) {
    unsigned long ticks = step5_timer_ticks[c];
    if (ticks >= last_report + STEP5_REPORT_EVERY) {
      kmt->spin_lock(&step5_log_lock);
      printf("[step5] CPU#%d timer=%lu probe=%lu dummy=%lu other=%lu\n", c,
             ticks, (unsigned long)step5_probe_calls[c],
             (unsigned long)step5_dummy_calls[c],
             (unsigned long)step5_other_events[c]);
      kmt->spin_unlock(&step5_log_lock);
      last_report = ticks;
      yield(); // 顺便验证 EVENT_YIELD 同样被兜底回调原样返回、不触发 timer 回调
    }
  }
}

#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 6)

// ---------------------------------------------------------------------------
// 步骤 6：kmt->init/create/teardown + kmt_context_save 冒烟验收
//
// 验收要求（smp=1）：创建一个只打印 'A' 并调用 yield() 的线程，配合最简
// 轮转切换，验证能从 os->run（idle）切入 A，再切回 os->run 交替运行。
// 这里用只在 EVENT_YIELD 时轮换的最简二线程切换器代替步骤 7 的调度器。
// ---------------------------------------------------------------------------

static task_t step6_task;
static char step6_expect = '0';
static int step6_count;
static bool step6_done;

static void step6_emit(char ch) {
  iset(false);
  if (!step6_done) {
    panic_on(ch != step6_expect, "step6: os_run/A output not alternating");
    step6_expect = (ch == '0') ? 'A' : '0';
    step6_count++;
    putch(ch);
    if (step6_count % 16 == 0) {
      putch('\n');
    }
    if (step6_count >= 32) {
      step6_done = true;
      putstr("[step6] PASS: os_run <-> A alternating\n");
    }
  }
  iset(true);
}

static void step6_task_entry(void *arg) {
  (void)arg;
  for (;;) {
    step6_emit('A');
    yield();
  }
}

// 最简轮转切换器：只在 EVENT_YIELD 时于本核 idle（os->run 现场）和 A 之间交替。
// 时钟中断等其它事件原样返回当前现场，保证交替序列的确定性。
static Context *step6_schedule(Event ev, Context *ctx) {
  int c = cpu_current();
  panic_on(c < 0 || c >= MAX_CPU, "step6_schedule: invalid CPU");
  percpu_t *cpu = &percpu[c];
  panic_on(!cpu->current, "step6_schedule: context_save did not run");

  if (c != 0 || ev.event != EVENT_YIELD) {
    return cpu->current->context;
  }

  task_t *next = (cpu->current == cpu->idle) ? &step6_task : cpu->idle;
  panic_on(!next->context, "step6_schedule: next task has NULL context");
  panic_on(!sane_context(next, next->context),
           "step6_schedule: invalid next context");
  cpu->current = next;
  return next->context;
}

static void step6_init(void) {
  panic_on(kmt->create(&step6_task, "A", step6_task_entry, NULL) != 0,
           "step6_init: create A failed");
  panic_on(!task_check(&step6_task), "step6_init: invalid task A");
  panic_on(!check_stack_canary(&step6_task), "step6_init: stack canary broken");
  panic_on(step6_task.state != TASK_RUNNABLE || !step6_task.on_runq,
           "step6_init: task A not enqueued as runnable");

  // 验证从未被调度过的线程可以被直接 teardown（摘除就绪队列 + 回收内核栈）。
  static task_t unused[8];
  for (int i = 0; i < LENGTH(unused); i++) {
    panic_on(kmt->create(&unused[i], "unused", step6_task_entry, NULL) != 0,
             "step6_init: create unused failed");
    panic_on(!task_check(&unused[i]), "step6_init: invalid unused task");
    kmt->teardown(&unused[i]);
    panic_on(unused[i].magic == TASK_MAGIC,
             "step6_init: teardown did not poison task");
    panic_on(unused[i].stack_base != NULL,
             "step6_init: teardown did not release stack");
  }

  os->on_irq(IRQ_SEQ_MAX, EVENT_NULL, step6_schedule);
}

static void step6_run(void) {
  if (cpu_current() != 0) {
    iset(true);
    for (;;) {
      yield();
    }
  }
  step6_emit('0');
  for (;;) {
    yield();
    step6_emit('0');
  }
}

#endif

void selftest_init(void) {
#if defined(DEBUG_LOCAL) && (SELFTEST_STEP == 4)
  step4_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 5)
  step5_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 6)
  step6_init();
#endif
}

void selftest_run(void) {
#if defined(DEBUG_LOCAL) && (SELFTEST_STEP == 4)
  step4_run();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 5)
  step5_run();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 6)
  step6_run();
#endif
}
