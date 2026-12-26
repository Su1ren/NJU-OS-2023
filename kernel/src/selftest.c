// 本地调试/自测：按 SELFTEST_STEP 选择要验收的步骤
#include <os.h>
#include <user.h>
#include <devices.h>
#include <ufs.h>
#include <selftest.h>

#if defined(DEBUG_LOCAL) && !defined(SELFTEST_STEP)
#define SELFTEST_STEP 10
#endif

#if defined(DEBUG_LOCAL) && (SELFTEST_STEP == 1)

// ---------------------------------------------------------------------------
// L4 步骤 1：启动初始化、dev->init() 与 sda 准备验收
// 验证 dev->init() + vfs->init() 后五个设备可查、sda 几何参数正确且可读。
// ---------------------------------------------------------------------------

static task_t step1_task;

static void step1_worker(void *arg) {
  (void)arg;

  static const char *names[] = {"input", "fb", "tty1", "tty2", "sda"};
  for (unsigned i = 0; i < LENGTH(names); i++) {
    panic_on(!dev->lookup(names[i]), "step1: missing device");
  }

  device_t *sda = dev->lookup("sda");
  panic_on(!sda || !sda->ptr, "step1: sda device not ready");
  sd_t *sd = sda->ptr;
  panic_on(sd->blkcnt != 131072, "step1: unexpected sda blkcnt");
  panic_on(sd->blksz != 512, "step1: unexpected sda blksz");
  panic_on(!sd->buf, "step1: sda bounce buffer missing");

  uint8_t buf[512];
  int nread = sda->ops->read(sda, 0, buf, sizeof(buf));
  panic_on(nread != (int)sizeof(buf), "step1: sda read failed");

  printf("[step1] PASS: smp=%d sda=%u x %u B, read=%d\n", cpu_count(),
         (unsigned)sd->blkcnt, (unsigned)sd->blksz, nread);
  for (;;) {
    yield();
  }
}

static void step1_init(void) {
  panic_on(kmt->create(&step1_task, "step1", step1_worker, NULL) != 0,
           "step1: create test thread failed");
}

#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 3)

// ---------------------------------------------------------------------------
// L4 步骤 3：VFS 对象层 / fd 语义 / 路径解析 / 线程隔离验收
// 测试镜像需要提前 mkfs，根目录包含 a.txt、dir/b.txt 以及 dev/proc。
// ---------------------------------------------------------------------------

static task_t step3_main_task, step3_peer_task;
static sem_t step3_peer_start, step3_peer_ready, step3_peer_release,
    step3_peer_done;

static bool step3_has_dirent(const char *buf, int nread, const char *name) {
  size_t len = strlen(name);
  for (int off = 0; off + (int)sizeof(struct ufs_dirent) <= nread;
       off += UFS_DIRENT_SIZE) {
    const struct ufs_dirent *de = (const struct ufs_dirent *)(buf + off);
    if (memcmp(de->name, name, len) == 0 && de->name[len] == '\0')
      return true;
  }
  return false;
}

static void step3_peer_worker(void *arg) {
  (void)arg;
  kmt->sem_wait(&step3_peer_start);

  int fd = vfs->open("/a.txt", O_RDONLY);
  panic_on(fd != 0, "step3 peer: expected fd 0");
  panic_on(vfs->chdir("/dir") != 0, "step3 peer: chdir /dir failed");
  int fd2 = vfs->open("b.txt", O_RDONLY);
  panic_on(fd2 != 1, "step3 peer: expected fd 1");
  char buf[16];
  int n = vfs->read(fd2, buf, sizeof(buf));
  panic_on(n != 7 || memcmp(buf, "nested\n", 7) != 0,
           "step3 peer: b.txt content mismatch");

  kmt->sem_signal(&step3_peer_ready);
  kmt->sem_wait(&step3_peer_release);
  panic_on(vfs->close(fd2) != 0, "step3 peer: close fd2 failed");
  panic_on(vfs->close(fd) != 0, "step3 peer: close fd failed");
  kmt->sem_signal(&step3_peer_done);
  for (;;)
    yield();
}

