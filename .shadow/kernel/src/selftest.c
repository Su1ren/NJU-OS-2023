// 本地调试/自测：按 SELFTEST_STEP 选择要验收的步骤
#include <os.h>
#include <selftest.h>

#if defined(DEBUG_LOCAL) && !defined(SELFTEST_STEP)
#define SELFTEST_STEP 8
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

static void step4_init(void) {
  kmt->spin_init(&step4_a, "step4_a");
  kmt->spin_init(&step4_b, "step4_b");
  // 时钟/设备中断与抢占由 kmt 注册的上下文保存 + 调度回调处理。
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

static Context *step5_event_probe(Event ev, Context *ctx) {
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
  return NULL; // 仅作顺序/过滤探针，Context 由 kmt_schedule 返回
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

  // 故意先注册接近 INT_MAX 的事件探针，再注册两个 seq=0 的 timer 回调：
  // 验证 os_on_irq 按 seq 升序插入，且同 seq 的多个回调互不覆盖。
  // 真正的 Context 返回者由 kmt_schedule（IRQ_SEQ_MAX）承担。
  os->on_irq(STEP5_INT_MAX - 1, EVENT_NULL, step5_event_probe);
  os->on_irq(0, EVENT_IRQ_TIMER, step5_timer_counter);
  os->on_irq(0, EVENT_IRQ_TIMER, step5_seq0_probe);

  // 步骤 7 起 kmt->init() 还会注册 IRQ_SEQ_MAX 的调度回调。
  panic_on(irq_count < 5, "step5_init: irq_count mismatch");
  int base = irq_count - 5;
  panic_on(irqs[base].seq != IRQ_SEQ_MIN || irqs[base + 1].seq != 0 ||
               irqs[base + 2].seq != 0 ||
               irqs[base + 3].seq != STEP5_INT_MAX - 1 ||
               irqs[base + 4].seq != STEP5_INT_MAX,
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
static int step6_count0, step6_countA, step6_printed;
static bool step6_done;

static void step6_emit(char ch) {
  iset(false);
  if (!step6_done) {
    if (ch == '0')
      step6_count0++;
    else
      step6_countA++;
    if (step6_printed < 32) {
      putch(ch);
      step6_printed++;
      if (step6_printed % 16 == 0)
        putch('\n');
    }
    if (step6_count0 >= 16 && step6_countA >= 16) {
      step6_done = true;
      putstr("[step6] PASS: os_run and A both ran under kmt scheduler\n");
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

static void step6_init(void) {
  panic_on(cpu_count() != 1, "step6_init: requires smp=1");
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

#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 7)

// ---------------------------------------------------------------------------
// 步骤 7：SMP 抢占式调度器与 Hard Test 跨核迁移验收
//
// 16 个混合线程（偶数纯计算、奇数高频 yield）跑在 smp=4 上，2.5 秒后由
// 监控线程断言每个线程的 seen_cpus 掩码都覆盖全部 CPU。
// ---------------------------------------------------------------------------

#define STEP7_NTASKS 16
#define STEP7_TEST_US 2500000ULL

static task_t step7_tasks[STEP7_NTASKS];
static task_t step7_monitor_task;
static unsigned int step7_seen[STEP7_NTASKS];

static void step7_worker(void *arg) {
  int tid = (int)(uintptr_t)arg;
  panic_on(tid < 0 || tid >= STEP7_NTASKS, "step7_worker: bad tid");
  for (;;) {
    __atomic_fetch_or(&step7_seen[tid], 1u << cpu_current(), __ATOMIC_RELAXED);
    if (tid & 1) {
      yield();
    } else {
      // 纯计算线程：不主动 yield，仅靠时钟中断抢占并发生迁移。
      for (volatile int i = 0; i < 10000; i++) {
      }
    }
  }
}

static void step7_monitor(void *arg) {
  (void)arg;
  uint64_t start = io_read(AM_TIMER_UPTIME).us;
  for (;;) {
    yield();
    if (io_read(AM_TIMER_UPTIME).us < start + STEP7_TEST_US) {
      continue;
    }
    int ncpu = cpu_count();
    unsigned int full = (1u << ncpu) - 1;
    bool ok = true;
    for (int i = 0; i < STEP7_NTASKS; i++) {
      unsigned int seen = __atomic_load_n(&step7_seen[i], __ATOMIC_ACQUIRE);
      if (seen != full) {
        ok = false;
        klog("step7: task %d only saw mask 0x%x (want 0x%x)", i, seen, full);
      }
    }
    panic_on(!ok, "step7: cross-CPU migration coverage failed");
    printf("[step7] PASS: %d tasks covered all %d CPUs\n", STEP7_NTASKS, ncpu);
    for (;;) {
      yield();
    }
  }
}

static void step7_init(void) {
  for (int i = 0; i < STEP7_NTASKS; i++) {
    step7_seen[i] = 0;
    panic_on(kmt->create(&step7_tasks[i], "step7", step7_worker,
                         (void *)(uintptr_t)i) != 0,
             "step7_init: create worker failed");
  }
  panic_on(kmt->create(&step7_monitor_task, "step7-mon", step7_monitor, NULL) !=
               0,
           "step7_init: create monitor failed");
}

#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 8)

// ---------------------------------------------------------------------------
// 步骤 8：可睡眠信号量验收
// 初始值 1 的信号量当作睡眠互斥锁，8 个线程在 smp=4 下执行
// “读 shared → 持锁 yield() 放大竞争窗口 → 写回”的非原子累加，断言零丢失。
// ---------------------------------------------------------------------------

#define STEP8_NTHREADS 8
#define STEP8_ITERS 1000
#define STEP8_EXPECTED (STEP8_NTHREADS * STEP8_ITERS)

static sem_t step8_lock;
static task_t step8_tasks[STEP8_NTHREADS];
static task_t step8_monitor_task;
static int step8_shared;
static int step8_done;

static void step8_worker(void *arg) {
  (void)arg;
  for (int i = 0; i < STEP8_ITERS; i++) {
    kmt->sem_wait(&step8_lock);
    int v = step8_shared;
    yield(); // 持锁让出 CPU，放大并发交错以暴露互斥失效
    step8_shared = v + 1;
    kmt->sem_signal(&step8_lock);
    yield();
  }
  __atomic_add_fetch(&step8_done, 1, __ATOMIC_ACQ_REL);
  for (;;) {
    yield();
  }
}

static void step8_monitor(void *arg) {
  (void)arg;
  while (__atomic_load_n(&step8_done, __ATOMIC_ACQUIRE) < STEP8_NTHREADS) {
    yield();
  }
  int got = __atomic_load_n(&step8_shared, __ATOMIC_ACQUIRE);
  panic_on(got != STEP8_EXPECTED, "step8: lost updates in shared counter");
  panic_on(step8_lock.count != 1, "step8: semaphore count not restored to 1");
  printf("[step8] PASS: %d threads x %d increments = %d (zero lost updates)\n",
         STEP8_NTHREADS, STEP8_ITERS, got);
  for (;;) {
    yield();
  }
}

static void step8_init(void) {
  step8_shared = 0;
  step8_done = 0;
  kmt->sem_init(&step8_lock, "step8 mutex", 1);
  for (int i = 0; i < STEP8_NTHREADS; i++) {
    panic_on(kmt->create(&step8_tasks[i], "step8", step8_worker, NULL) != 0,
             "step8_init: create worker failed");
  }
  panic_on(kmt->create(&step8_monitor_task, "step8-mon", step8_monitor,
                       NULL) != 0,
           "step8_init: create monitor failed");
}

#endif

void selftest_init(void) {
#if defined(DEBUG_LOCAL) && (SELFTEST_STEP == 4)
  step4_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 5)
  step5_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 6)
  step6_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 7)
  step7_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 8)
  step8_init();
#endif
}

void selftest_run(void) {
#if defined(DEBUG_LOCAL) && (SELFTEST_STEP == 4)
  step4_run();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 5)
  step5_run();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 6)
  step6_run();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 7)
  // 步骤 7 的测试/监控线程已在 os_init 中创建，idle 直接进入 yield 循环。
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 8)
  // 步骤 8 的测试/监控线程已在 os_init 中创建，idle 直接进入 yield 循环。
#endif
}
