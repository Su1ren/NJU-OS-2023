#include <os.h>
#include <user.h>
#include <devices.h>
#include <ufs.h>
#include <vfs.h>

_Static_assert(sizeof(struct ufs_dirent) == UFS_DIRENT_SIZE,
               "struct ufs_dirent does not match UFS_DIRENT_SIZE");

enum procfs_type {
  PROC_ROOT = 0, // /proc 根目录
  PROC_TID_DIR,  // /proc/<tid> 目录
  PROC_NAME,     // /proc/<tid>/name 文件
  PROC_CPUINFO,  // /proc/cpuinfo 文件
  PROC_MEMINFO,  // /proc/meminfo 文件
};

enum devfs_type {
  DEV_ROOT = 0, // /dev 根目录
  DEV_ZERO,     // /dev/zero 文件
  DEV_NULL,     // /dev/null 文件
  DEV_RANDOM,   // /dev/random 文件
  DEV_SDA,      // /dev/sda 文件
};

struct procfs_priv {
  enum procfs_type type;
  uint32_t tid;
  char name[MAX_NAME_LEN];
  uint32_t name_len;
};

struct devfs_priv {
  enum devfs_type type;
  device_t *dev; // DEV_SDA 指向真实设备 dev_sda，虚拟设备为 NULL
};

// VFS 实验: https://jyywiki.cn/OS/2021/labs/L3.html
// 三个文件系统: ufs (挂载在 /) + procfs (/proc) + devfs (/dev)
// 磁盘设备通过 dev->lookup("sda") 拿到，接口语义见实验页面 2.2 节。
// 注意: 全部 API 除了 vfs->init() 之外都可能被多个线程并发调用。
static device_t *dev_sda; // sda 设备指针，vfs->init() 时初始化
static sem_t vfs_lock; // 全局 VFS 锁，保护全局文件描述符表和挂载点表
static bool vfs_inited; // vfs->init() 完成后置 true，供 teardown 清理使用
static struct ufs_sb sb; // 全局 superblock，vfs->init() 时初始化
static struct vfs_inode root_vfs_inode;  // / 的内存 inode
static struct vfs_inode proc_root_inode; // /proc 的内存 inode
static struct vfs_inode dev_root_inode;  // /dev 的内存 inode
static struct ufs_inode root_disk_inode; // 磁盘上的根 inode 副本
static struct vfs_mount
    mounts[3]; // 挂载点表，挂载点路径、根 inode 和文件系统操作函数指针表

/* =========================================================================
 * 通用 VFS 对象 / 文件描述 / 线程上下文辅助函数
 * ========================================================================= */

static bool vfs_inode_is_static(const struct vfs_inode *ip) {
  return ip == &root_vfs_inode || ip == &proc_root_inode ||
         ip == &dev_root_inode;
}

static void vfs_inode_ref(struct vfs_inode *ip) {
  if (ip)
    ip->refcnt++;
}

static void vfs_inode_unref(struct vfs_inode *ip) {
  if (!ip || ip->refcnt == 0)
    return;
  ip->refcnt--;
  if (ip->refcnt == 0) {
    if (ip->ops && ip->ops->release)
      ip->ops->release(ip);
    if (!vfs_inode_is_static(ip))
      pmm->free(ip);
  }
}

static struct vfs_inode *vfs_inode_alloc(void) {
  struct vfs_inode *ip = pmm->alloc(sizeof(*ip));
  if (!ip)
    return NULL;
  memset(ip, 0, sizeof(*ip));
  ip->refcnt = 1;
  return ip;
}

static struct vfs_file *vfs_file_alloc(struct vfs_inode *inode, int flags) {
  struct vfs_file *f = pmm->alloc(sizeof(*f));
  if (!f)
    return NULL;
  memset(f, 0, sizeof(*f));
  f->inode = inode;
  f->offset = 0;
  f->flags = flags;
  f->refcnt = 1;
  vfs_inode_ref(inode);
  return f;
}

static void vfs_file_ref(struct vfs_file *f) {
  if (f)
    f->refcnt++;
}

static void vfs_file_unref(struct vfs_file *f) {
  if (!f || f->refcnt == 0)
    return;
  f->refcnt--;
  if (f->refcnt == 0) {
    if (f->inode)
      vfs_inode_unref(f->inode);
    pmm->free(f);
  }
}

static void ufs_sync(void);

/* 回收线程的 VFS 上下文：关闭全部 fd、释放 cwd 引用并释放 ctx 本身。
 * 由 kmt_teardown 在将线程摘出调度队列之后、释放其内核栈之前调用。 */
void vfs_task_cleanup(task_t *task) {
  if (!task || !vfs_inited || !task->vfs_ctx)
    return;
  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = task->vfs_ctx;
  if (ctx) {
    task->vfs_ctx = NULL;
    for (int fd = 0; fd < MAX_FDS; fd++) {
      struct vfs_file *f = ctx->fs_table[fd];
      if (f) {
        ctx->fs_table[fd] = NULL;
        vfs_file_unref(f);
      }
    }
    if (ctx->cwd)
      vfs_inode_unref(ctx->cwd);
    pmm->free(ctx);
    ufs_sync();
  }
  kmt->sem_signal(&vfs_lock);
}

/* 取得当前线程的 VFS 上下文；首次调用时惰性创建。调用者需持有 vfs_lock。 */
static struct vfs_ctx *vfs_ctx_get(void) {
  int cpu = cpu_current();
  if (cpu < 0 || cpu >= MAX_CPU)
    return NULL;
  task_t *cur = percpu[cpu].current;
  if (!cur || cur->is_idle)
    return NULL;
  if (cur->vfs_ctx)
    return cur->vfs_ctx;

  struct vfs_ctx *ctx = pmm->alloc(sizeof(*ctx));
  if (!ctx)
    return NULL;
  memset(ctx, 0, sizeof(*ctx));
  ctx->cwd = &root_vfs_inode;
  vfs_inode_ref(ctx->cwd);
  cur->vfs_ctx = ctx;
  return ctx;
}

static struct vfs_file *vfs_fd_get(struct vfs_ctx *ctx, int fd) {
  if (!ctx || fd < 0 || fd >= MAX_FDS)
    return NULL;
  return ctx->fs_table[fd];
}

static int vfs_fd_alloc(struct vfs_ctx *ctx, struct vfs_file *f) {
  if (!ctx || !f)
    return -1;
  for (int fd = 0; fd < MAX_FDS; fd++) {
    if (!ctx->fs_table[fd]) {
      ctx->fs_table[fd] = f;
      return fd;
    }
  }
  return -1;
}

static bool vfs_valid_open_flags(int flags) {
  if (flags < 0)
    return false;
  if (flags & ~(O_RDONLY | O_WRONLY | O_RDWR | O_CREAT))
    return false;
  int acc = flags & (O_WRONLY | O_RDWR);
  if (acc == (O_WRONLY | O_RDWR))
    return false;
  return true;
}

/* =========================================================================
 * ufs 实现：4 KiB 块缓存 + 共享 inode 缓存 + 文件/目录/硬链接操作
 * ========================================================================= */

static struct vfs_inode *ufs_lookup(struct vfs_inode *dir, const char *name);
static int ufs_read(struct vfs_file *file, void *buf, size_t count);
static int ufs_write(struct vfs_file *file, const void *buf, size_t count);
static int ufs_fstat(struct vfs_inode *inode, struct ufs_stat *buf);
static int ufs_create(struct vfs_inode *dir, const char *name, int flags,
                      struct vfs_inode **out);
static int ufs_mkdir(struct vfs_inode *dir, const char *name);
static int ufs_link(struct vfs_inode *dir, const char *name,
                    struct vfs_inode *target);
static int ufs_unlink(struct vfs_inode *dir, const char *name);
static void ufs_release(struct vfs_inode *inode);

static const fs_ops_t ufs_ops = {
    .lookup = ufs_lookup,
    .read = ufs_read,
    .write = ufs_write,
    .fstat = ufs_fstat,
    .create = ufs_create,
    .mkdir = ufs_mkdir,
    .link = ufs_link,
    .unlink = ufs_unlink,
    .release = ufs_release,
};

/* =========================================================================
 * ufs 4 KiB 块缓存（步骤 4 框架）
 *
 * 所有 ufs 磁盘读写都经过这里的缓存层：
 *   - 块号是 ufs 文件系统相对块号，sda 字节偏移 = UFS_BASE + blkno * 4096；
 *   - VFS 全局信号量已经串行化全部 API，缓存本身不再单独加锁；
 *   - 脏块由 VFS API 包装层在修改类操作成功返回前统一写回（ufs_sync），
 *     保证操作返回时磁盘内容一致，满足“最后操作后 1s 内持久化”。
 * ========================================================================= */
#define UFS_BCACHE_ENTRIES 128

struct ufs_bcache_entry {
  uint32_t blkno;
  uint64_t stamp; /* LRU 时间戳 */
  bool valid;
  bool dirty;
  uint8_t data[UFS_BLOCK_SIZE];
};

static struct ufs_bcache_entry ufs_bcache[UFS_BCACHE_ENTRIES];
static uint64_t ufs_bcache_stamp;

static int ufs_raw_block_rw(uint32_t blk, void *buf, bool write) {
  if (!dev_sda || !dev_sda->ops || !buf)
    return -1;
  if (blk >= sb.nblocks)
    return -1;
  uint64_t pos = (uint64_t)UFS_BASE + (uint64_t)blk * UFS_BLOCK_SIZE;
  uint64_t fs_end = (uint64_t)UFS_BASE + (uint64_t)sb.nblocks * UFS_BLOCK_SIZE;
  if (pos + UFS_BLOCK_SIZE > fs_end)
    return -1;
  int n;
  if (write) {
    if (!dev_sda->ops->write)
      return -1;
    n = dev_sda->ops->write(dev_sda, (int)pos, buf, (int)UFS_BLOCK_SIZE);
  } else {
    n = dev_sda->ops->read(dev_sda, (int)pos, buf, (int)UFS_BLOCK_SIZE);
  }
  return n == (int)UFS_BLOCK_SIZE ? 0 : -1;
}

/* 取得 blkno 对应的缓存块（必要时读盘/淘汰脏块）。调用者需持有 vfs_lock。 */
static struct ufs_bcache_entry *ufs_bcache_get(uint32_t blkno) {
  if (!dev_sda || blkno >= sb.nblocks)
    return NULL;