static void step3_main_worker(void *arg) {
  (void)arg;
  char buf[1024];
  char part[16];
  struct ufs_stat st;

  /* 1. open("/") -> fd 0，读取根目录并 fstat */
  int root_fd = vfs->open("/", O_RDONLY);
  panic_on(root_fd != 0, "step3: first fd should be 0");
  panic_on(vfs->fstat(root_fd, &st) != 0, "step3: fstat root failed");
  panic_on(st.id == 0 || st.type != T_DIR || st.size % UFS_DIRENT_SIZE != 0,
           "step3: invalid root fstat");
  int nread = vfs->read(root_fd, buf, sizeof(buf));
  panic_on(nread < (int)(4 * UFS_DIRENT_SIZE), "step3: read root too short");
  panic_on(!step3_has_dirent(buf, nread, "dev") ||
               !step3_has_dirent(buf, nread, "proc") ||
               !step3_has_dirent(buf, nread, "a.txt") ||
               !step3_has_dirent(buf, nread, "dir"),
           "step3: root dirents missing");
  panic_on(vfs->read(root_fd, buf, 1) != 0, "step3: root not at EOF");
  panic_on(vfs->close(root_fd) != 0, "step3: close root failed");

  /* 2. 现有文件 + dup 共享 offset */
  int fd0 = vfs->open("/a.txt", O_RDONLY);
  panic_on(fd0 != 0, "step3: expected reused fd 0");
  panic_on(vfs->fstat(fd0, &st) != 0 || st.type != T_FILE || st.size != 12,
           "step3: a.txt fstat mismatch");
  int fd1 = vfs->dup(fd0);
  panic_on(fd1 != 1, "step3: dup should return fd 1");
  panic_on(vfs->lseek(fd0, 0, SEEK_SET) != 0, "step3: lseek SET failed");
  panic_on(vfs->read(fd0, part, 5) != 5 || memcmp(part, "hello", 5) != 0,
           "step3: read a.txt prefix failed");
  panic_on(vfs->read(fd1, part, 6) != 6 || memcmp(part, " world", 6) != 0,
           "step3: dup did not share offset");
  panic_on(vfs->close(fd0) != 0, "step3: close fd0 failed");
  panic_on(vfs->read(fd1, part, 1) != 1 || part[0] != '\n',
           "step3: fd1 unusable after closing dup copy");
  panic_on(vfs->close(fd1) != 0, "step3: close fd1 failed");

  /* 3. 最小可用 fd 复用 */
  int f0 = vfs->open("/a.txt", O_RDONLY);
  int f1 = vfs->open("/a.txt", O_RDONLY);
  int f2 = vfs->open("/a.txt", O_RDONLY);
  panic_on(f0 != 0 || f1 != 1 || f2 != 2, "step3: fd allocation wrong");
  panic_on(vfs->close(f1) != 0, "step3: close middle fd failed");
  int f3 = vfs->open("/a.txt", O_RDONLY);
  panic_on(f3 != 1, "step3: closed fd not reused");
  panic_on(vfs->close(f0) != 0 || vfs->close(f2) != 0 || vfs->close(f3) != 0,
           "step3: close fds failed");

  /* 4. chdir / 相对路径 / .. / O_CREAT / write/read */
  panic_on(vfs->chdir("/dir") != 0, "step3: chdir /dir failed");
  int bfd = vfs->open("b.txt", O_RDONLY);
  panic_on(bfd != 0, "step3: relative open b.txt failed");
  int bn = vfs->read(bfd, part, sizeof(part));
  panic_on(bn != 7 || memcmp(part, "nested\n", 7) != 0,
           "step3: b.txt content mismatch");
  panic_on(vfs->close(bfd) != 0, "step3: close b.txt failed");

  int nf = vfs->open("new.txt", O_CREAT | O_RDWR);
  panic_on(nf != 0, "step3: O_CREAT relative failed");
  panic_on(vfs->write(nf, "xyz", 3) != 3, "step3: write new.txt failed");
  panic_on(vfs->lseek(nf, 0, SEEK_SET) != 0, "step3: lseek new.txt failed");
  panic_on(vfs->read(nf, part, 8) != 3 || memcmp(part, "xyz", 3) != 0,
           "step3: read back new.txt failed");
  panic_on(vfs->close(nf) != 0, "step3: close new.txt failed");

  panic_on(vfs->chdir("..") != 0, "step3: chdir .. failed");
  int afd = vfs->open("a.txt", O_RDONLY);
  panic_on(afd != 0, "step3: relative open from / failed");
  panic_on(vfs->read(afd, part, 5) != 5 || memcmp(part, "hello", 5) != 0,
           "step3: relative a.txt content mismatch");
  panic_on(vfs->close(afd) != 0, "step3: close a.txt failed");

  int nfd = vfs->open("/dir/new.txt", O_RDONLY);
  panic_on(nfd != 0, "step3: absolute open new.txt failed");
  panic_on(vfs->read(nfd, part, 8) != 3 || memcmp(part, "xyz", 3) != 0,
           "step3: absolute read new.txt failed");
  panic_on(vfs->close(nfd) != 0, "step3: close new.txt(2) failed");

  /* 5. 错误路径 */
  panic_on(vfs->open("/no/such", O_RDONLY) >= 0, "step3: missing path open");
  panic_on(vfs->open("/no/such", O_CREAT | O_RDWR) >= 0,
           "step3: missing parent create");
  panic_on(vfs->open("/a.txt", O_WRONLY | O_RDWR) >= 0,
           "step3: invalid flags not rejected");
  panic_on(vfs->read(123, part, 1) >= 0, "step3: invalid fd not rejected");
  int cf = vfs->open("/a.txt", O_RDONLY);
  panic_on(cf != 0, "step3: open before closed-fd test failed");
  panic_on(vfs->close(cf) != 0, "step3: close before closed-fd test failed");
  panic_on(vfs->read(cf, part, 1) >= 0, "step3: closed fd not rejected");
  int lfd = vfs->open("/a.txt", O_RDONLY);
  panic_on(lfd != 0, "step3: open before lseek test failed");
  panic_on(vfs->lseek(lfd, -1, SEEK_SET) >= 0, "step3: negative lseek");
  panic_on(vfs->close(lfd) != 0, "step3: close lseek fd failed");

  /* 6. 线程隔离：peer 在 /dir 下使用 fd 0/1，main 仍在 / 且 fd 表独立 */
  kmt->sem_signal(&step3_peer_start);
  kmt->sem_wait(&step3_peer_ready);
  int mfd0 = vfs->open("a.txt", O_RDONLY);
  panic_on(mfd0 != 0, "step3: main fd table affected by peer");
  int mfd1 = vfs->open("a.txt", O_RDONLY);
  panic_on(mfd1 != 1, "step3: main second fd wrong");
  panic_on(vfs->close(mfd0) != 0 || vfs->close(mfd1) != 0,
           "step3: close main fds failed");
  kmt->sem_signal(&step3_peer_release);
  kmt->sem_wait(&step3_peer_done);

  printf("[step3] PASS: root read/fstat, fd reuse/dup, chdir/relative/O_CREAT, "
         "thread isolation\n");
  for (;;)
    yield();
}

static void step3_init(void) {
  kmt->sem_init(&step3_peer_start, "step3 start", 0);
  kmt->sem_init(&step3_peer_ready, "step3 ready", 0);
  kmt->sem_init(&step3_peer_release, "step3 release", 0);
  kmt->sem_init(&step3_peer_done, "step3 done", 0);
  panic_on(
      kmt->create(&step3_main_task, "step3-main", step3_main_worker, NULL) != 0,
      "step3: create main task failed");
  panic_on(
      kmt->create(&step3_peer_task, "step3-peer", step3_peer_worker, NULL) != 0,
      "step3: create peer task failed");
}

#elif defined(DEBUG_LOCAL) && defined(L4_SELFTEST) && (SELFTEST_STEP == 4)

// ---------------------------------------------------------------------------
// L4 步骤 4 验收：ufs 文件/目录/硬链接/块缓存/持久化
//
// 同一镜像启动两次：
//   - 首次启动（/l4p 不存在）：跑完整功能用例，写 /l4p/persist.bin 等，
//     等待 1200ms 后打印 [step4] PASS；
//   - 同一镜像重启（不重新 mkfs）：检测到 /l4p/persist.bin，逐字节校验
//     上次写入的文件与目录结构，打印 [step4] PERSIST PASS。
// ---------------------------------------------------------------------------
#define STEP4_BIG_BLOCKS (UFS_NDIRECT + 2u)
#define STEP4_BIG_SIZE ((uint32_t)STEP4_BIG_BLOCKS * UFS_BLOCK_SIZE + 123u)
#define STEP4_EVICT_BLOCKS 160u
#define STEP4_EVICT_SIZE ((uint32_t)STEP4_EVICT_BLOCKS * UFS_BLOCK_SIZE)
#define STEP4_PERSIST_SIZE 5000u
#define STEP4_LOOP_COUNT 1080u

static task_t step4_prep_task;
static uint8_t step4_big_data[STEP4_BIG_SIZE];
static uint8_t step4_dirbuf[2048];

static uint8_t step4_big_byte(uint32_t i) {
  return (uint8_t)((i * 37u + 11u) & 0xffu);
}

static uint8_t step4_persist_byte(uint32_t i) {
  return (uint8_t)((i * 13u + 97u) & 0xffu);
}

static void step4_many_path(char *buf, uint32_t i) {
  static const char hex[] = "0123456789abcdef";
  const char *prefix = "/l4p/many/f";
  int n = 0;
  while (prefix[n]) {
    buf[n] = prefix[n];
    n++;
  }
  buf[n++] = hex[(i >> 8) & 15u];
  buf[n++] = hex[(i >> 4) & 15u];
  buf[n++] = hex[i & 15u];
  buf[n] = '\0';
}

static bool step4_has_dirent(const char *buf, int nread, const char *name) {
  size_t len = strlen(name);
  for (int off = 0; off + (int)sizeof(struct ufs_dirent) <= nread;
       off += UFS_DIRENT_SIZE) {
    const struct ufs_dirent *de = (const struct ufs_dirent *)(buf + off);
    if (memcmp(de->name, name, len) == 0 && de->name[len] == '\0')
      return true;
  }
  return false;
}

static void step4_delay_ms(uint32_t ms) {
  uint64_t until = io_read(AM_TIMER_UPTIME).us + (uint64_t)ms * 1000u;
  while (io_read(AM_TIMER_UPTIME).us < until)
    yield();
}

