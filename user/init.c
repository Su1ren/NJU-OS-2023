#include "ulib.h"

#define PGSIZE 4096
#define T3_PAGES 8
#define COW_BYTES (32 * 1024 * 1024)
#define COW_PAGES (COW_BYTES / PGSIZE)
#define COW_KIDS 10

/* ---------------- 基础输出与断言工具 ---------------- */

static void putstr(const char *s) {
  while (*s) {
    kputc(*s++);
  }
}

static void putu64(unsigned long long v) {
  char buf[24];
  int n = 0;
  if (v == 0) {
    kputc('0');
    return;
  }
  while (v > 0) {
    buf[n++] = (char)('0' + (v % 10));
    v /= 10;
  }
  while (n > 0) {
    kputc(buf[--n]);
  }
}

static void putdec(long v) {
  if (v < 0) {
    kputc('-');
    putu64((unsigned long long)(-(v + 1)) + 1ULL);
  } else {
    putu64((unsigned long long)v);
  }
}

static void fail(const char *msg) {
  putstr("\nL3TEST FAIL: ");
  putstr(msg);
  putstr(" (pid=");
  putdec(getpid());
  putstr(")\n");
  exit(-1);
}

static void check(int cond, const char *msg) {
  if (!cond) {
    fail(msg);
  }
}

static uint64_t now_ms(void) { return (uint64_t)uptime(); }

static void wait_until(uint64_t deadline_ms) {
  while ((uint64_t)uptime() < deadline_ms) {
    // busy wait on uptime syscall; global timer interrupt still preempts us
  }
}

static void delay_ms(uint64_t ms) { wait_until(now_ms() + ms); }

/* ---------------- T0: 基础 API 与边界 ---------------- */

static void test_api(void) {
  int p1 = getpid();
  int p2 = getpid();
  check(p1 >= 1 && p1 <= 32767, "getpid range");
  check(p1 == p2, "getpid stable");

  uint64_t t1 = now_ms();
  uint64_t t2 = now_ms();
  check(t2 >= t1, "uptime monotonic");

  check(wait(NULL) == -1, "wait without children");
  check(syscall(SYS_pipe, 0, 0, 0, 0) == -1, "reserved SYS_pipe");
  check(syscall(SYS_read, 0, 0, 0, 0) == -1, "reserved SYS_read");
  check(syscall(SYS_write, 0, 0, 0, 0) == -1, "reserved SYS_write");
  check(syscall(SYS_exec, 0, 0, 0, 0) == -1, "reserved SYS_exec");

  check(mmap(NULL, 0, PROT_READ | PROT_WRITE, MAP_PRIVATE) == NULL,
        "mmap zero length");
  check(mmap((void *)0x1000, PGSIZE, PROT_NONE, MAP_UNMAP) == (void *)-1,
        "unmap invalid address");

  putstr("[T0] API sanity PASS\n");
}

/* ---------------- T1: Sleep Sort ---------------- */

static void test_sleep_sort(void) {
  uint64_t t0 = now_ms();
  for (int i = 1; i <= 5; i++) {
    int pid = fork();
    if (pid < 0) {
      fail("sleep_sort fork");
    }
    if (pid == 0) {
      if (sleep(i) != 0) {
        exit(90 + i);
      }
      kputc((char)('0' + i));
      kputc(' ');
      exit(i);
    }
  }

  for (int i = 1; i <= 5; i++) {
    int st = 999;
    if (wait(&st) != 0) {
      fail("sleep_sort wait");
    }
    if (st != i) {
      putstr("L3TEST FAIL: sleep_sort order expected ");
      putdec(i);
      putstr(" got ");
      putdec(st);
      putstr("\n");
      exit(-1);
    }
  }
  kputc('\n');

  uint64_t elapsed = now_ms() - t0;
  if (elapsed < 5000 || elapsed > 12000) {
    putstr("L3TEST FAIL: sleep_sort elapsed=");
    putdec((long)elapsed);
    putstr(" ms\n");
    exit(-1);
  }
  putstr("[T1] sleep sort PASS (elapsed=");
  putdec((long)elapsed);
  putstr(" ms)\n");
}