  for (int i = 0; i < UFS_BCACHE_ENTRIES; i++) {
    struct ufs_bcache_entry *e = &ufs_bcache[i];
    if (e->valid && e->blkno == blkno) {
      e->stamp = ++ufs_bcache_stamp;
      return e;
    }
  }

  struct ufs_bcache_entry *victim = NULL;
  for (int i = 0; i < UFS_BCACHE_ENTRIES; i++) {
    if (!ufs_bcache[i].valid) {
      victim = &ufs_bcache[i];
      break;
    }
  }
  if (!victim) {
    uint64_t oldest = ~0ULL;
    for (int i = 0; i < UFS_BCACHE_ENTRIES; i++) {
      if (ufs_bcache[i].stamp < oldest) {
        oldest = ufs_bcache[i].stamp;
        victim = &ufs_bcache[i];
      }
    }
  }
  if (!victim)
    return NULL;

  if (victim->valid && victim->dirty) {
    if (ufs_raw_block_rw(victim->blkno, victim->data, true) != 0)
      return NULL;
  }
  victim->valid = false;
  victim->dirty = false;
  if (ufs_raw_block_rw(blkno, victim->data, false) != 0)
    return NULL;
  victim->blkno = blkno;
  victim->valid = true;
  victim->stamp = ++ufs_bcache_stamp;
  return victim;
}

static int ufs_bcache_read(uint32_t blk, uint32_t off, void *buf,
                           uint32_t count) {
  if (count == 0)
    return 0;
  if (!buf || off > UFS_BLOCK_SIZE || count > UFS_BLOCK_SIZE - off)
    return -1;
  struct ufs_bcache_entry *e = ufs_bcache_get(blk);
  if (!e)
    return -1;
  memcpy(buf, e->data + off, count);
  return 0;
}

static int ufs_bcache_write(uint32_t blk, uint32_t off, const void *buf,
                            uint32_t count) {
  if (count == 0)
    return 0;
  if (!buf || off > UFS_BLOCK_SIZE || count > UFS_BLOCK_SIZE - off)
    return -1;
  struct ufs_bcache_entry *e = ufs_bcache_get(blk);
  if (!e)
    return -1;
  memcpy(e->data + off, buf, count);
  e->dirty = true;
  return 0;
}

static int ufs_bcache_zero(uint32_t blk) {
  struct ufs_bcache_entry *e = ufs_bcache_get(blk);
  if (!e)
    return -1;
  memset(e->data, 0, UFS_BLOCK_SIZE);
  e->dirty = true;
  return 0;
}

/* 把所有脏块写回 sda；返回 0 表示全部落盘。 */
static int ufs_bcache_flush(void) {
  for (int i = 0; i < UFS_BCACHE_ENTRIES; i++) {
    struct ufs_bcache_entry *e = &ufs_bcache[i];
    if (!e->valid || !e->dirty)
      continue;
    if (ufs_raw_block_rw(e->blkno, e->data, true) != 0)
      return -1;
    e->dirty = false;
  }
  return 0;
}

static void ufs_sync(void) {
  if (ufs_bcache_flush() != 0)
    klog("vfs: ufs bcache flush failed");
}

/* 从文件系统相对块 blk 的 off 处读 count 字节（经由块缓存）。 */
static int ufs_disk_read(uint32_t blk, uint32_t off, void *buf,
                         uint32_t count) {
  if (blk >= sb.nblocks)
    return -1;
  return ufs_bcache_read(blk, off, buf, count);
}

static int ufs_read_disk_inode(uint32_t ino, struct ufs_inode *out) {
  if (ino == 0 || ino >= sb.ninodes || !out)
    return -1;
  uint32_t blk = sb.inode_start + ino / UFS_INODES_PER_BLOCK;
  uint32_t off = (ino % UFS_INODES_PER_BLOCK) * UFS_INODE_SIZE;
  return ufs_disk_read(blk, off, out, sizeof(*out));
}

/* 取 inode 的第 file_blk 个数据块号；支持 12 个直接块 + 1 个一级间接块。
 * 返回值：0 = 找到块（*out 有效），1 = 稀疏空洞，-1 = 参数/读盘错误。 */
static int ufs_get_data_block(const struct ufs_inode *di, uint32_t file_blk,
                              uint32_t *out) {
  if (!di || !out)
    return -1;
  if (file_blk < UFS_NDIRECT) {
    if (di->addrs[file_blk] == 0)
      return 1;
    *out = di->addrs[file_blk];
    return 0;
  }
  uint32_t k = file_blk - UFS_NDIRECT;
  if (k >= UFS_ADDRS_PER_BLOCK)
    return -1;
  uint32_t ib = di->addrs[UFS_NDIRECT];
  if (ib == 0)
    return 1;
  uint32_t blk = 0;
  if (ufs_disk_read(ib, k * (uint32_t)sizeof(uint32_t), &blk,
                    (uint32_t)sizeof(blk)) != 0)
    return -1;
  if (blk == 0)
    return 1;
  *out = blk;
  return 0;
}

/* 按 inode 数据字节流读取；文件/目录统一使用。未分配的稀疏块读出全 0。 */
static int ufs_inode_read(const struct ufs_inode *di, uint32_t offset,
                          void *buf, uint32_t count) {
  if (!di || (!buf && count > 0))
    return -1;
  if (offset > di->size || count > di->size - offset)
    return -1;
  uint8_t *dst = buf;
  while (count > 0) {
    uint32_t file_blk = offset / UFS_BLOCK_SIZE;
    uint32_t in_blk = offset % UFS_BLOCK_SIZE;
    uint32_t n = UFS_BLOCK_SIZE - in_blk;
    if (n > count)
      n = count;
    uint32_t blk = 0;
    int r = ufs_get_data_block(di, file_blk, &blk);
    if (r < 0)
      return -1;
    if (r == 1) {
      memset(dst, 0, n);
    } else if (ufs_disk_read(blk, in_blk, dst, n) != 0) {
      return -1;
    }
    offset += n;
    dst += n;
    count -= n;
  }
  return 0;
}

static int ufs_disk_write(uint32_t blk, uint32_t off, const void *buf,
                          uint32_t count) {
  if (blk >= sb.nblocks)
    return -1;
  return ufs_bcache_write(blk, off, buf, count);
}

static int ufs_write_disk_inode(uint32_t ino, const struct ufs_inode *in) {
  if (ino == 0 || ino >= sb.ninodes || !in)
    return -1;
  uint32_t blk = sb.inode_start + ino / UFS_INODES_PER_BLOCK;
  uint32_t off = (ino % UFS_INODES_PER_BLOCK) * UFS_INODE_SIZE;
  return ufs_disk_write(blk, off, in, sizeof(*in));
}

static int ufs_zero_block(uint32_t blk) { return ufs_bcache_zero(blk); }

/* 在位图块里分配第一个 >= first_bit 且 < nbits 的空闲位。 */
static int ufs_bitmap_alloc(uint32_t bmap_start, uint32_t nbits,
                            uint32_t first_bit, uint32_t *out) {
  if (!out || first_bit >= nbits)
    return -1;
  uint32_t bmap_blocks = UFS_BITMAP_BLOCKS(nbits);
  if (bmap_start + bmap_blocks > sb.nblocks)
    return -1;
  for (uint32_t k = 0; k < bmap_blocks; k++) {
    struct ufs_bcache_entry *e = ufs_bcache_get(bmap_start + k);
    if (!e)
      return -1;
    uint32_t base = k * UFS_BLOCK_SIZE * 8u;
    uint32_t lo = first_bit > base ? first_bit - base : 0;
    uint32_t hi = nbits > base ? nbits - base : 0;
    if (hi > UFS_BLOCK_SIZE * 8u)
      hi = UFS_BLOCK_SIZE * 8u;
    if (lo >= hi)
      continue;
    for (uint32_t bit = lo; bit < hi; bit++) {
      uint8_t mask = (uint8_t)(1u << (bit & 7u));
      if (!(e->data[bit >> 3] & mask)) {
        e->data[bit >> 3] |= mask;
        e->dirty = true;
        *out = base + bit;
        return 0;
      }
    }
  }
  return -1;
}

static int ufs_bitmap_clear(uint32_t bmap_start, uint32_t nbits,
                            uint32_t bit_no) {
  if (bit_no >= nbits)
    return -1;
  uint32_t byte = bit_no >> 3;
  uint32_t blk = bmap_start + byte / UFS_BLOCK_SIZE;
  uint32_t off = byte % UFS_BLOCK_SIZE;
  if (blk >= sb.nblocks)
    return -1;
  struct ufs_bcache_entry *e = ufs_bcache_get(blk);
  if (!e)
    return -1;
  e->data[off] &= (uint8_t) ~(1u << (bit_no & 7u));
  e->dirty = true;
  return 0;
}

static int ufs_alloc_inode_ino(uint32_t *out) {
  return ufs_bitmap_alloc(sb.imap_start, sb.ninodes, 1, out);
}

static int ufs_free_inode_ino(uint32_t ino) {
  if (ino == 0 || ino == sb.root_ino)
    return -1;
  return ufs_bitmap_clear(sb.imap_start, sb.ninodes, ino);
}

static int ufs_alloc_data_block(uint32_t *out) {
  if (!out)
    return -1;
  uint32_t b = 0;
  if (ufs_bitmap_alloc(sb.dmap_start, sb.nblocks, sb.data_start, &b) != 0)
    return -1;
  if (ufs_zero_block(b) != 0) {
    (void)ufs_bitmap_clear(sb.dmap_start, sb.nblocks, b);
    return -1;
  }
  *out = b;
  return 0;
}

static int ufs_free_data_block(uint32_t blk) {
  if (blk < sb.data_start || blk >= sb.nblocks)
    return -1;
  return ufs_bitmap_clear(sb.dmap_start, sb.nblocks, blk);
}

static int ufs_get_or_alloc_data_block(struct ufs_inode *di, uint32_t file_blk,
                                       uint32_t *out) {
  if (!di || !out)
    return -1;
  if (file_blk < UFS_NDIRECT) {
    uint32_t b = di->addrs[file_blk];
    if (b == 0) {
      if (ufs_alloc_data_block(&b) != 0)
        return -1;
      di->addrs[file_blk] = b;
    }
    *out = b;
    return 0;
  }
  uint32_t k = file_blk - UFS_NDIRECT;
  if (k >= UFS_ADDRS_PER_BLOCK)
    return -1;
  uint32_t ib = di->addrs[UFS_NDIRECT];
  if (ib == 0) {
    if (ufs_alloc_data_block(&ib) != 0)
      return -1;
    di->addrs[UFS_NDIRECT] = ib;
  }
  uint32_t off = k * (uint32_t)sizeof(uint32_t);
  uint32_t b = 0;
  if (ufs_disk_read(ib, off, &b, (uint32_t)sizeof(b)) != 0)
    return -1;
  if (b == 0) {
    if (ufs_alloc_data_block(&b) != 0)
      return -1;
    if (ufs_disk_write(ib, off, &b, (uint32_t)sizeof(b)) != 0)
      return -1;
  }
  *out = b;
  return 0;
}