/* 打开 path 并校验文件完整内容（逐字节 pattern）与 EOF / SEEK_END。 */
static void step4_check_pattern(const char *path, uint32_t size,
                                uint8_t (*pat)(uint32_t), const char *msg) {
  int fd = vfs->open(path, O_RDONLY);
  panic_on(fd < 0, msg);
  struct ufs_stat st;
  panic_on(vfs->fstat(fd, &st) != 0 || st.type != T_FILE || st.id == 0 ||
               st.size != size,
           msg);
  uint8_t chunk[256];
  uint32_t off = 0;
  while (off < size) {
    uint32_t n = size - off;
    if (n > sizeof(chunk))
      n = sizeof(chunk);
    int got = vfs->read(fd, chunk, (int)n);
    panic_on(got != (int)n, msg);
    for (uint32_t i = 0; i < n; i++)
      panic_on(chunk[i] != pat(off + i), msg);
    off += n;
  }
  panic_on(vfs->read(fd, chunk, 1) != 0, msg);
  panic_on(vfs->lseek(fd, 0, SEEK_END) != (int)size, msg);
  panic_on(vfs->close(fd) != 0, msg);
}

static void step4_prep_worker(void *arg) {
  (void)arg;
  struct ufs_stat st, st2;
  char small[64];
  uint8_t chunk[256];

  /* ---- 阶段 2：同一镜像重启后的持久化验收 ---- */
  int probe = vfs->open("/l4p/persist.bin", O_RDONLY);
  if (probe >= 0) {
    panic_on(vfs->close(probe) != 0, "step4: close probe failed");
    step4_check_pattern("/l4p/persist.bin", STEP4_PERSIST_SIZE,
                        step4_persist_byte,
                        "step4: persisted persist.bin mismatch");
    step4_check_pattern("/l4p/big", STEP4_BIG_SIZE, step4_big_byte,
                        "step4: persisted big mismatch");

    int nfd = vfs->open("/l4p/sub/y/f.bin", O_RDONLY);
    panic_on(nfd < 0, "step4: persisted nested file missing");
    panic_on(vfs->fstat(nfd, &st) != 0 || st.type != T_FILE || st.size != 9,
             "step4: persisted nested fstat mismatch");
    memset(small, 0, sizeof(small));
    panic_on(vfs->read(nfd, small, 9) != 9 ||
                 memcmp(small, "relative\n", 9) != 0,
             "step4: persisted nested content mismatch");
    panic_on(vfs->read(nfd, small, 1) != 0, "step4: nested not EOF");
    panic_on(vfs->close(nfd) != 0, "step4: close persisted nested failed");

    int dfd = vfs->open("/l4p", O_RDONLY);
    panic_on(dfd < 0, "step4: persisted /l4p open failed");
    panic_on(vfs->fstat(dfd, &st) != 0 || st.type != T_DIR || st.id == 0 ||
                 st.size % UFS_DIRENT_SIZE != 0,
             "step4: persisted /l4p fstat mismatch");
    int dn = vfs->read(dfd, (char *)step4_dirbuf, sizeof(step4_dirbuf));
    panic_on(dn < 0 ||
                 !step4_has_dirent((char *)step4_dirbuf, dn, "persist.bin") ||
                 !step4_has_dirent((char *)step4_dirbuf, dn, "big") ||
                 !step4_has_dirent((char *)step4_dirbuf, dn, "sub"),
             "step4: persisted /l4p entries missing");
    panic_on(vfs->close(dfd) != 0, "step4: close persisted /l4p failed");

    int h2 = vfs->open("/l4p/h2", O_RDONLY);
    panic_on(h2 < 0, "step4: persisted h2 missing");
    panic_on(vfs->fstat(h2, &st) != 0 || st.type != T_FILE || st.size != 9,
             "step4: persisted h2 fstat mismatch");
    panic_on(vfs->read(h2, small, 9) != 9 || memcmp(small, "link-data", 9) != 0,
             "step4: persisted h2 content mismatch");
    panic_on(vfs->close(h2) != 0, "step4: close persisted h2 failed");
    panic_on(vfs->open("/l4p/h1", O_RDONLY) >= 0,
             "step4: persisted unlinked h1 reappeared");
    panic_on(vfs->open("/l4p/u", O_RDONLY) >= 0,
             "step4: persisted unlinked u reappeared");
    panic_on(vfs->open("/l4p/loop", O_RDONLY) >= 0,
             "step4: persisted unlinked loop reappeared");

    printf("[step4] PERSIST PASS: rebooted same image, files/dirs intact\n");
    for (;;)
      yield();
  }

  /* ---- 阶段 1：功能与回收验收 ---- */
  panic_on(vfs->chdir("/") != 0, "step4: chdir / failed");
  panic_on(vfs->mkdir("/l4p") != 0, "step4: mkdir /l4p failed");

  int dfd = vfs->open("/l4p", O_RDONLY);
  panic_on(dfd < 0, "step4: open /l4p failed");
  panic_on(vfs->fstat(dfd, &st) != 0 || st.type != T_DIR || st.id == 0 ||
               st.size < 2 * UFS_DIRENT_SIZE || st.size % UFS_DIRENT_SIZE != 0,
           "step4: /l4p fstat mismatch");
  int dn = vfs->read(dfd, (char *)step4_dirbuf, sizeof(step4_dirbuf));
  panic_on(dn < (int)(2 * UFS_DIRENT_SIZE) ||
               !step4_has_dirent((char *)step4_dirbuf, dn, ".") ||
               !step4_has_dirent((char *)step4_dirbuf, dn, ".."),
           "step4: /l4p missing ./.. entries");
  panic_on(vfs->close(dfd) != 0, "step4: close /l4p failed");
  panic_on(vfs->mkdir("/l4p") >= 0, "step4: duplicate mkdir accepted");
  panic_on(vfs->mkdir("/no-such-parent/x") >= 0,
           "step4: mkdir with missing parent accepted");

  /* 相对路径、嵌套目录、chdir("..") */
  panic_on(vfs->chdir("/l4p") != 0, "step4: chdir /l4p failed");
  panic_on(vfs->mkdir("sub") != 0, "step4: mkdir sub failed");
  panic_on(vfs->mkdir("sub/y") != 0, "step4: mkdir sub/y failed");
  panic_on(vfs->chdir("sub") != 0, "step4: chdir sub failed");
  int ffd = vfs->open("y/f.bin", O_CREAT | O_RDWR);
  panic_on(ffd < 0, "step4: relative O_CREAT failed");
  panic_on(vfs->write(ffd, "relative\n", 9) != 9,
           "step4: relative write failed");
  panic_on(vfs->close(ffd) != 0, "step4: close relative file failed");
  int nfd = vfs->open("y/f.bin", O_RDONLY);
  panic_on(nfd < 0, "step4: relative open under cwd failed");
  panic_on(vfs->read(nfd, small, 16) != 9 ||
               memcmp(small, "relative\n", 9) != 0,
           "step4: relative readback mismatch");
  panic_on(vfs->close(nfd) != 0, "step4: close relative read fd failed");
  panic_on(vfs->chdir("..") != 0, "step4: chdir .. failed");
  nfd = vfs->open("sub/y/f.bin", O_RDONLY);
  panic_on(nfd < 0, "step4: relative open after chdir .. failed");
  panic_on(vfs->read(nfd, small, 16) != 9 ||
               memcmp(small, "relative\n", 9) != 0,
           "step4: chdir .. readback mismatch");
  panic_on(vfs->close(nfd) != 0, "step4: close chdir .. fd failed");

  int subfd = vfs->open("/l4p/sub", O_RDONLY);
  panic_on(subfd < 0, "step4: open /l4p/sub failed");
  panic_on(vfs->fstat(subfd, &st) != 0 || st.type != T_DIR ||
               st.size % UFS_DIRENT_SIZE != 0,
           "step4: /l4p/sub fstat mismatch");
  dn = vfs->read(subfd, (char *)step4_dirbuf, sizeof(step4_dirbuf));
  panic_on(dn < 0 || !step4_has_dirent((char *)step4_dirbuf, dn, "y") ||
               !step4_has_dirent((char *)step4_dirbuf, dn, ".") ||
               !step4_has_dirent((char *)step4_dirbuf, dn, ".."),
           "step4: /l4p/sub entries missing");
  panic_on(vfs->close(subfd) != 0, "step4: close /l4p/sub failed");

  /* 空文件、基本 write/lseek/EOF、权限检查 */
  int efd = vfs->open("/l4p/empty", O_CREAT | O_RDWR);
  panic_on(efd < 0, "step4: create empty failed");
  panic_on(vfs->fstat(efd, &st) != 0 || st.type != T_FILE || st.id == 0 ||
               st.size != 0,
           "step4: empty file fstat mismatch");
  panic_on(vfs->close(efd) != 0, "step4: close empty failed");

  int afd = vfs->open("/l4p/a", O_CREAT | O_RDWR);
  panic_on(afd < 0, "step4: create a failed");
  panic_on(vfs->write(afd, "abc", 3) != 3, "step4: write abc failed");
  panic_on(vfs->lseek(afd, 0, SEEK_SET) != 0, "step4: SEEK_SET failed");
  panic_on(vfs->read(afd, small, 16) != 3 || memcmp(small, "abc", 3) != 0,
           "step4: read abc failed");
  panic_on(vfs->lseek(afd, 1, SEEK_CUR) != 4, "step4: SEEK_CUR failed");
  panic_on(vfs->lseek(afd, -2, SEEK_CUR) != 2, "step4: SEEK_CUR back failed");
  panic_on(vfs->read(afd, small, 1) != 1 || small[0] != 'c',
           "step4: SEEK_CUR read mismatch");
  panic_on(vfs->lseek(afd, 0, SEEK_END) != 3,
           "step4: SEEK_END position mismatch");
  panic_on(vfs->write(afd, "def", 3) != 3, "step4: append def failed");
  panic_on(vfs->lseek(afd, 0, SEEK_SET) != 0, "step4: rewind failed");
  panic_on(vfs->read(afd, small, 6) != 6 || memcmp(small, "abcdef", 6) != 0,
           "step4: append readback mismatch");
  panic_on(vfs->read(afd, small, 1) != 0, "step4: read not at EOF");
  panic_on(vfs->lseek(afd, -1, SEEK_SET) >= 0, "step4: negative lseek ok");
  panic_on(vfs->lseek(afd, 0, 12345) >= 0, "step4: bad whence ok");
  panic_on(vfs->close(afd) != 0, "step4: close a failed");

  int ro = vfs->open("/l4p/a", O_RDONLY);
  panic_on(ro < 0, "step4: open a ro failed");
  panic_on(vfs->write(ro, "x", 1) >= 0, "step4: write on O_RDONLY ok");
  panic_on(vfs->close(ro) != 0, "step4: close a ro failed");
  int wo = vfs->open("/l4p/a", O_WRONLY);
  panic_on(wo < 0, "step4: open a wo failed");
  panic_on(vfs->read(wo, small, 1) >= 0, "step4: read on O_WRONLY ok");
  panic_on(vfs->close(wo) != 0, "step4: close a wo failed");
  panic_on(vfs->open("/l4p/a", O_WRONLY | O_RDWR) >= 0,
           "step4: invalid open flags accepted");
  panic_on(vfs->open("/l4p", O_WRONLY) >= 0,
           "step4: open dir O_WRONLY accepted");
  panic_on(vfs->mkdir("/l4p/a/child") >= 0, "step4: mkdir under file accepted");

  /* 跨 4 KiB 边界 + 稀疏空洞读取 */
  int cfd = vfs->open("/l4p/cross", O_CREAT | O_RDWR);
  panic_on(cfd < 0, "step4: create cross failed");
  panic_on(vfs->lseek(cfd, UFS_BLOCK_SIZE - 6, SEEK_SET) !=
               (int)(UFS_BLOCK_SIZE - 6),
           "step4: cross seek failed");
  uint8_t pat[20];
  for (uint32_t i = 0; i < sizeof(pat); i++)
    pat[i] = (uint8_t)(i * 7u + 3u);
  panic_on(vfs->write(cfd, pat, sizeof(pat)) != (int)sizeof(pat),
           "step4: cross write failed");
  panic_on(vfs->fstat(cfd, &st) != 0 ||
               st.size != UFS_BLOCK_SIZE + sizeof(pat) - 6,
           "step4: cross fstat mismatch");
  panic_on(vfs->lseek(cfd, 0, SEEK_SET) != 0, "step4: cross rewind failed");
  uint32_t total = 0;
  while (total < UFS_BLOCK_SIZE + sizeof(pat) - 6) {
    uint32_t n = UFS_BLOCK_SIZE + sizeof(pat) - 6 - total;
    if (n > sizeof(chunk))
      n = sizeof(chunk);
    int got = vfs->read(cfd, chunk, (int)n);
    panic_on(got != (int)n, "step4: cross read short");
    for (uint32_t i = 0; i < n; i++) {
      uint32_t pos = total + i;
      uint8_t want =
          pos < UFS_BLOCK_SIZE - 6 ? 0 : pat[pos - (UFS_BLOCK_SIZE - 6)];
      panic_on(chunk[i] != want, "step4: cross data mismatch");
    }
    total += n;
  }
  panic_on(vfs->lseek(cfd, 0, SEEK_END) !=
               (int)(UFS_BLOCK_SIZE + sizeof(pat) - 6),
           "step4: cross SEEK_END mismatch");
  panic_on(vfs->close(cfd) != 0, "step4: close cross failed");

  /* 多块 + 一级间接块大文件，以及共享 inode 缓存 */
  for (uint32_t i = 0; i < STEP4_BIG_SIZE; i++)
    step4_big_data[i] = step4_big_byte(i);
  int bfd = vfs->open("/l4p/big", O_CREAT | O_RDWR);
  panic_on(bfd < 0, "step4: create big failed");
  panic_on(vfs->write(bfd, step4_big_data, STEP4_BIG_SIZE) !=
               (int)STEP4_BIG_SIZE,
           "step4: big write failed");
  panic_on(vfs->close(bfd) != 0, "step4: close big failed");
  step4_check_pattern("/l4p/big", STEP4_BIG_SIZE, step4_big_byte,
                      "step4: big readback mismatch");

  /* 160 块 > 128 项块缓存：验证脏块淘汰写回后的内容完整性与块回收 */
  uint8_t *ev = pmm->alloc(STEP4_EVICT_SIZE);
  panic_on(!ev, "step4: alloc evict buffer failed");
  for (uint32_t i = 0; i < STEP4_EVICT_SIZE; i++)
    ev[i] = (uint8_t)(i * 5u + 1u);
  int evfd = vfs->open("/l4p/evict", O_CREAT | O_RDWR);
  panic_on(evfd < 0, "step4: create evict file failed");
  panic_on(vfs->write(evfd, ev, STEP4_EVICT_SIZE) != (int)STEP4_EVICT_SIZE,
           "step4: evict write failed");
  panic_on(vfs->fstat(evfd, &st) != 0 || st.size != STEP4_EVICT_SIZE,
           "step4: evict fstat mismatch");
  panic_on(vfs->close(evfd) != 0, "step4: close evict write fd failed");
  evfd = vfs->open("/l4p/evict", O_RDONLY);
  panic_on(evfd < 0, "step4: reopen evict file failed");
  uint32_t evoff = 0;
  while (evoff < STEP4_EVICT_SIZE) {
    uint32_t n = STEP4_EVICT_SIZE - evoff;
    if (n > sizeof(chunk))
      n = sizeof(chunk);
    int got = vfs->read(evfd, chunk, (int)n);
    panic_on(got != (int)n, "step4: evict read short");
    for (uint32_t i = 0; i < n; i++)
      panic_on(chunk[i] != ev[evoff + i], "step4: evict data mismatch");
    evoff += n;
  }
  panic_on(vfs->read(evfd, chunk, 1) != 0, "step4: evict not at EOF");
  panic_on(vfs->close(evfd) != 0, "step4: close evict read fd failed");
  panic_on(vfs->unlink("/l4p/evict") != 0, "step4: unlink evict failed");
  pmm->free(ev);

  int s0 = vfs->open("/l4p/share", O_CREAT | O_RDWR);
  panic_on(s0 < 0, "step4: create share failed");
  panic_on(vfs->write(s0, "hello", 5) != 5, "step4: share write1 failed");
  int s1 = vfs->open("/l4p/share", O_RDWR);
  panic_on(s1 < 0, "step4: open share second fd failed");
  panic_on(vfs->write(s0, "-world", 6) != 6, "step4: share write2 failed");
  panic_on(vfs->fstat(s1, &st) != 0 || st.size != 11,
           "step4: shared inode size not visible");
  panic_on(vfs->lseek(s1, 0, SEEK_SET) != 0, "step4: share lseek failed");
  panic_on(vfs->read(s1, small, 11) != 11 ||
               memcmp(small, "hello-world", 11) != 0,
           "step4: shared inode data mismatch");
  panic_on(vfs->close(s0) != 0 || vfs->close(s1) != 0,
           "step4: close share failed");

  /* 硬链接与 unlink 语义 */
  int hfd = vfs->open("/l4p/h1", O_CREAT | O_RDWR);
  panic_on(hfd < 0, "step4: create h1 failed");
  panic_on(vfs->write(hfd, "link-data", 9) != 9, "step4: write h1 failed");
  panic_on(vfs->close(hfd) != 0, "step4: close h1 failed");
  panic_on(vfs->link("/l4p/h1", "/l4p/h2") != 0, "step4: link failed");

  int h1 = vfs->open("/l4p/h1", O_RDONLY);
  int h2 = vfs->open("/l4p/h2", O_RDONLY);
  panic_on(h1 < 0 || h2 < 0, "step4: open hard links failed");
  panic_on(vfs->fstat(h1, &st) != 0 || vfs->fstat(h2, &st2) != 0 ||
               st.type != T_FILE || st2.type != T_FILE || st.id != st2.id ||
               st.size != 9,
           "step4: hard link fstat mismatch");
  panic_on(vfs->read(h2, small, 9) != 9 || memcmp(small, "link-data", 9) != 0,
           "step4: hard link read mismatch");
  panic_on(vfs->close(h1) != 0 || vfs->close(h2) != 0,
           "step4: close hard links failed");

  panic_on(vfs->link("/l4p/sub", "/l4p/sub2") >= 0, "step4: link dir accepted");
  panic_on(vfs->link("/l4p/nope", "/l4p/nope2") >= 0,
           "step4: link missing source accepted");
  panic_on(vfs->link("/l4p/h1", "/l4p/h2") >= 0,
           "step4: link over existing name accepted");
  panic_on(vfs->unlink("/l4p/sub") >= 0, "step4: unlink dir accepted");
  panic_on(vfs->unlink("/no-such-file") >= 0, "step4: unlink missing accepted");
  panic_on(vfs->unlink("/l4p/h1") != 0, "step4: unlink h1 failed");
  panic_on(vfs->open("/l4p/h1", O_RDONLY) >= 0,
           "step4: unlinked h1 still accessible");
  int h2r = vfs->open("/l4p/h2", O_RDONLY);
  panic_on(h2r < 0, "step4: h2 inaccessible after unlink h1");
  panic_on(vfs->read(h2r, small, 9) != 9 || memcmp(small, "link-data", 9) != 0,
           "step4: h2 content mismatch");
  panic_on(vfs->close(h2r) != 0, "step4: close h2 failed");

  /* unlink 已打开文件：原 fd 仍可读写，close 后才回收 */
  int ufd = vfs->open("/l4p/u", O_CREAT | O_RDWR);
  panic_on(ufd < 0, "step4: create u failed");
  panic_on(vfs->write(ufd, "openunlink", 10) != 10, "step4: write u failed");
  panic_on(vfs->unlink("/l4p/u") != 0, "step4: unlink open file failed");
  panic_on(vfs->lseek(ufd, 0, SEEK_SET) != 0, "step4: lseek unlinked failed");
  panic_on(vfs->read(ufd, small, 10) != 10 ||
               memcmp(small, "openunlink", 10) != 0,
           "step4: read unlinked fd failed");
  panic_on(vfs->lseek(ufd, 0, SEEK_END) != 10,
           "step4: SEEK_END unlinked failed");
  panic_on(vfs->write(ufd, "!", 1) != 1, "step4: write unlinked fd failed");
  panic_on(vfs->fstat(ufd, &st) != 0 || st.size != 11,
           "step4: fstat unlinked fd mismatch");
  panic_on(vfs->lseek(ufd, 0, SEEK_SET) != 0, "step4: rewind unlinked failed");
  panic_on(vfs->read(ufd, small, 11) != 11 ||
               memcmp(small, "openunlink!", 11) != 0,
           "step4: unlinked fd content mismatch");
  panic_on(vfs->close(ufd) != 0, "step4: close unlinked fd failed");
  panic_on(vfs->open("/l4p/u", O_RDONLY) >= 0,
           "step4: unlinked file reappeared");

  /* 反复创建/删除应回收 inode（ninodes=1024；1080 次不泄漏则 inode 复用） */
  uint32_t first_loop_ino = 0;
  for (uint32_t i = 0; i < STEP4_LOOP_COUNT; i++) {
    int lf = vfs->open("/l4p/loop", O_CREAT | O_RDWR);
    panic_on(lf < 0, "step4: reclaim loop create failed");
    struct ufs_stat lst;
    panic_on(vfs->fstat(lf, &lst) != 0 || lst.id == 0,
             "step4: reclaim loop fstat failed");
    if (i == 0)
      first_loop_ino = lst.id;
    else
      panic_on(lst.id != first_loop_ino,
               "step4: unlinked inode was not reclaimed");
    panic_on(vfs->close(lf) != 0, "step4: reclaim loop close failed");
    panic_on(vfs->unlink("/l4p/loop") != 0,
             "step4: reclaim loop unlink failed");
  }

  /* 多块目录：150 项跨越 2 个目录块，unlink 压缩后仍能正确查找 */
  panic_on(vfs->mkdir("/l4p/many") != 0, "step4: mkdir many failed");
  char many_path[64];
  for (uint32_t i = 0; i < 150u; i++) {
    step4_many_path(many_path, i);
    int mf = vfs->open(many_path, O_CREAT | O_RDWR);
    panic_on(mf < 0, "step4: create many file failed");
    char c = (char)('A' + (i % 26u));
    panic_on(vfs->write(mf, &c, 1) != 1, "step4: write many file failed");
    panic_on(vfs->close(mf) != 0, "step4: close many file failed");
  }
  int mdfd = vfs->open("/l4p/many", O_RDONLY);
  panic_on(mdfd < 0, "step4: open many dir failed");
  panic_on(vfs->fstat(mdfd, &st) != 0 || st.type != T_DIR ||
               st.size != (2u + 150u) * UFS_DIRENT_SIZE,
           "step4: many dir size mismatch");
  panic_on(vfs->close(mdfd) != 0, "step4: close many dir failed");
  for (uint32_t i = 0; i < 150u; i += 2) {
    step4_many_path(many_path, i);
    panic_on(vfs->unlink(many_path) != 0, "step4: unlink many file failed");
  }
  for (uint32_t i = 0; i < 150u; i++) {
    step4_many_path(many_path, i);
    int mf = vfs->open(many_path, O_RDONLY);
    if ((i & 1u) == 0) {
      panic_on(mf >= 0, "step4: unlinked many file still found");
    } else {
      panic_on(mf < 0, "step4: surviving many file missing");
      char c = 0;
      panic_on(vfs->read(mf, &c, 1) != 1 || c != (char)('A' + (i % 26u)),
               "step4: many file content mismatch");
      panic_on(vfs->close(mf) != 0, "step4: close many file failed");
    }
  }
  mdfd = vfs->open("/l4p/many", O_RDONLY);
  panic_on(mdfd < 0, "step4: reopen many dir failed");
  panic_on(vfs->fstat(mdfd, &st) != 0 || st.type != T_DIR ||
               st.size != (2u + 75u) * UFS_DIRENT_SIZE,
           "step4: many dir size after half unlink mismatch");
  panic_on(vfs->close(mdfd) != 0, "step4: close many dir 2 failed");
  for (uint32_t i = 1; i < 150u; i += 2) {
    step4_many_path(many_path, i);
    panic_on(vfs->unlink(many_path) != 0,
             "step4: unlink many remaining failed");
  }
  mdfd = vfs->open("/l4p/many", O_RDONLY);
  panic_on(mdfd < 0, "step4: reopen many dir 3 failed");
  panic_on(vfs->fstat(mdfd, &st) != 0 || st.size != 2u * UFS_DIRENT_SIZE,
           "step4: many dir size after all unlink mismatch");
  panic_on(vfs->close(mdfd) != 0, "step4: close many dir 3 failed");

  /* 写持久化文件，等待 >= 1000ms 供重启验证 */
  int pfd = vfs->open("/l4p/persist.bin", O_CREAT | O_RDWR);
  panic_on(pfd < 0, "step4: create persist failed");
  uint32_t poff = 0;
  while (poff < STEP4_PERSIST_SIZE) {
    uint32_t n = STEP4_PERSIST_SIZE - poff;
    if (n > sizeof(chunk))
      n = sizeof(chunk);
    for (uint32_t i = 0; i < n; i++)
      chunk[i] = step4_persist_byte(poff + i);
    int w = vfs->write(pfd, chunk, (int)n);
    panic_on(w != (int)n, "step4: persist write failed");
    poff += n;
  }
  panic_on(vfs->fstat(pfd, &st) != 0 || st.size != STEP4_PERSIST_SIZE,
           "step4: persist fstat mismatch");
  panic_on(vfs->close(pfd) != 0, "step4: close persist failed");

  step4_delay_ms(1200);
  printf("[step4] PASS: functional, hardlink/unlink, reclaim, %u-byte big + "
         "indirect; reboot same image for persistence\n",
         (unsigned)STEP4_BIG_SIZE);
  for (;;)
    yield();
}

