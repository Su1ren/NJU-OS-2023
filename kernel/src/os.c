// 操作系统事件服务中心
#include <os.h>
#include <selftest.h>

// IRQ 回调表：按 seq 升序排列；相同的 seq 保持注册顺序（顺序任意均可）。
irq_t irqs[MAX_IRQ];
int irq_count;

static void os_init() {
  panic_on(cpu_current() != 0, "os_init on non-bootstrap CPU");
  panic_on(ienabled(), "os_init with interrupts enabled");
  pmm->init();
  kmt->init();
#ifndef L4_VFS
  uproc->init();
#endif
  dev->init();
  vfs->init();
#ifdef L4_SELFTEST
  selftest_init();
#endif
}

static void os_run() {
  panic_on(cpu_current() < 0 || cpu_current() >= MAX_CPU,
           "os_run: invalid CPU id");
  // 本核启动执行流即专属 idle 线程体：开中断并持续 yield，
  // 让 kmt_schedule 有机会按照全局队列调度/迁移线程。
  iset(true);
#ifdef L4_SELFTEST
  selftest_run();
#endif
  while (1) {
    yield();
  }
}

static Context *os_trap(Event ev, Context *context) {
  // 先把 Fault 的第一现场炸出来，避免它静默扩散成 Triple Fault。
  panic_on(!context, "trap: NULL context");
  panic_on(ev.event == EVENT_ERROR, ev.msg);
  panic_on(ienabled(), "trap entered with interrupts enabled");

  Context *next = NULL;
  // 按 seq 升序依次调用匹配的回调
  for (int i = 0; i < irq_count; i++) {
    if (irqs[i].event == EVENT_NULL || irqs[i].event == ev.event) {
      Context *r = irqs[i].handler(ev, context);
      panic_on(r && next, "trap: multiple handlers returned non-NULL context");
      if (r)
        next = r;
    }
  }
  // 返回值绝不能为 NULL，且必须是合法 Context
  panic_on(!next, "trap: no handler returned non-NULL context");
  panic_on(!sane_context(NULL, next), "trap: handler returned invalid context");
  return next;
}

static void os_on_irq(int seq, int event, handler_t handler) {
  // 所有回调应在单核、关中断的初始化阶段注册完毕，此后表只读。
  panic_on(ienabled(), "os_on_irq: interrupts enabled");
  panic_on(irq_count >= MAX_IRQ, "os_on_irq: too many handlers");
  panic_on(!handler, "os_on_irq: NULL handler");

  // 按 seq 升序插入排序
  int i = irq_count;
  while (i > 0 && irqs[i - 1].seq > seq) {
    irqs[i] = irqs[i - 1];
    i--;
  }
  irqs[i].seq = seq;
  irqs[i].event = event;
  irqs[i].handler = handler;
  irq_count++;
}

MODULE_DEF(os) = {
    .init = os_init,
    .run = os_run,
    .trap = os_trap,
    .on_irq = os_on_irq,
};