static int ufs_inode_write_data(struct ufs_inode *di, uint32_t offset,
                                const void *buf, uint32_t count) {
  if (!di || (!buf && count > 0))
    return -1;
  if (count == 0)
    return 0;
  if ((uint64_t)offset + count > UFS_MAX_FILE_SIZE)
    return -1;
  const uint8_t *src = buf;
  while (count > 0) {
    uint32_t file_blk = offset / UFS_BLOCK_SIZE;
    uint32_t in_blk = offset % UFS_BLOCK_SIZE;
    uint32_t n = UFS_BLOCK_SIZE - in_blk;
    if (n > count)
      n = count;
    uint32_t blk = 0;
    if (ufs_get_or_alloc_data_block(di, file_blk, &blk) != 0)
      return -1;
    if (ufs_disk_write(blk, in_blk, src, n) != 0)
      return -1;
    offset += n;
    src += n;
    count -= n;
    if (offset > di->size)
      di->size = offset;
  }
  return 0;
}

static int ufs_dir_find(const struct ufs_inode *dir_di, const char *name,
                        uint32_t *ino_out) {
  if (!dir_di || !name || !ino_out)
    return -1;
  size_t len = strlen(name);
  if (len == 0 || len > UFS_NAME_MAX)
    return -1;
  if (dir_di->size % UFS_DIRENT_SIZE != 0)
    return -1;
  for (uint32_t off = 0; off < dir_di->size; off += UFS_DIRENT_SIZE) {
    struct ufs_dirent de;
    if (ufs_inode_read(dir_di, off, &de, sizeof(de)) != 0)
      return -1;
    if (memcmp(de.name, name, len) == 0 && de.name[len] == '\0' &&
        de.inode != 0) {
      *ino_out = de.inode;
      return 1;
    }
  }
  return 0;
}

static int ufs_dir_add_entry(struct vfs_inode *dir_vfs, const char *name,
                             uint32_t ino) {
  if (!dir_vfs || dir_vfs->type != T_DIR || !dir_vfs->priv || !name)
    return -1;
  size_t len = strlen(name);
  if (len == 0 || len > UFS_NAME_MAX || strcmp(name, ".") == 0 ||
      strcmp(name, "..") == 0)
    return -1;
  struct ufs_inode *dir_di = dir_vfs->priv;
  uint32_t existing = 0;
  if (ufs_dir_find(dir_di, name, &existing) != 0)
    return -1;
  struct ufs_dirent de;
  memset(&de, 0, sizeof(de));
  de.inode = ino;
  memcpy(de.name, name, len);
  uint32_t old_size = dir_di->size;
  if (ufs_inode_write_data(dir_di, dir_di->size, &de, sizeof(de)) != 0)
    return -1;
  if (ufs_write_disk_inode(dir_vfs->ino, dir_di) != 0) {
    dir_di->size = old_size;
    return -1;
  }
  dir_vfs->size = dir_di->size;
  return 0;
}

/* 删除目录项并把后续目录项前移，保持目录数据紧凑且 size 仍是 32 的倍数。
 * 可选通过 ino_out 返回被删除项的 inode 号。 */
static int ufs_dir_remove_entry(struct vfs_inode *dir_vfs, const char *name,
                                uint32_t *ino_out) {
  if (!dir_vfs || dir_vfs->type != T_DIR || !dir_vfs->priv || !name)
    return -1;
  size_t len = strlen(name);
  if (len == 0 || len > UFS_NAME_MAX)
    return -1;
  struct ufs_inode *dir_di = dir_vfs->priv;
  if (dir_di->size % UFS_DIRENT_SIZE != 0)
    return -1;

  uint32_t found_off = 0;
  uint32_t found_ino = 0;
  bool found = false;
  for (uint32_t off = 0; off < dir_di->size; off += UFS_DIRENT_SIZE) {
    struct ufs_dirent de;
    if (ufs_inode_read(dir_di, off, &de, sizeof(de)) != 0)
      return -1;
    if (memcmp(de.name, name, len) == 0 && de.name[len] == '\0' &&
        de.inode != 0) {
      found = true;
      found_off = off;
      found_ino = de.inode;
      break;
    }
  }
  if (!found)
    return -1;

  uint32_t old_size = dir_di->size;
  for (uint32_t pos = found_off + UFS_DIRENT_SIZE; pos < old_size;
       pos += UFS_DIRENT_SIZE) {
    struct ufs_dirent de;
    if (ufs_inode_read(dir_di, pos, &de, sizeof(de)) != 0)
      return -1;
    if (ufs_inode_write_data(dir_di, pos - UFS_DIRENT_SIZE, &de, sizeof(de)) !=
        0)
      return -1;
  }
  dir_di->size = old_size - UFS_DIRENT_SIZE;
  if (ufs_write_disk_inode(dir_vfs->ino, dir_di) != 0) {
    dir_di->size = old_size;
    return -1;
  }
  dir_vfs->size = dir_di->size;
  if (ino_out)
    *ino_out = found_ino;
  return 0;
}

/* =========================================================================
 * ufs inode 内存缓存
 *
 * 同一 inode 的所有打开文件描述 / 目录查找共享同一个 struct vfs_inode，
 * 这样在两个 fd 上分别 read/write 时不会各自持有过期的 ufs_inode 副本。
 * 缓存不额外持有引用：引用计数归零时 ufs_release 把它摘链、写回/回收。
 * ========================================================================= */
static struct vfs_inode *ufs_icache_head;

static void ufs_icache_remove(struct vfs_inode *ip) {
  struct vfs_inode **pp = &ufs_icache_head;
  while (*pp) {
    if (*pp == ip) {
      *pp = ip->cache_next;
      ip->cache_next = NULL;
      return;
    }
    pp = &(*pp)->cache_next;
  }
}

/* 取得 ino 对应的共享内存 inode（返回时持有一个引用）。 */
static struct vfs_inode *ufs_iget(struct vfs_inode *parent, uint32_t ino) {
  if (ino == 0 || ino >= sb.ninodes)
    return NULL;
  if (ino == sb.root_ino) {
    vfs_inode_ref(&root_vfs_inode);
    return &root_vfs_inode;
  }
  for (struct vfs_inode *ip = ufs_icache_head; ip; ip = ip->cache_next) {
    if (ip->ino == ino && ip->ops == &ufs_ops) {
      vfs_inode_ref(ip);
      return ip;
    }
  }
  struct ufs_inode di;
  if (ufs_read_disk_inode(ino, &di) != 0)
    return NULL;
  if (di.type != T_DIR && di.type != T_FILE)
    return NULL;
  struct vfs_inode *ip = vfs_inode_alloc();
  if (!ip)
    return NULL;
  struct ufs_inode *copy = pmm->alloc(sizeof(*copy));
  if (!copy) {
    pmm->free(ip);
    return NULL;
  }
  *copy = di;
  ip->ino = ino;
  ip->type = di.type;
  ip->size = di.size;
  ip->ops = &ufs_ops;
  ip->mount = parent ? parent->mount : &mounts[0];
  /* 注意：".." 统一从磁盘目录项解析，不依赖 parent 弱指针。 */
  ip->parent = NULL;
  ip->priv = copy;
  ip->cache_next = ufs_icache_head;
  ufs_icache_head = ip;
  return ip;
}

static struct vfs_inode *ufs_lookup(struct vfs_inode *dir, const char *name) {
  if (!dir || dir->type != T_DIR || !dir->priv || !name)
    return NULL;
  uint32_t ino = 0;
  int found = ufs_dir_find(dir->priv, name, &ino);
  if (found != 1)
    return NULL;
  return ufs_iget(dir, ino);
}

static int ufs_read(struct vfs_file *file, void *buf, size_t count) {
  if (!file || !file->inode || !file->inode->priv || (!buf && count > 0))
    return -1;
  const struct ufs_inode *di = file->inode->priv;
  if (file->offset < 0)
    return -1;
  uint32_t offset = (uint32_t)file->offset;
  if (offset >= di->size)
    return 0;
  uint32_t avail = di->size - offset;
  if (count > avail)
    count = avail;
  if (ufs_inode_read(di, offset, buf, (uint32_t)count) != 0)
    return -1;
  return (int)count;
}

static int ufs_write(struct vfs_file *file, const void *buf, size_t count) {
  if (!file || !file->inode || !file->inode->priv || (!buf && count > 0))
    return -1;
  if (file->inode->type != T_FILE || file->offset < 0)
    return -1;
  if (count > UFS_MAX_FILE_SIZE)
    return -1;
  uint32_t offset = (uint32_t)file->offset;
  if ((uint64_t)offset + count > UFS_MAX_FILE_SIZE)
    return -1;
  struct ufs_inode *di = file->inode->priv;
  if (ufs_inode_write_data(di, offset, buf, (uint32_t)count) != 0)
    return -1;
  if (ufs_write_disk_inode(file->inode->ino, di) != 0)
    return -1;
  file->inode->size = di->size;
  return (int)count;
}

static int ufs_fstat(struct vfs_inode *inode, struct ufs_stat *buf) {
  if (!inode || !buf)
    return -1;
  buf->id = inode->ino;
  buf->type = inode->type;
  buf->size = inode->size;
  return 0;
}

static int ufs_create(struct vfs_inode *dir, const char *name, int flags,
                      struct vfs_inode **out) {
  (void)flags;
  if (!dir || dir->type != T_DIR || !dir->priv || !name || !out)
    return -1;
  size_t len = strlen(name);
  if (len == 0 || len > UFS_NAME_MAX || strcmp(name, ".") == 0 ||
      strcmp(name, "..") == 0)
    return -1;

  uint32_t existing = 0;
  if (ufs_dir_find(dir->priv, name, &existing) != 0)
    return -1;

  uint32_t ino = 0;
  if (ufs_alloc_inode_ino(&ino) != 0)
    return -1;

  struct ufs_inode di;
  memset(&di, 0, sizeof(di));
  di.type = T_FILE;
  di.nlink = 1;
  di.size = 0;
  if (ufs_write_disk_inode(ino, &di) != 0) {
    (void)ufs_free_inode_ino(ino);
    return -1;
  }
  if (ufs_dir_add_entry(dir, name, ino) != 0) {
    struct ufs_inode zero;
    memset(&zero, 0, sizeof(zero));
    (void)ufs_write_disk_inode(ino, &zero);
    (void)ufs_free_inode_ino(ino);
    return -1;
  }

  struct vfs_inode *ip = ufs_iget(dir, ino);
  if (!ip) {
    (void)ufs_dir_remove_entry(dir, name, NULL);
    struct ufs_inode zero;
    memset(&zero, 0, sizeof(zero));
    (void)ufs_write_disk_inode(ino, &zero);
    (void)ufs_free_inode_ino(ino);
    return -1;
  }
  *out = ip;
  return 0;
}