static void step4_prep_init(void) {
  panic_on(kmt->create(&step4_prep_task, "step4", step4_prep_worker, NULL) != 0,
           "step4: create task failed");
}

#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 4)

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
  panic_on(kmt->create(&step8_monitor_task, "step8-mon", step8_monitor, NULL) !=
               0,
           "step8_init: create monitor failed");
}

#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 9)

// ---------------------------------------------------------------------------
// 步骤 9：分层压力测试
// Level 1：16 线程抢占/跨核迁移 + 20000 次 create/teardown
// Level 2：ping-pong 信号量丢唤醒探测 + spinlock/pmm 干扰
// Level 3：4 生产者 + 4 消费者括号序列，输出供外部脚本校验
// ---------------------------------------------------------------------------

#ifndef STEP9_DEPTH
#define STEP9_DEPTH 4
#endif

#define STEP9_L1_NTASKS 16
#define STEP9_TEARDOWN_ITERS 20000
#define STEP9_L1_US 2000000ULL
#define STEP9_L2_US 1500000ULL
#define STEP9_L2_MIN_PINGPONG 100
#define STEP9_NPRODUCERS 4
#define STEP9_NCONSUMERS 4

static sem_t step9_park;
static sem_t step9_l2_start;
static sem_t step9_start;
static sem_t step9_ping, step9_pong;
static sem_t step9_empty, step9_fill;
static spinlock_t step9_flock;

