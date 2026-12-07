// SCRATCH: throwaway stubs that only exist to smoke-test cte/ioe boot.
#include <os.h>
static void k_init(void) {}
static int k_create(task_t *t, const char *n, void (*e)(void *), void *a) { (void)t; (void)n; (void)e; (void)a; return 0; }
static void k_teardown(task_t *t) { (void)t; }
static void k_sinit(spinlock_t *l, const char *n) { (void)l; (void)n; }
static void k_slock(spinlock_t *l) { (void)l; }
static void k_sunlock(spinlock_t *l) { (void)l; }
static void k_mi(sem_t *s, const char *n, int v) { (void)s; (void)n; (void)v; }
static void k_mw(sem_t *s) { (void)s; }
static void k_ms(sem_t *s) { (void)s; }
MODULE_DEF(kmt) = {
  .init = k_init, .create = k_create, .teardown = k_teardown,
  .spin_init = k_sinit, .spin_lock = k_slock, .spin_unlock = k_sunlock,
  .sem_init = k_mi, .sem_wait = k_mw, .sem_signal = k_ms,
};