/* 释放 inode 占用的直接块、一级间接块及其指向的数据块。 */
static int ufs_free_inode_data(struct ufs_inode *di) {
  if (!di)
    return -1;
  for (uint32_t i = 0; i < UFS_NDIRECT; i++) {
    if (di->addrs[i]) {
      if (ufs_free_data_block(di->addrs[i]) != 0)
        return -1;
      di->addrs[i] = 0;
    }
  }
  uint32_t ib = di->addrs[UFS_NDIRECT];
  if (ib) {
    for (uint32_t k = 0; k < UFS_ADDRS_PER_BLOCK; k++) {
      uint32_t b = 0;
      if (ufs_disk_read(ib, k * (uint32_t)sizeof(uint32_t), &b,
                        (uint32_t)sizeof(b)) != 0)
        return -1;
      if (b && ufs_free_data_block(b) != 0)
        return -1;
    }
    if (ufs_free_data_block(ib) != 0)
      return -1;
    di->addrs[UFS_NDIRECT] = 0;
  }
  di->size = 0;
  return 0;
}

/* =========================================================================
 * ufs 目录/硬链接/删除语义
 * 修改类操作成功后由 VFS API 包装层统一调用 ufs_sync() 落盘，无需自行 flush。
 * ========================================================================= */

static int ufs_mkdir(struct vfs_inode *dir, const char *name) {
  if (!dir || dir->type != T_DIR || !dir->priv || !name)
    return -1;
  // 检查 dir 是否为 ufs 目录
  if (dir->ops != &ufs_ops || dir->type != T_DIR)
    return -1;
  // 检查 name 是否合法且不存在同名项
  size_t len = strlen(name);
  if (len == 0 || len > UFS_NAME_MAX || strcmp(name, ".") == 0 ||
      strcmp(name, "..") == 0)
    return -1;
  uint32_t existing = 0;
  if (ufs_dir_find(dir->priv, name, &existing) != 0)
    return -1;
  // 分配新的 inode
  uint32_t ino = 0;
  if (ufs_alloc_inode_ino(&ino) != 0)
    return -1;
  struct ufs_inode di;
  memset(&di, 0, sizeof(di));
  di.type = T_DIR;
  di.nlink = 2; // "." 和 ".."
  di.size = 0;
  // 写入 "." 和 ".." 目录项
  struct ufs_dirent dot, dotdot;
  memset(&dot, 0, sizeof(dot));
  dot.inode = ino;
  strcpy(dot.name, ".");
  memset(&dotdot, 0, sizeof(dotdot));
  dotdot.inode = dir->ino;
  strcpy(dotdot.name, "..");
  if (ufs_inode_write_data(&di, 0, &dot, sizeof(dot)) != 0 ||
      ufs_inode_write_data(&di, sizeof(dot), &dotdot, sizeof(dotdot)) != 0) {
    goto rollback;
  }
  // 持久化新 inode
  if (ufs_write_disk_inode(ino, &di) != 0) {
    goto rollback;
  }
  // 更新父目录 nlink
  struct ufs_inode *parent_di = dir->priv;
  parent_di->nlink++;
  // 写回父目录 inode
  if (ufs_write_disk_inode(dir->ino, parent_di) != 0) {
    parent_di->nlink--;
    goto rollback;
  }
  // 添加新目录项到父目录
  if (ufs_dir_add_entry(dir, name, ino) != 0) {
    parent_di->nlink--;
    (void)ufs_write_disk_inode(dir->ino, parent_di);
    goto rollback;
  }
  return 0;

rollback:
  (void)ufs_free_inode_data(&di);
  struct ufs_inode zero;
  memset(&zero, 0, sizeof(zero));
  (void)ufs_write_disk_inode(ino, &zero);
  (void)ufs_free_inode_ino(ino);
  return -1;
}

static int ufs_link(struct vfs_inode *dir, const char *name,
                    struct vfs_inode *target) {
  if (!dir || dir->type != T_DIR || !dir->priv || !name || !target)
    return -1;
  if (dir->ops != &ufs_ops || target->ops != &ufs_ops)
    return -1;
  if (target->type != T_FILE || !target->priv)
    return -1;
  size_t len = strlen(name);
  if (len == 0 || len > UFS_NAME_MAX || strcmp(name, ".") == 0 ||
      strcmp(name, "..") == 0)
    return -1;
  uint32_t existing = 0;
  if (ufs_dir_find(dir->priv, name, &existing) != 0)
    return -1;
  struct ufs_inode *target_di = target->priv;
  if (target_di->nlink == 0xffffu)
    return -1;
  target_di->nlink++;
  if (ufs_write_disk_inode(target->ino, target_di) != 0) {
    target_di->nlink--;
    return -1;
  }
  if (ufs_dir_add_entry(dir, name, target->ino) != 0) {
    target_di->nlink--;
    (void)ufs_write_disk_inode(target->ino, target_di);
    return -1;
  }
  return 0;
}

static int ufs_unlink(struct vfs_inode *dir, const char *name) {
  if (!dir || dir->type != T_DIR || !dir->priv || !name)
    return -1;
  // 检查 dir 是否为 ufs 目录
  if (dir->ops != &ufs_ops || dir->type != T_DIR)
    return -1;
  // 查找目录项
  uint32_t ino = 0;
  if (ufs_dir_find(dir->priv, name, &ino) != 1)
    return -1;
  struct vfs_inode *target = ufs_iget(dir, ino);
  // 没有找到目标 inode
  if (!target)
    return -1;
  if (target->type == T_DIR) {
    vfs_inode_unref(target);
    return -1; // 不能删除目录
  }
  struct ufs_inode *target_di = target->priv;
  if (!target_di || target_di->nlink == 0) {
    vfs_inode_unref(target);
    return -1;
  }
  // 删除目录项
  if (ufs_dir_remove_entry(dir, name, NULL) != 0) {
    vfs_inode_unref(target);
    return -1;
  }
  // 减少 nlink 并写回磁盘 inode
  target_di->nlink--;
  if (ufs_write_disk_inode(target->ino, target_di) != 0) {
    target_di->nlink++;
    (void)ufs_dir_add_entry(dir, name, target->ino); // 回滚
    vfs_inode_unref(target);
    return -1;
  }
  vfs_inode_unref(target);
  return 0;
}

static void ufs_release(struct vfs_inode *inode) {
  if (!inode)
    return;
  ufs_icache_remove(inode);
  struct ufs_inode *di = inode->priv;
  if (di && di != &root_disk_inode) {
    /* nlink == 0 表示文件已被 unlink，且这是最后一个引用：现在才真正回收。 */
    if (inode->ino != 0 && inode->ino != sb.root_ino && di->nlink == 0) {
      if (ufs_free_inode_data(di) == 0) {
        struct ufs_inode zero;
        memset(&zero, 0, sizeof(zero));
        if (ufs_write_disk_inode(inode->ino, &zero) == 0)
          (void)ufs_free_inode_ino(inode->ino);
      }
    }
    pmm->free(di);
  }
  inode->priv = NULL;
}

/* =========================================================================
 * procfs 对象框架（步骤 5）
 *
 * 设计约定：
 *   - 每个 procfs inode 的 priv 指向 struct procfs_priv；
 *   - /proc 根：ino=1, type=PROC_ROOT，priv 使用静态 procfs_root_priv；
 *   - /proc/<tid>：type=PROC_TID_DIR，priv->tid 保存 tid；
 *   - /proc/<tid>/name：type=PROC_NAME，priv->name/name_len 保存 lookup 时
 *     复制出的线程名（此后线程退出也不再访问 task_t）；
 *   - /proc/cpuinfo、/proc/meminfo：type=PROC_CPUINFO/PROC_MEMINFO，ino 固定；
 *   - 动态 inode 统一用 procfs_new_inode() 分配，procfs_release() 释放 priv。
 * ========================================================================= */
#define PROC_INO_ROOT 1u
#define PROC_INO_CPUINFO 2u
#define PROC_INO_MEMINFO 3u
#define PROC_INO_TID_BASE 1000u
#define PROC_INO_NAME_BASE 2000u

static struct vfs_inode *procfs_lookup(struct vfs_inode *dir, const char *name);
static int procfs_read(struct vfs_file *file, void *buf, size_t count);
static int procfs_write(struct vfs_file *file, const void *buf, size_t count);
static int procfs_fstat(struct vfs_inode *inode, struct ufs_stat *buf);
static int procfs_create(struct vfs_inode *dir, const char *name, int flags,
                         struct vfs_inode **out);
static int procfs_mkdir(struct vfs_inode *dir, const char *name);
static int procfs_link(struct vfs_inode *old, const char *name,
                       struct vfs_inode *target);
static int procfs_unlink(struct vfs_inode *dir, const char *name);
static void procfs_release(struct vfs_inode *inode);

static const fs_ops_t procfs_ops = {
    .lookup = procfs_lookup,
    .read = procfs_read,
    .write = procfs_write,
    .fstat = procfs_fstat,
    .create = procfs_create,
    .mkdir = procfs_mkdir,
    .link = procfs_link,
    .unlink = procfs_unlink,
    .release = procfs_release,
};

/* /proc 根的静态私有数据；vfs_init() 中把 proc_root_inode.priv 指向它。 */
static struct procfs_priv procfs_root_priv = {
    .type = PROC_ROOT,
};

static inline bool procfs_priv_is_dir(enum procfs_type type) {
  return type == PROC_ROOT || type == PROC_TID_DIR;
}

static inline uint32_t procfs_tid_dir_ino(uint32_t tid) {
  return PROC_INO_TID_BASE + tid;
}

static inline uint32_t procfs_name_ino(uint32_t tid) {
  return PROC_INO_NAME_BASE + tid;
}

static inline uint32_t procfs_dir_size(size_t n_entries) {
  return (uint32_t)(n_entries * UFS_DIRENT_SIZE);
}