static task_t step9_l1_tasks[STEP9_L1_NTASKS];
static task_t step9_l2_pp_tasks[2];
static task_t step9_l2_if_tasks[2];
static task_t step9_prod_tasks[STEP9_NPRODUCERS];
static task_t step9_cons_tasks[STEP9_NCONSUMERS];
static task_t step9_monitor_task;

static unsigned int step9_l1_seen[STEP9_L1_NTASKS];
static unsigned int step9_l1_progress[STEP9_L1_NTASKS];
static int step9_l1_stop;
static int step9_l1_parked;
static int step9_l2_run;
static int step9_l2_done;
static unsigned long step9_ping_count;
static unsigned long step9_pong_count;
static unsigned long step9_spin_count;

static void step9_noop(void *arg) {
  (void)arg;
  for (;;) {
    yield();
  }
}

static void step9_l1_worker(void *arg) {
  int tid = (int)(uintptr_t)arg;
  panic_on(tid < 0 || tid >= STEP9_L1_NTASKS, "step9 l1: bad tid");
  while (!__atomic_load_n(&step9_l1_stop, __ATOMIC_ACQUIRE)) {
    __atomic_fetch_or(&step9_l1_seen[tid], 1u << cpu_current(),
                      __ATOMIC_RELAXED);
    __atomic_add_fetch(&step9_l1_progress[tid], 1, __ATOMIC_RELAXED);
    if (tid & 1) {
      yield();
    } else {
      for (volatile int i = 0; i < 10000; i++) {
      }
    }
  }
  __atomic_add_fetch(&step9_l1_parked, 1, __ATOMIC_ACQ_REL);
  kmt->sem_wait(&step9_park);
  for (;;) {
    yield();
  }
}