/* ---------------- T2: COW 32 MiB x 10 children 超卖检验 ---------------- */

struct cow_ctl {
  volatile int release; // -1: hold all children, i: release child i
};

static uint32_t cow_pattern(int page) {
  return ((uint32_t)page * 2654435761u) ^ 0x5a5a5a5au;
}

static void test_cow_oversubscribe(void) {
  unsigned char *base = (unsigned char *)mmap(
      NULL, COW_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  check(base != NULL && base != (unsigned char *)-1, "cow mmap data");
  volatile uint32_t *words = (volatile uint32_t *)base;
  for (int i = 0; i < COW_PAGES; i++) {
    words[(uintptr_t)i * (PGSIZE / 4)] = cow_pattern(i);
  }

  struct cow_ctl *ctl =
      (struct cow_ctl *)mmap(NULL, PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED);
  check(ctl != NULL && ctl != (struct cow_ctl *)-1, "cow mmap ctl");
  ctl->release = -1;

  // Fork 10 children sharing the whole 32 MiB private mapping.
  // Deep copying would need 320 MiB > ~127 MiB heap and fail here.
  for (int i = 0; i < COW_KIDS; i++) {
    int pid = fork();
    if (pid < 0) {
      fail("cow fork");
    }
    if (pid == 0) {
      int id = i;
      sleep(1); // park while parent forks the remaining children
      while (ctl->release != id) {
        (void)uptime();
      }
      // Verify every other page still has parent's original pattern.
      for (int j = 0; j < COW_PAGES; j++) {
        if (j == id) {
          continue;
        }
        if (words[(uintptr_t)j * (PGSIZE / 4)] != cow_pattern(j)) {
          exit(100 + id);
        }
      }
      uint32_t magic = 0xdead0000u + (uint32_t)id;
      words[(uintptr_t)id * (PGSIZE / 4)] = magic;
      if (words[(uintptr_t)id * (PGSIZE / 4)] != magic) {
        exit(120 + id);
      }
      delay_ms(30); // parent is already blocked in wait()
      exit(id);
    }
  }

  // Release children one at a time so each wait() is deterministic under
  // the lab's no-zombie simplified wait semantics.
  for (int i = 0; i < COW_KIDS; i++) {
    ctl->release = i;
    int st = 999;
    if (wait(&st) != 0) {
      fail("cow wait");
    }
    if (st != i) {
      putstr("L3TEST FAIL: cow child status expected ");
      putdec(i);
      putstr(" got ");
      putdec(st);
      putstr("\n");
      exit(-1);
    }
  }

  // COW isolation: parent must still see every original page.
  for (int i = 0; i < COW_PAGES; i++) {
    if (words[(uintptr_t)i * (PGSIZE / 4)] != cow_pattern(i)) {
      putstr("L3TEST FAIL: cow parent page corrupted at ");
      putdec(i);
      putstr("\n");
      exit(-1);
    }
  }
  // All children gone => refcnt is 1, write should promote in place.
  words[0] = 0x12345678u;
  check(words[0] == 0x12345678u, "cow parent in-place write");
  check(words[(uintptr_t)(PGSIZE / 4)] == cow_pattern(1),
        "cow parent neighbor intact");

  check(mmap(base, COW_BYTES, PROT_NONE, MAP_UNMAP) == NULL, "cow unmap data");
  check(mmap(ctl, PGSIZE, PROT_NONE, MAP_UNMAP) == NULL, "cow unmap ctl");
  check(wait(NULL) == -1, "cow wait none");
  putstr("[T2] COW 32MiB x 10 children PASS\n");
}

/* ---------------- T3: MAP_SHARED / MAP_PRIVATE / MAP_UNMAP ---------------- */

static void test_mmap_shared_unmap(void) {
  unsigned char *sh = (unsigned char *)mmap(NULL, T3_PAGES * PGSIZE,
                                            PROT_READ | PROT_WRITE, MAP_SHARED);
  unsigned char *pr = (unsigned char *)mmap(
      NULL, T3_PAGES * PGSIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
  check(sh != NULL && sh != (unsigned char *)-1, "test3 mmap shared");
  check(pr != NULL && pr != (unsigned char *)-1, "test3 mmap private");

  for (int i = 0; i < T3_PAGES; i++) {
    sh[i * PGSIZE] = (unsigned char)(0x10 + i);
    sh[i * PGSIZE + PGSIZE - 1] = (unsigned char)(0x30 + i);
    pr[i * PGSIZE] = (unsigned char)(0x20 + i);
    pr[i * PGSIZE + PGSIZE - 1] = (unsigned char)(0x40 + i);
  }

  int pid = fork();
  if (pid < 0) {
    fail("test3 fork");
  }
  if (pid == 0) {
    for (int i = 0; i < T3_PAGES; i++) {
      if (sh[i * PGSIZE] != (unsigned char)(0x10 + i) ||
          pr[i * PGSIZE] != (unsigned char)(0x20 + i)) {
        exit(10 + i);
      }
    }
    sh[0] = 0x55;
    sh[PGSIZE - 1] = 0x56;
    sh[6 * PGSIZE] = 0x57;
    sh[7 * PGSIZE] = 0x58;
    pr[0] = 0x66;
    pr[7 * PGSIZE] = 0x67;

    // Unmap the middle 4 pages [2, 6) of both regions in the child.
    if (mmap(pr + 2 * PGSIZE, 4 * PGSIZE, PROT_NONE, MAP_UNMAP) != NULL) {
      exit(30);
    }
    if (mmap(sh + 2 * PGSIZE, 4 * PGSIZE, PROT_NONE, MAP_UNMAP) != NULL) {
      exit(31);
    }
    if (pr[0] != 0x66 || pr[7 * PGSIZE] != 0x67) {
      exit(32);
    }
    if (sh[0] != 0x55 || sh[PGSIZE - 1] != 0x56 || sh[6 * PGSIZE] != 0x57 ||
        sh[7 * PGSIZE] != 0x58) {
      exit(33);
    }

    // Invalid unmap spanning a hole must fail atomically.
    if (mmap(pr + 4 * PGSIZE, 4 * PGSIZE, PROT_NONE, MAP_UNMAP) != (void *)-1) {
      exit(34);
    }
    if (mmap(sh + 4 * PGSIZE, 4 * PGSIZE, PROT_NONE, MAP_UNMAP) != (void *)-1) {
      exit(35);
    }
    if (pr[6 * PGSIZE] != 0x26 || pr[7 * PGSIZE] != 0x67) {
      exit(36);
    }
    if (sh[6 * PGSIZE] != 0x57 || sh[7 * PGSIZE] != 0x58) {
      exit(37);
    }
    exit(0);
  }

  int st = 999;
  if (wait(&st) != 0) {
    fail("test3 wait");
  }
  if (st != 0) {
    putstr("L3TEST FAIL: test3 child status=");
    putdec(st);
    putstr("\n");
    exit(-1);
  }

  // Parent sees MAP_SHARED writes, but not MAP_PRIVATE modifications.
  check(sh[0] == 0x55 && sh[PGSIZE - 1] == 0x56 && sh[6 * PGSIZE] == 0x57 &&
            sh[7 * PGSIZE] == 0x58,
        "test3 shared visible");
  for (int i = 0; i < T3_PAGES; i++) {
    if (pr[i * PGSIZE] != (unsigned char)(0x20 + i) ||
        pr[i * PGSIZE + PGSIZE - 1] != (unsigned char)(0x40 + i)) {
      fail("test3 private isolation");
    }
  }
  // Parent's own mapping is untouched by child's MAP_UNMAP (middle readable).
  check(sh[2 * PGSIZE] == 0x12 && sh[3 * PGSIZE] == 0x13 &&
            sh[4 * PGSIZE] == 0x14 && sh[5 * PGSIZE] == 0x15,
        "test3 parent mapping intact");

  // Parent also exercises partial unmap splitting and atomic rejection.
  check(mmap(pr + 2 * PGSIZE, 2 * PGSIZE, PROT_NONE, MAP_UNMAP) == NULL,
        "test3 parent partial unmap");
  check(mmap(pr + 2 * PGSIZE, 3 * PGSIZE, PROT_NONE, MAP_UNMAP) == (void *)-1,
        "test3 parent reject unmap hole");
  check(pr[4 * PGSIZE] == 0x24, "test3 parent page4 intact");

  check(mmap(pr, 2 * PGSIZE, PROT_NONE, MAP_UNMAP) == NULL,
        "test3 cleanup private head");
  check(mmap(pr + 4 * PGSIZE, 4 * PGSIZE, PROT_NONE, MAP_UNMAP) == NULL,
        "test3 cleanup private tail");
  check(mmap(sh, T3_PAGES * PGSIZE, PROT_NONE, MAP_UNMAP) == NULL,
        "test3 cleanup shared");
  check(mmap(sh, PGSIZE, PROT_NONE, MAP_UNMAP) == (void *)-1,
        "test3 unmap already gone");
  putstr("[T3] mmap shared/private/unmap PASS\n");
}

/* ---------------- T4: kill（睡眠/忙循环/自杀/非法 PID） ---------------- */

struct kill_ctl {
  volatile int a_ready, b_ready, k_ready;
  volatile int pid_a, pid_b;
  volatile int go_a, go_b, allow_exit;
  volatile uint64_t kill_at_a, kill_at_b, exit_at;
  volatile int rc_a, rc_b;
};

static void kill_helper(struct kill_ctl *ctl) {
  ctl->k_ready = 1;
  while (!ctl->go_a) {
    (void)uptime();
  }
  wait_until(ctl->kill_at_a);
  ctl->rc_a = kill(ctl->pid_a);

  while (!ctl->go_b) {
    (void)uptime();
  }
  wait_until(ctl->kill_at_b);
  ctl->rc_b = kill(ctl->pid_b);

  while (!ctl->allow_exit) {
    (void)uptime();
  }
  wait_until(ctl->exit_at);
  exit(55);
}

static void test_kill(void) {
  struct kill_ctl *ctl =
      (struct kill_ctl *)mmap(NULL, PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED);
  check(ctl != NULL && ctl != (struct kill_ctl *)-1, "kill mmap ctl");
  ctl->a_ready = 0;
  ctl->b_ready = 0;
  ctl->k_ready = 0;
  ctl->go_a = 0;
  ctl->go_b = 0;
  ctl->allow_exit = 0;
  ctl->rc_a = -99;
  ctl->rc_b = -99;

  int pid_a = fork();
  if (pid_a < 0) {
    fail("kill fork sleeper");
  }
  if (pid_a == 0) {
    ctl->a_ready = 1;
    sleep(100);
    exit(123);
  }
  while (!ctl->a_ready) {
    (void)uptime();
  }

  int pid_b = fork();
  if (pid_b < 0) {
    fail("kill fork spinner");
  }
  if (pid_b == 0) {
    ctl->b_ready = 1;
    volatile int x = 0;
    for (;;) {
      x++;
    }
  }
  while (!ctl->b_ready) {
    (void)uptime();
  }

  ctl->pid_a = pid_a;
  ctl->pid_b = pid_b;
  int helper = fork();
  if (helper < 0) {
    fail("kill fork helper");
  }
  if (helper == 0) {
    kill_helper(ctl);
    exit(56);
  }
  while (!ctl->k_ready) {
    (void)uptime();
  }

  check(kill(30000) == -1, "kill nonexistent pid");
  check(kill(0) == -1, "kill pid 0");
  check(kill(-7) == -1, "kill negative pid");

  // Kill the sleeping child while parent is already blocked in wait().
  ctl->kill_at_a = now_ms() + 80;
  ctl->go_a = 1;
  int st = 999;
  check(wait(&st) == 0, "kill wait sleeping child");
  check(st == -1, "kill sleeping child status");
  check(ctl->rc_a == 0, "kill sleeping child rc");
  check(kill(pid_a) == -1, "kill already reaped pid");

  // Kill the busy-looping child while parent is already blocked in wait().
  ctl->kill_at_b = now_ms() + 80;
  ctl->go_b = 1;
  st = 999;
  check(wait(&st) == 0, "kill wait spinning child");
  check(st == -1, "kill spinning child status");
  check(ctl->rc_b == 0, "kill spinning child rc");

  // Self-kill: kill(getpid()) must terminate the child with status -1.
  int pid_s = fork();
  if (pid_s < 0) {
    fail("kill fork suicide");
  }
  if (pid_s == 0) {
    delay_ms(80);
    if (kill(getpid()) != 0) {
      exit(77);
    }
    exit(78);
  }
  st = 999;
  check(wait(&st) == 0, "kill wait suicide");
  check(st == -1, "kill suicide status");

  // Release helper and reap it deterministically.
  ctl->exit_at = now_ms() + 80;
  ctl->allow_exit = 1;
  st = 999;
  check(wait(&st) == 0, "kill wait helper");
  check(st == 55, "kill helper status");

  check(wait(NULL) == -1, "kill wait none left");
  check(mmap(ctl, PGSIZE, PROT_NONE, MAP_UNMAP) == NULL, "kill cleanup ctl");
  putstr("[T4] kill PASS\n");
}

/* ---------------- T5: 非法访存只杀当前进程 ---------------- */

struct fault_ctl {
  volatile int go;
};

static void fault_child_wait(struct fault_ctl *ctl) {
  while (!ctl->go) {
    (void)uptime();
  }
  delay_ms(60); // ensure parent is already blocked in wait()
}

static void test_fault_isolation(void) {
  struct fault_ctl *ctl = (struct fault_ctl *)mmap(
      NULL, PGSIZE, PROT_READ | PROT_WRITE, MAP_SHARED);
  check(ctl != NULL && ctl != (struct fault_ctl *)-1, "fault mmap ctl");
  ctl->go = 0;

  // 1) NULL write
  int pid = fork();
  if (pid < 0) {
    fail("fault fork null");
  }
  if (pid == 0) {
    fault_child_wait(ctl);
    *(volatile int *)0 = 1;
    exit(99);
  }
  ctl->go = 1;
  int st = 999;
  check(wait(&st) == 0, "fault wait null");
  check(st == -1, "fault status null");

  // 2) Write into an unmapped hole created by MAP_UNMAP
  ctl->go = 0;
  pid = fork();
  if (pid < 0) {
    fail("fault fork hole");
  }
  if (pid == 0) {
    unsigned char *p = (unsigned char *)mmap(
        NULL, 2 * PGSIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE);
    if (!p || p == (unsigned char *)-1) {
      exit(90);
    }
    p[0] = 7;
    if (mmap(p, PGSIZE, PROT_NONE, MAP_UNMAP) != NULL) {
      exit(91);
    }
    fault_child_wait(ctl);
    p[0] = 9;
    exit(92);
  }
  ctl->go = 1;
  st = 999;
  check(wait(&st) == 0, "fault wait hole");
  check(st == -1, "fault status hole");

  // 3) Write to a PROT_READ mapping
  ctl->go = 0;
  pid = fork();
  if (pid < 0) {
    fail("fault fork readonly");
  }
  if (pid == 0) {
    unsigned char *r =
        (unsigned char *)mmap(NULL, PGSIZE, PROT_READ, MAP_PRIVATE);
    if (!r || r == (unsigned char *)-1) {
      exit(90);
    }
    if (r[0] != 0) {
      exit(91);
    }
    fault_child_wait(ctl);
    r[0] = 1;
    exit(92);
  }
  ctl->go = 1;
  st = 999;
  check(wait(&st) == 0, "fault wait readonly");
  check(st == -1, "fault status readonly");

  check(wait(NULL) == -1, "fault wait none");
  check(mmap(ctl, PGSIZE, PROT_NONE, MAP_UNMAP) == NULL, "fault cleanup ctl");
  putstr("[T5] illegal access isolation PASS\n");
}

int main(void) {
  putstr("L3 Stage 4 test begin\n");
  test_api();
  test_sleep_sort();
  test_cow_oversubscribe();
  test_mmap_shared_unmap();
  test_kill();
  test_fault_isolation();
  putstr("L3TEST ALL PASS\n");
  return 0;
}