/* 生成 cpuinfo/meminfo 文本，返回实际写入长度（不超过 cap-1）。 */
static inline int procfs_cpuinfo_text(char *buf, size_t cap) {
  if (!buf || cap == 0)
    return 0;
  int n = snprintf(buf, cap, "processor count: %d\n", cpu_count());
  if (n < 0) {
    buf[0] = '\0';
    return 0;
  }
  if ((size_t)n >= cap)
    n = (int)cap - 1;
  return n;
}

static inline int procfs_meminfo_text(char *buf, size_t cap) {
  if (!buf || cap == 0)
    return 0;
  int n = snprintf(buf, cap, "MemTotal: unavailable\n");
  if (n < 0) {
    buf[0] = '\0';
    return 0;
  }
  if ((size_t)n >= cap)
    n = (int)cap - 1;
  return n;
}

/* 从 data[offset..len) 复制到 buf；不修改 file->offset（由 VFS 核心推进）。 */
static inline int procfs_read_buf(const char *data, uint32_t len,
                                  int32_t offset, void *buf, size_t count) {
  if (!data || (!buf && count > 0) || offset < 0)
    return -1;
  uint32_t off = (uint32_t)offset;
  if (off >= len)
    return 0;
  uint32_t avail = len - off;
  if (count > avail)
    count = avail;
  if (count > 0)
    memcpy(buf, data + off, count);
  return (int)count;
}

/* 从目录项数组按字节流读取，自动处理 file->offset 与跨目录项的部分读取。 */
static inline int procfs_read_dirents(const struct ufs_dirent *ents,
                                      size_t n_entries, struct vfs_file *file,
                                      void *buf, size_t count) {
  if (!file || (!buf && count > 0) || (!ents && n_entries > 0) ||
      file->offset < 0)
    return -1;
  if (count == 0)
    return 0;
  uint64_t total = (uint64_t)n_entries * UFS_DIRENT_SIZE;
  uint64_t off = (uint64_t)file->offset;
  if (off >= total)
    return 0;
  uint64_t avail = total - off;
  if (count > avail)
    count = (size_t)avail;
  memcpy(buf, (const uint8_t *)ents + off, count);
  return (int)count;
}

/* 清零并填充一个目录项；名字超长时截断到 UFS_NAME_MAX（27 字符）。 */
static inline void procfs_dirent_init(struct ufs_dirent *de, uint32_t ino,
                                      const char *name) {
  if (!de)
    return;
  memset(de, 0, sizeof(*de));
  de->inode = ino;
  if (name) {
    size_t n = strlen(name);
    if (n > UFS_NAME_MAX)
      n = UFS_NAME_MAX;
    memcpy(de->name, name, n);
  }
}

/* 严格解析十进制 tid（只接受正整数，拒绝前导 0 与溢出）；成功返回 0。 */
static inline int procfs_parse_tid(const char *name, uint32_t *tid_out) {
  if (!name || !tid_out || name[0] == '\0' || name[0] == '0')
    return -1;
  uint64_t v = 0;
  for (const char *p = name; *p; p++) {
    if (*p < '0' || *p > '9')
      return -1;
    v = v * 10u + (uint64_t)(*p - '0');
    if (v > 0xffffffffu)
      return -1;
  }
  *tid_out = (uint32_t)v;
  return 0;
}

/* 把 tid 格式化为十进制字符串，返回长度（用于 /proc 目录项名字）。 */
static inline int procfs_format_tid(char *buf, size_t cap, uint32_t tid) {
  if (!buf || cap == 0)
    return 0;
  int n = snprintf(buf, cap, "%u", (unsigned)tid);
  if (n < 0) {
    buf[0] = '\0';
    return 0;
  }
  if ((size_t)n >= cap)
    n = (int)cap - 1;
  return n;
}

/* 分配一个 procfs inode（返回时持有一个引用）；name 用于 PROC_NAME 文件。 */
static inline struct vfs_inode *procfs_new_inode(struct vfs_inode *parent,
                                                 enum procfs_type type,
                                                 uint32_t ino, uint32_t tid,
                                                 const char *name) {
  struct vfs_inode *ip = vfs_inode_alloc();
  if (!ip)
    return NULL;
  struct procfs_priv *pi = pmm->alloc(sizeof(*pi));
  if (!pi) {
    pmm->free(ip);
    return NULL;
  }
  memset(pi, 0, sizeof(*pi));
  pi->type = type;
  pi->tid = tid;
  if (name) {
    size_t n = strlen(name);
    if (n >= MAX_NAME_LEN)
      n = MAX_NAME_LEN - 1;
    memcpy(pi->name, name, n);
    pi->name[n] = '\0';
    pi->name_len = (uint32_t)n;
  }
  ip->ino = ino;
  ip->type = procfs_priv_is_dir(type) ? T_DIR : T_FILE;
  ip->size = 0;
  if (type == PROC_NAME) {
    ip->size = pi->name_len;
  } else if (type == PROC_TID_DIR) {
    ip->size = procfs_dir_size(3); // . / .. / name
  } else if (type == PROC_CPUINFO || type == PROC_MEMINFO) {
    char tmp[128];
    ip->size = (uint32_t)(type == PROC_CPUINFO
                              ? procfs_cpuinfo_text(tmp, sizeof(tmp))
                              : procfs_meminfo_text(tmp, sizeof(tmp)));
  }
  ip->ops = &procfs_ops;
  ip->mount = (parent && parent->mount) ? parent->mount : &mounts[1];
  ip->parent = parent;
  ip->priv = pi;
  return ip;
}

/* 若 inode 是 procfs 动态对象则释放其 priv；静态根 inode 的 priv 不释放。 */
static void procfs_release(struct vfs_inode *inode) {
  if (!inode || inode == &proc_root_inode)
    return;
  if (inode->priv) {
    pmm->free(inode->priv);
    inode->priv = NULL;
  }
}

static struct vfs_inode *procfs_lookup(struct vfs_inode *dir,
                                       const char *name) {
  if (!dir || dir->type != T_DIR || dir->ops != &procfs_ops || !dir->priv ||
      !name)
    return NULL;
  const struct procfs_priv *di = dir->priv;
  switch (di->type) {
  case PROC_ROOT: {
    if (strcmp(name, ".") == 0) {
      vfs_inode_ref(dir);
      return dir;
    } else if (strcmp(name, "..") == 0) {
      vfs_inode_ref(&root_vfs_inode);
      return &root_vfs_inode;
    } else if (strcmp(name, "cpuinfo") == 0) {
      return procfs_new_inode(dir, PROC_CPUINFO, PROC_INO_CPUINFO, 0, NULL);
    } else if (strcmp(name, "meminfo") == 0) {
      return procfs_new_inode(dir, PROC_MEMINFO, PROC_INO_MEMINFO, 0, NULL);
    } else {
      // 不属于上述情况，尝试解析为 tid 目录
      uint32_t tid = 0;
      if (procfs_parse_tid(name, &tid) == 0) {
        struct kmt_stack_info ti;
        // 从内核线程表查找 tid，若存在则创建对应的 procfs 目录 inode
        if (kmt_task_lookup(tid, &ti)) {
          return procfs_new_inode(dir, PROC_TID_DIR, procfs_tid_dir_ino(tid),
                                  tid, NULL);
        }
      }
    }
    break;
  }
  case PROC_TID_DIR: {
    if (strcmp(name, ".") == 0) {
      vfs_inode_ref(dir);
      return dir;
    } else if (strcmp(name, "..") == 0) {
      vfs_inode_ref(&proc_root_inode);
      return &proc_root_inode;
    } else if (strcmp(name, "name") == 0) {
      // 若 name 文件存在，则创建对应的 procfs 文件 inode
      struct kmt_stack_info ti;
      if (kmt_task_lookup(di->tid, &ti)) {
        return procfs_new_inode(dir, PROC_NAME, procfs_name_ino(di->tid),
                                di->tid, ti.name);
      }
    }
    break;
  }
  default:
    break;
  }
  return NULL;
}

// 在读取 procfs 文件时，根据 file 类型动态生成内容并返回给用户。
// 对于目录，返回目录项列表。
static int procfs_read(struct vfs_file *file, void *buf, size_t count) {
  if (!file || !file->inode || !file->inode->priv || (!buf && count > 0))
    return -1;
  const struct procfs_priv *pi = file->inode->priv;
  switch (pi->type) {
  case PROC_NAME:
    return procfs_read_buf(pi->name, pi->name_len, file->offset, buf, count);
  case PROC_CPUINFO:
  case PROC_MEMINFO: {
    char tmp[256];
    int len = (pi->type == PROC_CPUINFO)
                  ? procfs_cpuinfo_text(tmp, sizeof(tmp))
                  : procfs_meminfo_text(tmp, sizeof(tmp));
    return procfs_read_buf(tmp, (uint32_t)len, file->offset, buf, count);
  }
  case PROC_ROOT: {
    // 先查询总数再分配快照，避免任务增减时越界访问或留下未初始化目录项
    size_t n_threads = kmt_task_snapshot(NULL, 0);
    struct kmt_stack_info *snapshots = NULL;
    if (n_threads > 0) {
      snapshots = pmm->alloc(n_threads * sizeof(*snapshots));
      if (!snapshots)
        return -1;
      size_t actual_threads = kmt_task_snapshot(snapshots, n_threads);
      // 期间若有线程退出，快照只填了 actual_threads 项；若新建线程导致总数
      // 增大，则当前缓冲区只有 n_threads 项，按容量截断。
      if (actual_threads < n_threads)
        n_threads = actual_threads;
    }
    size_t n_entries = 4 + n_threads; // . / .. / cpuinfo / meminfo + tid dirs
    struct ufs_dirent *ents = pmm->alloc(n_entries * sizeof(*ents));
    if (!ents) {
      if (snapshots)
        pmm->free(snapshots);
      return -1;
    }
    // 填充目录项
    procfs_dirent_init(&ents[0], file->inode->ino, ".");
    procfs_dirent_init(&ents[1], root_vfs_inode.ino, "..");
    procfs_dirent_init(&ents[2], PROC_INO_CPUINFO, "cpuinfo");
    procfs_dirent_init(&ents[3], PROC_INO_MEMINFO, "meminfo");
    // 填充每个 tid 目录项
    for (size_t i = 0; i < n_threads; i++) {
      char tid_name[16];
      (void)procfs_format_tid(tid_name, sizeof(tid_name), snapshots[i].tid);
      procfs_dirent_init(&ents[4 + i], procfs_tid_dir_ino(snapshots[i].tid),
                         tid_name);
    }
    if (snapshots)
      pmm->free(snapshots);
    file->inode->size = procfs_dir_size(n_entries);
    int ret = procfs_read_dirents(ents, n_entries, file, buf, count);
    pmm->free(ents);

    return ret;
  }
  case PROC_TID_DIR: {
    struct ufs_dirent ents[3];
    procfs_dirent_init(&ents[0], file->inode->ino, ".");
    procfs_dirent_init(&ents[1], proc_root_inode.ino, "..");
    procfs_dirent_init(&ents[2], procfs_name_ino(pi->tid), "name");
    return procfs_read_dirents(ents, 3, file, buf, count);
  }
  }
  return -1;
}