static void step9_pingpong_a(void *arg) {
  (void)arg;
  kmt->sem_wait(&step9_l2_start);
  for (;;) {
    kmt->sem_wait(&step9_ping);
    if (!__atomic_load_n(&step9_l2_run, __ATOMIC_ACQUIRE)) {
      kmt->sem_signal(&step9_pong);
      break;
    }
    __atomic_add_fetch(&step9_ping_count, 1, __ATOMIC_RELAXED);
    kmt->sem_signal(&step9_pong);
  }
  __atomic_add_fetch(&step9_l2_done, 1, __ATOMIC_ACQ_REL);
  kmt->sem_wait(&step9_park);
  for (;;) {
    yield();
  }
}

static void step9_pingpong_b(void *arg) {
  (void)arg;
  kmt->sem_wait(&step9_l2_start);
  for (;;) {
    kmt->sem_wait(&step9_pong);
    if (!__atomic_load_n(&step9_l2_run, __ATOMIC_ACQUIRE)) {
      kmt->sem_signal(&step9_ping);
      break;
    }
    __atomic_add_fetch(&step9_pong_count, 1, __ATOMIC_RELAXED);
    kmt->sem_signal(&step9_ping);
  }
  __atomic_add_fetch(&step9_l2_done, 1, __ATOMIC_ACQ_REL);
  kmt->sem_wait(&step9_park);
  for (;;) {
    yield();
  }
}

