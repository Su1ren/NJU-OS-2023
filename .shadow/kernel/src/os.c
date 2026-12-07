#include <common.h>

static void os_init() {
    pmm->init();
}

static Context *os_trap(Event ev, Context *ctx) { (void)ev; return ctx; }
static void os_on_irq(int seq, int event, handler_t handler) { (void)seq; (void)event; (void)handler; }

static void os_run() {
    for (const char *s = "Hello World from CPU #*\n"; *s; s++) {
        putch(*s == '*' ? '0' + cpu_current() : *s);
    }
    while (1) ;
}

MODULE_DEF(os) = {
    .init = os_init,
    .run  = os_run,
    .trap = os_trap,
    .on_irq = os_on_irq,
};