static int procfs_write(struct vfs_file *file, const void *buf, size_t count) {
  (void)file;
  (void)buf;
  (void)count;
  return -1; // procfs 只读
}

static int procfs_fstat(struct vfs_inode *inode, struct ufs_stat *buf) {
  if (!inode || !buf || !inode->priv)
    return -1;
  const struct procfs_priv *pi = inode->priv;
  switch (pi->type) {
  case PROC_ROOT: {
    buf->id = inode->ino;
    buf->type = T_DIR;
    int n_threads = kmt_active_count();
    buf->size = procfs_dir_size(4 + (size_t)n_threads);
    inode->size = buf->size;
    return 0;
  }
  case PROC_TID_DIR: {
    buf->id = inode->ino;
    buf->type = T_DIR;
    buf->size = procfs_dir_size(3); // . / .. / name
    inode->size = buf->size;
    return 0;
  }
  case PROC_NAME: {
    buf->id = inode->ino;
    buf->type = T_FILE;
    buf->size = pi->name_len;
    inode->size = buf->size;
    return 0;
  }
  case PROC_CPUINFO:
  case PROC_MEMINFO: {
    char tmp[256];
    buf->id = inode->ino;
    buf->type = T_FILE;
    buf->size = (uint32_t)((pi->type == PROC_CPUINFO)
                               ? procfs_cpuinfo_text(tmp, sizeof(tmp))
                               : procfs_meminfo_text(tmp, sizeof(tmp)));
    inode->size = buf->size;
    return 0;
  }
  }
  return -1;
}

static int procfs_create(struct vfs_inode *dir, const char *name, int flags,
                         struct vfs_inode **out) {
  (void)dir;
  (void)name;
  (void)flags;
  (void)out;
  return -1; // procfs 不支持创建
}

static int procfs_mkdir(struct vfs_inode *dir, const char *name) {
  (void)dir;
  (void)name;
  return -1; // procfs 不支持 mkdir
}

static int procfs_link(struct vfs_inode *old, const char *name,
                       struct vfs_inode *target) {
  (void)old;
  (void)name;
  (void)target;
  return -1; // procfs 不支持链接
}

static int procfs_unlink(struct vfs_inode *dir, const char *name) {
  (void)dir;
  (void)name;
  return -1; // procfs 不支持 unlink
}

/* =========================================================================
 * devfs 对象框架（步骤 6）
 *
 * 设计约定：
 *   - /dev 根 inode（dev_root_inode）：ino=DEV_INO_ROOT，priv 使用静态
 *     devfs_root_priv（type=DEV_ROOT）；
 *   - /dev/{zero,null,random,sda}：按 devfs_entries[] 映射类型和 inode 号，
 *     lookup 时由 devfs_new_inode() 分配 T_FILE inode 与 devfs_priv；
 *   - devfs_priv.type 决定读写语义；DEV_SDA 的 dev 指向 dev_sda 真实设备；
 *   - devfs 不支持创建/删除/链接；目录项大小仍为 UFS_DIRENT_SIZE(32)。
 * ========================================================================= */
static struct vfs_inode *devfs_lookup(struct vfs_inode *dir, const char *name);
static int devfs_read(struct vfs_file *file, void *buf, size_t count);
static int devfs_write(struct vfs_file *file, const void *buf, size_t count);
static int devfs_fstat(struct vfs_inode *inode, struct ufs_stat *buf);
static int devfs_create(struct vfs_inode *dir, const char *name, int flags,
                        struct vfs_inode **out);
static int devfs_mkdir(struct vfs_inode *dir, const char *name);
static int devfs_link(struct vfs_inode *old, const char *name,
                      struct vfs_inode *target);
static int devfs_unlink(struct vfs_inode *dir, const char *name);
static void devfs_release(struct vfs_inode *inode);

static const fs_ops_t devfs_ops = {
    .lookup = devfs_lookup,
    .read = devfs_read,
    .write = devfs_write,
    .fstat = devfs_fstat,
    .create = devfs_create,
    .mkdir = devfs_mkdir,
    .link = devfs_link,
    .unlink = devfs_unlink,
    .release = devfs_release,
};

#define DEV_INO_ROOT 1u
#define DEV_INO_ZERO 2u
#define DEV_INO_NULL 3u
#define DEV_INO_RANDOM 4u
#define DEV_INO_SDA 5u

struct devfs_entry {
  const char *name;
  enum devfs_type type;
  uint32_t ino;
};

static const struct devfs_entry devfs_entries[] = {
    {"zero", DEV_ZERO, DEV_INO_ZERO},
    {"null", DEV_NULL, DEV_INO_NULL},
    {"random", DEV_RANDOM, DEV_INO_RANDOM},
    {"sda", DEV_SDA, DEV_INO_SDA},
};
#define DEVFS_DEVICE_COUNT (sizeof(devfs_entries) / sizeof(devfs_entries[0]))
#define DEVFS_DIR_ENTRIES (2u + DEVFS_DEVICE_COUNT) // "." + ".." + 设备

static struct devfs_priv devfs_root_priv = {
    .type = DEV_ROOT,
    .dev = NULL,
};

static inline uint32_t devfs_dir_size(void) {
  return (uint32_t)(DEVFS_DIR_ENTRIES * UFS_DIRENT_SIZE);
}

static inline uint32_t devfs_sda_disk_size(void) {
  if (!dev_sda || !dev_sda->ptr)
    return 0;
  sd_t *sd = dev_sda->ptr;
  return (uint32_t)((uint64_t)sd->blkcnt * (uint64_t)sd->blksz);
}

/* 把设备名映射为 devfs_type 与 inode 号；未知名字返回 false。 */
static inline bool devfs_device_by_name(const char *name, enum devfs_type *type,
                                        uint32_t *ino) {
  if (!name || !type || !ino)
    return false;
  for (size_t i = 0; i < DEVFS_DEVICE_COUNT; i++) {
    if (strcmp(name, devfs_entries[i].name) == 0) {
      *type = devfs_entries[i].type;
      *ino = devfs_entries[i].ino;
      return true;
    }
  }
  return false;
}

/* 复用 procfs 的通用目录项辅助（32 字节 ufs_dirent）。 */
static inline void devfs_dirent_init(struct ufs_dirent *de, uint32_t ino,
                                     const char *name) {
  procfs_dirent_init(de, ino, name);
}

static inline int devfs_read_dirents(const struct ufs_dirent *ents,
                                     size_t n_entries, struct vfs_file *file,
                                     void *buf, size_t count) {
  return procfs_read_dirents(ents, n_entries, file, buf, count);
}

/* 分配一个 devfs 设备文件 inode（返回时持有一个引用）。 */
static inline struct vfs_inode *
devfs_new_inode(struct vfs_inode *parent, enum devfs_type type, uint32_t ino) {
  struct vfs_inode *ip = vfs_inode_alloc();
  if (!ip)
    return NULL;
  struct devfs_priv *di = pmm->alloc(sizeof(*di));
  if (!di) {
    pmm->free(ip);
    return NULL;
  }
  memset(di, 0, sizeof(*di));
  di->type = type;
  di->dev = (type == DEV_SDA) ? dev_sda : NULL;
  ip->ino = ino;
  ip->type = T_FILE;
  ip->size = (type == DEV_SDA) ? devfs_sda_disk_size() : 0;
  ip->ops = &devfs_ops;
  ip->mount = (parent && parent->mount) ? parent->mount : &mounts[2];
  ip->parent = parent;
  ip->priv = di;
  return ip;
}

static void devfs_release(struct vfs_inode *inode) {
  if (!inode || inode == &dev_root_inode)
    return;
  if (inode->priv) {
    pmm->free(inode->priv);
    inode->priv = NULL;
  }
}

static struct vfs_inode *devfs_lookup(struct vfs_inode *dir, const char *name) {
  if (!dir || dir->type != T_DIR || dir->ops != &devfs_ops || !name)
    return NULL;
  if (dir != &dev_root_inode)
    return NULL;
  if (strcmp(name, ".") == 0) {
    vfs_inode_ref(dir);
    return dir;
  } else if (strcmp(name, "..") == 0) {
    vfs_inode_ref(&root_vfs_inode);
    return &root_vfs_inode;
  } else {
    enum devfs_type type;
    uint32_t ino;
    if (devfs_device_by_name(name, &type, &ino)) {
      return devfs_new_inode(dir, type, ino);
    }
  }
  return NULL;
}

static int devfs_read(struct vfs_file *file, void *buf, size_t count) {
  if (!file || !file->inode || !file->inode->priv || (!buf && count > 0))
    return -1;
  const struct devfs_priv *di = file->inode->priv;
  switch (di->type) {
  case DEV_ROOT: {
    struct ufs_dirent *ents = pmm->alloc(DEVFS_DIR_ENTRIES * sizeof(*ents));
    if (!ents)
      return -1;
    devfs_dirent_init(&ents[0], file->inode->ino, ".");
    devfs_dirent_init(&ents[1], root_vfs_inode.ino, "..");
    for (size_t i = 0; i < DEVFS_DEVICE_COUNT; i++) {
      devfs_dirent_init(&ents[2 + i], devfs_entries[i].ino,
                        devfs_entries[i].name);
    }
    int ret = devfs_read_dirents(ents, DEVFS_DIR_ENTRIES, file, buf, count);
    pmm->free(ents);
    return ret;
  }
  case DEV_ZERO:
    memset(buf, 0, count);
    return (int)count;
  case DEV_NULL:
    return 0; // EOF
  case DEV_RANDOM: {
    // 使用 timer 和 CPU id 作为种子生成随机字节
    uint64_t seed =
        (uint64_t)io_read(AM_TIMER_UPTIME).us ^ (uint64_t)cpu_current();
    uint8_t *p = (uint8_t *)buf;
    for (size_t i = 0; i < count; i++) {
      seed = seed * 1103515245 + 12345;
      p[i] = (uint8_t)(seed >> 16) & 0xff;
    }
    return (int)count;
  }
  case DEV_SDA: {
    if (!di->dev || !di->dev->ptr)
      return -1;
    sd_t *sd = di->dev->ptr;
    uint64_t offset = (uint64_t)file->offset;
    uint64_t disk_size = (uint64_t)sd->blkcnt * (uint64_t)sd->blksz;
    if (offset >= disk_size)
      return 0; // EOF
    if (offset + count > disk_size)
      count = (size_t)(disk_size - offset);
    int nread = di->dev->ops->read(di->dev, (int)offset, buf, (int)count);
    return nread;
  }
  default:
    break;
  }
  return -1;
}