static void step9_interference(void *arg) {
  int id = (int)(uintptr_t)arg;
  kmt->sem_wait(&step9_l2_start);
  int i = 0;
  while (__atomic_load_n(&step9_l2_run, __ATOMIC_ACQUIRE)) {
    kmt->spin_lock(&step9_flock);
    step9_spin_count++;
    kmt->spin_unlock(&step9_flock);
    size_t sz = (size_t)((i % 7 + 1) * 64);
    void *p = pmm->alloc(sz);
    panic_on(!p, "step9 l2: pmm alloc failed");
    memset(p, id + i, sz);
    pmm->free(p);
    if ((++i & 7) == 0) {
      yield();
    }
  }
  __atomic_add_fetch(&step9_l2_done, 1, __ATOMIC_ACQ_REL);
  kmt->sem_wait(&step9_park);
  for (;;) {
    yield();
  }
}

static void step9_producer(void *arg) {
  (void)arg;
  kmt->sem_wait(&step9_start);
  for (;;) {
    kmt->sem_wait(&step9_empty);
    putch('(');
    kmt->sem_signal(&step9_fill);
  }
}

static void step9_consumer(void *arg) {
  (void)arg;
  kmt->sem_wait(&step9_start);
  for (;;) {
    kmt->sem_wait(&step9_fill);
    putch(')');
    kmt->sem_signal(&step9_empty);
  }
}

static void step9_monitor(void *arg) {
  (void)arg;
  int ncpu = cpu_count();
  unsigned int full = (1u << ncpu) - 1;

  // ---- Level 1: 跨核迁移 / 抢占公平性 ----
  uint64_t t0 = io_read(AM_TIMER_UPTIME).us;
  while (io_read(AM_TIMER_UPTIME).us < t0 + STEP9_L1_US / 2) {
    yield();
  }
  unsigned int mid[STEP9_L1_NTASKS];
  for (int i = 0; i < STEP9_L1_NTASKS; i++) {
    mid[i] = __atomic_load_n(&step9_l1_progress[i], __ATOMIC_ACQUIRE);
  }
  while (io_read(AM_TIMER_UPTIME).us < t0 + STEP9_L1_US) {
    yield();
  }
  bool ok = true;
  for (int i = 0; i < STEP9_L1_NTASKS; i++) {
    unsigned int seen = __atomic_load_n(&step9_l1_seen[i], __ATOMIC_ACQUIRE);
    unsigned int now = __atomic_load_n(&step9_l1_progress[i], __ATOMIC_ACQUIRE);
    if (seen != full || now <= mid[i]) {
      ok = false;
      klog("step9 l1: task %d mask 0x%x want 0x%x progress %u->%u", i, seen,
           full, mid[i], now);
    }
  }
  panic_on(!ok, "step9 level1: migration/starvation check failed");
  __atomic_store_n(&step9_l1_stop, 1, __ATOMIC_RELEASE);
  while (__atomic_load_n(&step9_l1_parked, __ATOMIC_ACQUIRE) <
         STEP9_L1_NTASKS) {
    yield();
  }
  printf("[step9] PASS level1 smp=%d tasks=%d teardowns=%d\n", ncpu,
         STEP9_L1_NTASKS, STEP9_TEARDOWN_ITERS);

  // ---- Level 2: 信号量乒乓 + 自旋锁/PMM 干扰 ----
  __atomic_store_n(&step9_l2_run, 1, __ATOMIC_RELEASE);
  for (int i = 0; i < 4; i++) {
    kmt->sem_signal(&step9_l2_start);
  }
  t0 = io_read(AM_TIMER_UPTIME).us;
  while (io_read(AM_TIMER_UPTIME).us < t0 + STEP9_L2_US) {
    yield();
  }
  unsigned long ping = __atomic_load_n(&step9_ping_count, __ATOMIC_ACQUIRE);
  unsigned long pong = __atomic_load_n(&step9_pong_count, __ATOMIC_ACQUIRE);
  unsigned long spins = __atomic_load_n(&step9_spin_count, __ATOMIC_ACQUIRE);
  panic_on(ping + pong < STEP9_L2_MIN_PINGPONG,
           "step9 level2: pingpong stalled, lost wakeup");
  panic_on(ping == 0 || pong == 0,
           "step9 level2: one pingpong direction stalled");
  panic_on(spins == 0, "step9 level2: interference spinlock stalled");
  __atomic_store_n(&step9_l2_run, 0, __ATOMIC_RELEASE);
  uint64_t deadline = io_read(AM_TIMER_UPTIME).us + 2000000ULL;
  while (__atomic_load_n(&step9_l2_done, __ATOMIC_ACQUIRE) < 4) {
    panic_on(io_read(AM_TIMER_UPTIME).us > deadline,
             "step9 level2: helper threads failed to stop");
    yield();
  }
  printf("[step9] PASS level2 smp=%d pingpong=%lu spins=%lu\n", ncpu,
         ping + pong, spins);

  // ---- Level 3: 生产者-消费者括号序列 ----
  printf("[step9] PAREN_STREAM_BEGIN depth=%d smp=%d\n", STEP9_DEPTH, ncpu);
  for (int i = 0; i < STEP9_NPRODUCERS + STEP9_NCONSUMERS; i++) {
    kmt->sem_signal(&step9_start);
  }
  kmt->sem_wait(&step9_park);
  for (;;) {
    yield();
  }
}

static void step9_init(void) {
  // 从未被调度的任务循环 create/teardown：20000 × 8 KiB 超过整个堆，
  // 若 pmm 泄漏或队列摘链有误会立即失败。
  static task_t stress_task;
  for (int i = 0; i < STEP9_TEARDOWN_ITERS; i++) {
    panic_on(kmt->create(&stress_task, "stress", step9_noop, NULL) != 0,
             "step9 init: create stress failed");
    panic_on(!task_check(&stress_task), "step9 init: invalid stress task");
    kmt->teardown(&stress_task);
    panic_on(stress_task.stack_base != NULL || stress_task.magic == TASK_MAGIC,
             "step9 init: teardown did not release task");
  }

  step9_l1_stop = 0;
  step9_l1_parked = 0;
  step9_l2_run = 0;
  step9_l2_done = 0;
  step9_ping_count = 0;
  step9_pong_count = 0;
  step9_spin_count = 0;
  kmt->spin_init(&step9_flock, "step9 flock");
  kmt->sem_init(&step9_park, "step9 park", 0);
  kmt->sem_init(&step9_l2_start, "step9 l2 start", 0);
  kmt->sem_init(&step9_start, "step9 start", 0);
  kmt->sem_init(&step9_ping, "step9 ping", 1);
  kmt->sem_init(&step9_pong, "step9 pong", 0);
  kmt->sem_init(&step9_empty, "step9 empty", STEP9_DEPTH);
  kmt->sem_init(&step9_fill, "step9 fill", 0);

  for (int i = 0; i < STEP9_L1_NTASKS; i++) {
    step9_l1_seen[i] = 0;
    step9_l1_progress[i] = 0;
    panic_on(kmt->create(&step9_l1_tasks[i], "step9-l1", step9_l1_worker,
                         (void *)(uintptr_t)i) != 0,
             "step9 init: create l1 failed");
  }
  panic_on(kmt->create(&step9_l2_pp_tasks[0], "step9-a", step9_pingpong_a,
                       NULL) != 0,
           "step9 init: create pingpong a failed");
  panic_on(kmt->create(&step9_l2_pp_tasks[1], "step9-b", step9_pingpong_b,
                       NULL) != 0,
           "step9 init: create pingpong b failed");
  for (int i = 0; i < 2; i++) {
    panic_on(kmt->create(&step9_l2_if_tasks[i], "step9-if", step9_interference,
                         (void *)(uintptr_t)i) != 0,
             "step9 init: create interference failed");
  }
  for (int i = 0; i < STEP9_NPRODUCERS; i++) {
    panic_on(kmt->create(&step9_prod_tasks[i], "step9-prod", step9_producer,
                         NULL) != 0,
             "step9 init: create producer failed");
  }
  for (int i = 0; i < STEP9_NCONSUMERS; i++) {
    panic_on(kmt->create(&step9_cons_tasks[i], "step9-cons", step9_consumer,
                         NULL) != 0,
             "step9 init: create consumer failed");
  }
  panic_on(kmt->create(&step9_monitor_task, "step9-mon", step9_monitor, NULL) !=
               0,
           "step9 init: create monitor failed");
}

#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 10)

// ---------------------------------------------------------------------------
// 步骤 10：dev 驱动集成验收
// 打开 dev->init()，检查 input/fb/tty1/tty2/sda 五个设备以及 input-task、
// tty-task 双后台守护线程在时钟心跳驱动下稳定运行。
// ---------------------------------------------------------------------------

static task_t step10_monitor_task;

static void step10_monitor(void *arg) {
  (void)arg;
  device_t *in_dev = dev->lookup("input");
  device_t *fb_dev = dev->lookup("fb");
  device_t *tty1_dev = dev->lookup("tty1");
  device_t *tty2_dev = dev->lookup("tty2");
  device_t *sd_dev = dev->lookup("sda");
  panic_on(!in_dev || !fb_dev || !tty1_dev || !tty2_dev || !sd_dev,
           "step10: device lookup returned NULL");

  input_t *in = in_dev->ptr;
  fb_t *fb = fb_dev->ptr;
  tty_t *tty1 = tty1_dev->ptr;
  tty_t *tty2 = tty2_dev->ptr;
  sd_t *sd = sd_dev->ptr;
  panic_on(!in || !fb || !tty1 || !tty2 || !sd,
           "step10: device private ptr NULL");
  panic_on(fb->info->width == 0 || fb->info->height == 0,
           "step10: invalid framebuffer geometry");
  panic_on(tty1->size == 0 || tty2->size == 0,
           "step10: tty buffers not initialized");
  panic_on(sd->blkcnt == 0 || sd->blksz == 0, "step10: sda not probed");

  // 验证 sda 驱动可实际读块。
  unsigned char blk[64];
  int nread = sd_dev->ops->read(sd_dev, 0, blk, sizeof(blk));
  panic_on(nread != (int)sizeof(blk), "step10: sda block read failed");

  kmt->spin_lock(&in->lock);
  int f0 = in->front, r0 = in->rear;
  kmt->spin_unlock(&in->lock);

  uint64_t start = io_read(AM_TIMER_UPTIME).us;
  while (io_read(AM_TIMER_UPTIME).us < start + 2500000ULL) {
    yield();
  }

  kmt->spin_lock(&in->lock);
  int f1 = in->front, r1 = in->rear;
  kmt->spin_unlock(&in->lock);
  panic_on(f1 == f0, "step10: tty daemon did not consume input events");
  panic_on(r1 == r0, "step10: input daemon did not push heartbeat events");

  printf("[step10] PASS: 5 devices ready, sda=%u x %u B, "
         "input/tty heartbeat front %d->%d rear %d->%d\n",
         (unsigned)sd->blkcnt, (unsigned)sd->blksz, f0, f1, r0, r1);
  for (;;) {
    yield();
  }
}

static void step10_init(void) {
  dev->init();
  static const char *names[] = {"input", "fb", "tty1", "tty2", "sda"};
  for (unsigned i = 0; i < LENGTH(names); i++) {
    panic_on(!dev->lookup(names[i]), "step10: missing device");
  }
  panic_on(kmt->create(&step10_monitor_task, "step10-mon", step10_monitor,
                       NULL) != 0,
           "step10: create monitor failed");
}

#endif

void selftest_init(void) {
#if defined(DEBUG_LOCAL) && (SELFTEST_STEP == 1)
  step1_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 3)
  step3_init();
#elif defined(DEBUG_LOCAL) && defined(L4_SELFTEST) && (SELFTEST_STEP == 4)
  step4_prep_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 4)
  step4_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 5)
  step5_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 6)
  step6_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 7)
  step7_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 8)
  step8_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 9)
  step9_init();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 10)
  step10_init();
#endif
}

void selftest_run(void) {
#if defined(DEBUG_LOCAL) && (SELFTEST_STEP == 1)
  // 步骤 1 的测试线程已在 vfs->init() 之后由 selftest_init() 创建。
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 3)
  // 步骤 3 的测试线程已在 vfs->init() 之后由 selftest_init() 创建。
#elif defined(DEBUG_LOCAL) && defined(L4_SELFTEST) && (SELFTEST_STEP == 4)
  // 步骤 4 自测线程已在 vfs->init() 之后由 selftest_init() 创建。
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 4)
  step4_run();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 5)
  step5_run();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 6)
  step6_run();
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 7)
  // 步骤 7 的测试/监控线程已在 os_init 中创建，idle 直接进入 yield 循环。
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 8)
  // 步骤 8 的测试/监控线程已在 os_init 中创建，idle 直接进入 yield 循环。
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 9)
  // 步骤 9 的测试/监控线程已在 os_init 中创建，idle 直接进入 yield 循环。
#elif defined(DEBUG_LOCAL) && (SELFTEST_STEP == 10)
  // 步骤 10 的监控线程已在 os_init 中创建，idle 直接进入 yield 循环。
#endif
}