static int devfs_write(struct vfs_file *file, const void *buf, size_t count) {
  if (!file || !file->inode || !file->inode->priv || (!buf && count > 0))
    return -1;
  const struct devfs_priv *di = file->inode->priv;
  switch (di->type) {
  case DEV_NULL:
    return (int)count;
  case DEV_SDA: {
    if (!di->dev || !di->dev->ptr)
      return -1;
    // 边界检查
    sd_t *sd = di->dev->ptr;
    uint64_t offset = (uint64_t)file->offset;
    uint64_t disk_size = (uint64_t)sd->blkcnt * (uint64_t)sd->blksz;
    if (offset >= disk_size)
      return -1; // 超出范围
    if (offset + count > disk_size)
      count = (size_t)(disk_size - offset);
    return di->dev->ops->write(di->dev, (int)file->offset, buf, (int)count);
  }
  case DEV_ZERO:
  case DEV_RANDOM:
  case DEV_ROOT:
    return -1; // 只读设备或目录不可写
  default:
    break;
  }
  return -1;
}

static int devfs_fstat(struct vfs_inode *inode, struct ufs_stat *buf) {
  if (!inode || !buf || !inode->priv)
    return -1;
  const struct devfs_priv *di = inode->priv;
  switch (di->type) {
  case DEV_ROOT:
    buf->id = inode->ino;
    buf->type = T_DIR;
    buf->size = devfs_dir_size();
    inode->size = buf->size;
    return 0;
  case DEV_ZERO:
  case DEV_NULL:
  case DEV_RANDOM:
    buf->id = inode->ino;
    buf->type = T_FILE;
    buf->size = 0;
    inode->size = buf->size;
    return 0;
  case DEV_SDA:
    buf->id = inode->ino;
    buf->type = T_FILE;
    buf->size = devfs_sda_disk_size();
    inode->size = buf->size;
    return 0;
  default:
    break;
  }
  return -1;
}

static int devfs_create(struct vfs_inode *dir, const char *name, int flags,
                        struct vfs_inode **out) {
  (void)dir;
  (void)name;
  (void)flags;
  (void)out;
  return -1; // devfs 不支持创建
}

static int devfs_mkdir(struct vfs_inode *dir, const char *name) {
  (void)dir;
  (void)name;
  return -1; // devfs 不支持 mkdir
}

static int devfs_link(struct vfs_inode *old, const char *name,
                      struct vfs_inode *target) {
  (void)old;
  (void)name;
  (void)target;
  return -1; // devfs 不支持链接
}

static int devfs_unlink(struct vfs_inode *dir, const char *name) {
  (void)dir;
  (void)name;
  return -1; // devfs 不支持 unlink
}

static void vfs_init() {
  kmt->sem_init(&vfs_lock, "vfs_lock", 1);
  memset(ufs_bcache, 0, sizeof(ufs_bcache));
  ufs_bcache_stamp = 0;
  ufs_icache_head = NULL;

  dev_sda = dev->lookup("sda");
  panic_on(!dev_sda || !dev_sda->ptr, "sda device not ready");
  sd_t *sd = dev_sda->ptr;
  panic_on(sd->blkcnt == 0 || sd->blksz == 0, "sda geometry invalid");
  klog("vfs: sda ready (%u sectors x %u bytes)", (unsigned)sd->blkcnt,
       (unsigned)sd->blksz);

  int nread = dev_sda->ops->read(dev_sda, UFS_BASE, &sb, sizeof(sb));
  panic_on(nread != (int)sizeof(sb), "vfs: failed to read ufs superblock");
  panic_on(sb.magic != UFS_MAGIC, "vfs: invalid ufs magic");
  panic_on(sb.version != UFS_VERSION, "vfs: unsupported ufs version");
  panic_on(sb.block_size != UFS_BLOCK_SIZE, "vfs: unsupported ufs block size");
  panic_on(sb.fs_base != UFS_BASE, "vfs: unsupported ufs base");
  panic_on(sb.nblocks == 0, "vfs: invalid ufs nblocks");
  uint64_t disk_bytes = (uint64_t)sd->blkcnt * sd->blksz;
  uint64_t fs_bytes = (uint64_t)sb.nblocks * UFS_BLOCK_SIZE;
  panic_on(UFS_BASE > disk_bytes || fs_bytes > disk_bytes - UFS_BASE,
           "vfs: ufs exceeds sda capacity");
  panic_on(sb.ninodes == 0, "invalid ninodes");
  panic_on(sb.root_ino == 0 || sb.root_ino >= sb.ninodes, "invalid root_ino");
  panic_on(sb.imap_start == 0 || sb.dmap_start <= sb.imap_start ||
               sb.inode_start <= sb.dmap_start ||
               sb.data_start <= sb.inode_start || sb.data_start >= sb.nblocks,
           "invalid ufs block layout");

  // 读取磁盘上的根目录 inode
  uint32_t blk = sb.inode_start + sb.root_ino / UFS_INODES_PER_BLOCK;
  uint32_t off = (sb.root_ino % UFS_INODES_PER_BLOCK) * UFS_INODE_SIZE;
  nread =
      dev_sda->ops->read(dev_sda, (int)(UFS_BASE + blk * UFS_BLOCK_SIZE + off),
                         &root_disk_inode, sizeof(root_disk_inode));
  panic_on(nread != (int)sizeof(root_disk_inode),
           "vfs: failed to read root inode");
  panic_on(root_disk_inode.type != T_DIR ||
               root_disk_inode.size % UFS_DIRENT_SIZE != 0,
           "vfs: invalid root inode");

  klog("vfs: ufs mounted on /, root inode %u, size %u bytes", sb.root_ino,
       root_disk_inode.size);

  mounts[0] = (struct vfs_mount){
      .path = "/",
      .root = &root_vfs_inode,
      .ops = &ufs_ops,
  };
  mounts[1] = (struct vfs_mount){
      .path = "/proc",
      .root = &proc_root_inode,
      .ops = &procfs_ops,
  };
  mounts[2] = (struct vfs_mount){
      .path = "/dev",
      .root = &dev_root_inode,
      .ops = &devfs_ops, // devfs 操作函数指针表，后续实验
  };

  root_vfs_inode = (struct vfs_inode){
      .ino = sb.root_ino,
      .type = root_disk_inode.type,
      .size = root_disk_inode.size,
      .refcnt = 1,
      .parent = &root_vfs_inode,
      .mount = &mounts[0],
      .ops = &ufs_ops,
      .priv = &root_disk_inode, // 保存磁盘 inode 副本指针
  };
  proc_root_inode = (struct vfs_inode){
      .ino = PROC_INO_ROOT,
      .type = T_DIR,
      .size = procfs_dir_size(4 + kmt_active_count()),
      .refcnt = 1,
      .ops = &procfs_ops,
      .mount = &mounts[1],
      .parent = &root_vfs_inode,
      .priv = &procfs_root_priv,
  };

  dev_root_inode = (struct vfs_inode){
      .ino = DEV_INO_ROOT,
      .type = T_DIR,
      .size = devfs_dir_size(),
      .refcnt = 1,
      .ops = &devfs_ops,
      .mount = &mounts[2],
      .parent = &root_vfs_inode,
      .priv = &devfs_root_priv,
  };
  vfs_inited = true;
}

/* =========================================================================
 * 路径解析
 *
 * 约定：
 *   - 成功时返回 0；失败返回负数。
 *   - vfs_path_lookup() 返回目标 inode，且已持有 1 个引用（调用者负责
 *     vfs_inode_unref）；绝对路径从 &root_vfs_inode 开始，相对路径从
 *     ctx->cwd 开始。
 *   - vfs_path_parent() 返回最后一段的父目录 inode（同样已持有 1 个引用），
 *     last_name 指向最后一段名字，供 mkdir/link/unlink/open(O_CREAT) 使用。
 *   - 处理重复 '/'、尾随 '/' 以及 /proc、/dev 挂载点切换；
 *     '.' 与 '..' 也交给各文件系统的 lookup 自行解析（ufs 从目录项读取），
 *     避免依赖可能悬空的 inode->parent 弱指针。
 * ========================================================================= */
static struct vfs_inode *vfs_lookup_child(struct vfs_inode *dir,
                                          const char *name) {
  if (!dir || !name)
    return NULL;
  /* 固定挂载点：/proc -> procfs，/dev -> devfs */
  if (dir == &root_vfs_inode) {
    if (strcmp(name, "proc") == 0) {
      vfs_inode_ref(&proc_root_inode);
      return &proc_root_inode;
    }
    if (strcmp(name, "dev") == 0) {
      vfs_inode_ref(&dev_root_inode);
      return &dev_root_inode;
    }
  }
  if (!dir->ops || !dir->ops->lookup)
    return NULL;
  return dir->ops->lookup(dir, name);
}

/* 注意：以下路径函数是内部函数，调用者已持有 vfs_lock，内部不能再加锁。 */
static int vfs_walk_range(struct vfs_ctx *ctx, const char *path, size_t end,
                          struct vfs_inode **out) {
  if (!ctx || !path || !out)
    return -1;

  struct vfs_inode *current =
      (end > 0 && path[0] == '/') ? &root_vfs_inode : ctx->cwd;
  if (!current)
    return -1;
  vfs_inode_ref(current);

  size_t i = 0;
  while (i < end) {
    while (i < end && path[i] == '/')
      i++;
    if (i >= end)
      break;

    size_t start = i;
    while (i < end && path[i] != '/')
      i++;
    size_t len = i - start;
    if (len == 0 || len > UFS_NAME_MAX) {
      vfs_inode_unref(current);
      return -1;
    }

    char name[UFS_NAME_MAX + 1];
    memcpy(name, path + start, len);
    name[len] = '\0';

    struct vfs_inode *next = vfs_lookup_child(current, name);
    vfs_inode_unref(current);
    if (!next)
      return -1;
    current = next;
  }

  *out = current;
  return 0;
}

static int vfs_path_lookup(struct vfs_ctx *ctx, const char *path,
                           struct vfs_inode **out) {
  if (!ctx || !path || !out || path[0] == '\0')
    return -1;
  return vfs_walk_range(ctx, path, strlen(path), out);
}

// path 是一个完整路径，返回最后一段的父目录 inode 和最后一段名字
static int vfs_path_parent(struct vfs_ctx *ctx, const char *path,
                           struct vfs_inode **parent, char *last_name,
                           size_t last_name_size) {
  if (!ctx || !path || !parent || !last_name || last_name_size == 0)
    return -1;

  size_t len = strlen(path);
  while (len > 0 && path[len - 1] == '/')
    len--;
  if (len == 0)
    return -1;

  size_t name_start = len;
  while (name_start > 0 && path[name_start - 1] != '/')
    name_start--;
  size_t name_len = len - name_start;

  if (name_len == 0 || name_len > UFS_NAME_MAX || name_len + 1 > last_name_size)
    return -1;
  if ((name_len == 1 && path[name_start] == '.') ||
      (name_len == 2 && path[name_start] == '.' && path[name_start + 1] == '.'))
    return -1;

  memcpy(last_name, path + name_start, name_len);
  last_name[name_len] = '\0';

  struct vfs_inode *parent_inode = NULL;
  int ret;
  if (name_start == 0) {
    /* 相对路径的最后一段，父目录就是当前 cwd */
    parent_inode = ctx->cwd;
    if (!parent_inode)
      return -1;
    vfs_inode_ref(parent_inode);
    ret = 0;
  } else {
    /* 解析前缀 [0, name_start)，绝对路径以 '/' 开头，相对路径从 cwd 开始 */
    ret = vfs_walk_range(ctx, path, name_start, &parent_inode);
  }
  if (ret != 0 || !parent_inode)
    return -1;
  if (parent_inode->type != T_DIR) {
    vfs_inode_unref(parent_inode);
    return -1;
  }
  *parent = parent_inode;
  return 0;
}

static int vfs_write(int fd, void *buf, int count) {
  int ret = -1;
  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  struct vfs_file *f = vfs_fd_get(ctx, fd);
  if (!ctx || !f || !f->inode || count < 0 || (count > 0 && !buf))
    goto out;
  if ((f->flags & (O_WRONLY | O_RDWR)) == O_RDONLY)
    goto out;
  if (count == 0) {
    ret = 0;
    goto out;
  }
  if (!f->inode->ops || !f->inode->ops->write)
    goto out;
  int n = f->inode->ops->write(f, buf, (size_t)count);
  if (n < 0 || f->offset > INT32_MAX - n)
    goto out;
  f->offset += n;
  ret = n;
  ufs_sync();
out:
  kmt->sem_signal(&vfs_lock);
  return ret;
}

static int vfs_read(int fd, void *buf, int count) {
  int ret = -1;
  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  struct vfs_file *f = vfs_fd_get(ctx, fd);
  if (!ctx || !f || !f->inode || count < 0 || (count > 0 && !buf))
    goto out;
  if ((f->flags & (O_WRONLY | O_RDWR)) == O_WRONLY)
    goto out;
  if (count == 0) {
    ret = 0;
    goto out;
  }
  if (!f->inode->ops || !f->inode->ops->read)
    goto out;
  int n = f->inode->ops->read(f, buf, (size_t)count);
  if (n < 0 || f->offset > INT32_MAX - n)
    goto out;
  f->offset += n;
  ret = n;
out:
  kmt->sem_signal(&vfs_lock);
  return ret;
}

static int vfs_close(int fd) {
  int ret = -1;
  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  struct vfs_file *f = vfs_fd_get(ctx, fd);
  if (ctx && f) {
    ctx->fs_table[fd] = NULL;
    vfs_file_unref(f);
    ret = 0;
    ufs_sync();
  }
  kmt->sem_signal(&vfs_lock);
  return ret;
}

static int vfs_open(const char *pathname, int flags) {
  int ret = -1;
  struct vfs_inode *inode = NULL;
  struct vfs_inode *parent = NULL;
  struct vfs_file *file = NULL;
  char name[UFS_NAME_MAX + 1];

  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  if (!ctx || !pathname || !vfs_valid_open_flags(flags))
    goto out;

  if (vfs_path_lookup(ctx, pathname, &inode) != 0) {
    if (!(flags & O_CREAT))
      goto out;
    if (vfs_path_parent(ctx, pathname, &parent, name, sizeof(name)) != 0)
      goto out;
    if (!parent || parent->type != T_DIR || !parent->ops ||
        !parent->ops->create)
      goto out;
    struct vfs_inode *created = NULL;
    if (parent->ops->create(parent, name, flags, &created) != 0 || !created)
      goto out;
    inode = created; // create 成功时返回持有一个引用的新 inode
  }
  if (!inode)
    goto out;
  if (inode->type == T_DIR && (flags & (O_WRONLY | O_RDWR)) != 0)
    goto out;

  file = vfs_file_alloc(inode, flags);
  if (!file)
    goto out;
  int fd = vfs_fd_alloc(ctx, file);
  if (fd < 0) {
    vfs_file_unref(file);
    file = NULL;
    goto out;
  }
  file = NULL; // 由 fd 表持有
  ret = fd;
  ufs_sync();
out:
  if (file)
    vfs_file_unref(file);
  if (inode)
    vfs_inode_unref(inode);
  if (parent)
    vfs_inode_unref(parent);
  kmt->sem_signal(&vfs_lock);
  return ret;
}

static int vfs_lseek(int fd, int offset, int whence) {
  int ret = -1;
  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  struct vfs_file *f = vfs_fd_get(ctx, fd);
  if (!ctx || !f || !f->inode)
    goto out;

  int64_t base;
  switch (whence) {
  case SEEK_SET:
    base = 0;
    break;
  case SEEK_CUR:
    base = f->offset;
    break;
  case SEEK_END:
    base = (int64_t)f->inode->size;
    break;
  default:
    goto out;
  }
  int64_t new_off = base + (int64_t)offset;
  if (new_off < 0 || new_off > INT32_MAX)
    goto out;
  f->offset = (int32_t)new_off;
  ret = (int)new_off;
out:
  kmt->sem_signal(&vfs_lock);
  return ret;
}

static int vfs_link(const char *oldpath, const char *newpath) {
  int ret = -1;
  struct vfs_inode *target = NULL;
  struct vfs_inode *parent = NULL;
  char name[UFS_NAME_MAX + 1];

  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  if (!ctx || !oldpath || !newpath)
    goto out;
  if (vfs_path_lookup(ctx, oldpath, &target) != 0 || !target)
    goto out;
  if (vfs_path_parent(ctx, newpath, &parent, name, sizeof(name)) != 0 ||
      !parent)
    goto out;
  if (parent->type != T_DIR || !parent->ops || !parent->ops->link)
    goto out;
  ret = parent->ops->link(parent, name, target);
  if (ret == 0)
    ufs_sync();
out:
  if (target)
    vfs_inode_unref(target);
  if (parent)
    vfs_inode_unref(parent);
  kmt->sem_signal(&vfs_lock);
  return ret;
}

static int vfs_unlink(const char *pathname) {
  int ret = -1;
  struct vfs_inode *parent = NULL;
  char name[UFS_NAME_MAX + 1];

  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  if (!ctx || !pathname)
    goto out;
  if (vfs_path_parent(ctx, pathname, &parent, name, sizeof(name)) != 0 ||
      !parent)
    goto out;
  if (parent->type != T_DIR || !parent->ops || !parent->ops->unlink)
    goto out;
  ret = parent->ops->unlink(parent, name);
  if (ret == 0)
    ufs_sync();
out:
  if (parent)
    vfs_inode_unref(parent);
  kmt->sem_signal(&vfs_lock);
  return ret;
}

static int vfs_fstat(int fd, struct ufs_stat *buf) {
  int ret = -1;
  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  struct vfs_file *f = vfs_fd_get(ctx, fd);
  if (!ctx || !f || !f->inode || !buf || !f->inode->ops ||
      !f->inode->ops->fstat)
    goto out;
  ret = f->inode->ops->fstat(f->inode, buf);
out:
  kmt->sem_signal(&vfs_lock);
  return ret;
}

static int vfs_mkdir(const char *pathname) {
  int ret = -1;
  struct vfs_inode *parent = NULL;
  char name[UFS_NAME_MAX + 1];

  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  if (!ctx || !pathname)
    goto out;
  if (vfs_path_parent(ctx, pathname, &parent, name, sizeof(name)) != 0 ||
      !parent)
    goto out;
  if (parent->type != T_DIR || !parent->ops || !parent->ops->mkdir)
    goto out;
  ret = parent->ops->mkdir(parent, name);
  if (ret == 0)
    ufs_sync();
out:
  if (parent)
    vfs_inode_unref(parent);
  kmt->sem_signal(&vfs_lock);
  return ret;
}

static int vfs_chdir(const char *path) {
  int ret = -1;
  struct vfs_inode *inode = NULL;
  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  if (!ctx || !path)
    goto out;
  if (vfs_path_lookup(ctx, path, &inode) != 0 || !inode)
    goto out;
  if (inode->type != T_DIR)
    goto out;
  vfs_inode_unref(ctx->cwd);
  ctx->cwd = inode;
  inode = NULL; // ctx->cwd 接管引用
  ret = 0;
out:
  if (inode)
    vfs_inode_unref(inode);
  kmt->sem_signal(&vfs_lock);
  return ret;
}

static int vfs_dup(int fd) {
  int ret = -1;
  kmt->sem_wait(&vfs_lock);
  struct vfs_ctx *ctx = vfs_ctx_get();
  struct vfs_file *f = vfs_fd_get(ctx, fd);
  if (ctx && f) {
    int nfd = vfs_fd_alloc(ctx, f);
    if (nfd >= 0) {
      vfs_file_ref(f);
      ret = nfd;
    }
  }
  kmt->sem_signal(&vfs_lock);
  return ret;
}

MODULE_DEF(vfs) = {
    .init = vfs_init,
    .write = vfs_write,
    .read = vfs_read,
    .close = vfs_close,
    .open = vfs_open,
    .lseek = vfs_lseek,
    .link = vfs_link,
    .unlink = vfs_unlink,
    .fstat = vfs_fstat,
    .mkdir = vfs_mkdir,
    .chdir = vfs_chdir,
    .dup = vfs_dup,
};
