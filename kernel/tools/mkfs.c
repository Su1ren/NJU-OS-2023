#include <user.h>
#include <ufs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <limits.h>

_Static_assert(sizeof(struct ufs_dirent) == UFS_DIRENT_SIZE,
               "struct ufs_dirent does not match UFS_DIRENT_SIZE");

static uint8_t *fs_block(uint8_t *disk, uint32_t blkno) {
  return disk + UFS_BASE + (size_t)blkno * UFS_BLOCK_SIZE;
}

static struct ufs_inode *inode_ptr(uint8_t *disk, const struct ufs_sb *sb,
                                   uint32_t ino) {
  uint32_t blk = sb->inode_start + ino / UFS_INODES_PER_BLOCK;
  uint32_t off = (ino % UFS_INODES_PER_BLOCK) * UFS_INODE_SIZE;
  return (struct ufs_inode *)(fs_block(disk, blk) + off);
}

static bool bit_test(const uint8_t *bm, uint32_t i) {
  return (bm[i / 8] >> (i % 8)) & 1u;
}
static void bit_set(uint8_t *bm, uint32_t i) {
  bm[i / 8] |= (uint8_t)(1u << (i % 8));
}

static uint32_t alloc_inode(uint8_t *disk, const struct ufs_sb *sb) {
  // 在 inode bitmap 中找到第一个未分配的 inode，标记为已分配并返回其编号。
  uint8_t *imap = fs_block(disk, sb->imap_start);
  // 遍历 inode bitmap，跳过 inode 0（保留）和 inode 1（根目录）。
  for (uint32_t i = 1; i < sb->ninodes; i++) {
    if (!bit_test(imap, i)) {
      bit_set(imap, i);
      return i;
    }
  }
  return 0; // 满了
}

static uint32_t alloc_block(uint8_t *disk, const struct ufs_sb *sb) {
  // 在数据块 bitmap 中找到第一个未分配的数据块，标记为已分配并返回其编号。
  uint8_t *dmap = fs_block(disk, sb->dmap_start);
  for (uint32_t b = sb->data_start; b < sb->nblocks; b++) {
    if (!bit_test(dmap, b)) {
      bit_set(dmap, b);
      memset(fs_block(disk, b), 0, UFS_BLOCK_SIZE);
      return b;
    }
  }
  return 0; // 磁盘满了
}

// 根据 inode 的 addrs[] 数组和间接块，返回文件的第 file_blk 块的磁盘块号。
// 如果 alloc 为 true，则在需要时分配间接块和数据块。
static uint32_t inode_block(uint8_t *disk, const struct ufs_sb *sb,
                            uint32_t ino, uint32_t file_blk, bool alloc) {
  struct ufs_inode *ip = inode_ptr(disk, sb, ino); // 查询 ino 对应的 inode

  // 如果 file_blk 小于 UFS_NDIRECT，则直接从 addrs[] 中获取数据块号。
  if (file_blk < UFS_NDIRECT) {
    if (ip->addrs[file_blk] == 0 && alloc)
      ip->addrs[file_blk] = alloc_block(disk, sb);
    return ip->addrs[file_blk];
  }

  // 否则，file_blk 超过了直接块的范围，需要使用单级间接块。
  uint32_t k = file_blk - UFS_NDIRECT;
  if (k >= UFS_ADDRS_PER_BLOCK)
    return 0; // 超过单级间接块容量（文件太大）

  // 获取间接块号，如果为 0 且 alloc 为 true，则分配一个新的间接块。
  uint32_t ib = ip->addrs[UFS_NDIRECT]; // 间接块
  if (ib == 0 && alloc) {
    ib = alloc_block(disk, sb);
    if (!ib)
      return 0;
    ip->addrs[UFS_NDIRECT] = ib;
  }
  if (!ib)
    return 0;
  // 获取间接块的内容（一个 uint32_t 数组），并返回第 k 个数据块号。
  uint32_t *ind = (uint32_t *)fs_block(disk, ib);
  if (ind[k] == 0 && alloc)
    ind[k] = alloc_block(disk, sb);
  return ind[k];
}

static int inode_write(uint8_t *disk, const struct ufs_sb *sb, uint32_t ino,
                       uint32_t offset, const void *buf, uint32_t len) {
  struct ufs_inode *ip = inode_ptr(disk, sb, ino);

  // 检查写入范围是否合法
  if ((uint64_t)offset + len > UFS_MAX_FILE_SIZE)
    return -1;

  const uint8_t *src = buf;
  while (len > 0) {
    // 获取块号和块内偏移量
    uint32_t file_blk = offset / UFS_BLOCK_SIZE;
    uint32_t blk_off = offset % UFS_BLOCK_SIZE;
    uint32_t n = UFS_BLOCK_SIZE - blk_off;
    if (n > len)
      n = len;

    // 获取文件的第 file_blk 块的磁盘块号
    uint32_t b = inode_block(disk, sb, ino, file_blk, true);
    if (!b)
      return -1;

    memcpy(fs_block(disk, b) + blk_off, src, n);
    offset += n;
    src += n;
    len -= n;
  }

  if (offset > ip->size)
    ip->size = offset;

  return 0;
}

static uint32_t count_entries(const char *path) {
  DIR *d = opendir(path);
  if (!d) {
    perror(path);
    return 0;
  }

  uint32_t count = 1; /* the directory itself */
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;

    char child[PATH_MAX];
    int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
    if (n < 0 || (size_t)n >= sizeof(child)) {
      fprintf(stderr, "Error: path too long: %s/%s\n", path, ent->d_name);
      closedir(d);
      return 0;
    }

    struct stat st;
    if (lstat(child, &st) != 0) {
      perror(child);
      closedir(d);
      return 0;
    }

    if (S_ISDIR(st.st_mode)) {
      uint32_t sub = count_entries(child);
      if (sub == 0 || count > UINT32_MAX - sub) {
        closedir(d);
        return 0;
      }
      count += sub;
    } else if (S_ISREG(st.st_mode)) {
      count++;
    } else {
      fprintf(stderr, "Error: unsupported file type: %s\n", child);
      closedir(d);
      return 0;
    }
  }

  closedir(d);
  return count;
}

static int dir_add(uint8_t *disk, const struct ufs_sb *sb, uint32_t dir_ino,
                   const char *name, uint32_t child_ino) {
  struct ufs_inode *dir_ip = inode_ptr(disk, sb, dir_ino);
  if (dir_ip->type != T_DIR)
    return -1;
  if (strlen(name) > UFS_NAME_MAX)
    return -1;
  struct ufs_dirent de;
  memset(&de, 0, sizeof(de));
  de.inode = child_ino;
  memcpy(de.name, name, strlen(name));

  return inode_write(disk, sb, dir_ino, dir_ip->size, &de, sizeof(de));
}

static int init_dir_inode(uint8_t *disk, const struct ufs_sb *sb, uint32_t ino,
                          uint32_t parent_ino) {
  struct ufs_inode *ip = inode_ptr(disk, sb, ino);
  memset(ip, 0, sizeof(*ip));
  ip->type = T_DIR;
  ip->size = 0;
  ip->nlink = 2; // "." and ".."
  if (dir_add(disk, sb, ino, ".", ino) != 0)
    return -1;
  if (dir_add(disk, sb, ino, "..", parent_ino) != 0)
    return -1;
  return 0;
}

static int host_has_entry(const char *root, const char *name) {
  char path[PATH_MAX];
  int n = snprintf(path, sizeof(path), "%s/%s", root, name);
  if (n < 0 || (size_t)n >= sizeof(path)) {
    fprintf(stderr, "Error: path too long: %s/%s\n", root, name);
    return -1;
  }
  struct stat st;
  if (lstat(path, &st) == 0)
    return 1;
  if (errno == ENOENT)
    return 0;
  perror(path);
  return -1;
}

static int ensure_root_mount_dirs(uint8_t *disk, const struct ufs_sb *sb,
                                  const char *host_root) {
  static const char *names[] = {"proc", "dev"};
  for (uint32_t i = 0; i < 2; i++) {
    int present = host_has_entry(host_root, names[i]);
    if (present < 0)
      return -1;
    if (present)
      continue;
    uint32_t ino = alloc_inode(disk, sb);
    if (!ino) {
      fprintf(stderr, "Error: no free inodes for /%s\n", names[i]);
      return -1;
    }
    if (init_dir_inode(disk, sb, ino, sb->root_ino) != 0)
      return -1;
    if (dir_add(disk, sb, sb->root_ino, names[i], ino) != 0) {
      fprintf(stderr, "Error: failed to add /%s\n", names[i]);
      return -1;
    }
    struct ufs_inode *root_ip = inode_ptr(disk, sb, sb->root_ino);
    root_ip->nlink++;
  }
  return 0;
}

// 递归地将目录及其内容打包到文件系统中
static int pack_dir(uint8_t *disk, const struct ufs_sb *sb, uint32_t dir_ino,
                    const char *path) {
  DIR *d = opendir(path);
  if (!d) {
    perror(path);
    return -1;
  }
  // 遍历目录项
  struct dirent *ent;
  int ret = 0;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    if (strlen(ent->d_name) > UFS_NAME_MAX) {
      fprintf(stderr, "Error: name too long: %s/%s\n", path, ent->d_name);
      ret = -1;
      break;
    }
    // 构造子路径
    char child[PATH_MAX];
    int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
    if (n < 0 || (size_t)n >= sizeof(child)) {
      fprintf(stderr, "Error: path too long: %s/%s\n", path, ent->d_name);
      ret = -1;
      break;
    }
    // 获取子路径的文件状态
    struct stat st;
    // 分配一个新的 inode
    if (lstat(child, &st) != 0) {
      perror(child);
      ret = -1;
      break;
    }
    uint32_t child_ino = alloc_inode(disk, sb);
    if (child_ino == 0) {
      fprintf(stderr, "Error: no free inodes\n");
      ret = -1;
      break;
    }
    // 如果是目录，则递归打包；如果是文件，则写入内容
    if (S_ISDIR(st.st_mode)) {
      // 递归建立子目录
      if (init_dir_inode(disk, sb, child_ino, dir_ino) != 0) {
        fprintf(stderr, "Error: failed to initialize directory inode\n");
        ret = -1;
        break;
      }
      if (pack_dir(disk, sb, child_ino, child) != 0) {
        ret = -1;
        break;
      }
      if (dir_add(disk, sb, dir_ino, ent->d_name, child_ino) != 0) {
        fprintf(stderr, "Error: failed to add directory entry\n");
        ret = -1;
        break;
      }
    } else if (S_ISREG(st.st_mode)) {
      // 写入文件内容
      if ((uint64_t)st.st_size > UFS_MAX_FILE_SIZE) {
        fprintf(stderr, "Error: file too large: %s\n", child);
        ret = -1;
        break;
      }
      struct ufs_inode *ip = inode_ptr(disk, sb, child_ino);
      memset(ip, 0, sizeof(*ip));
      ip->type = T_FILE;
      ip->size = 0;
      ip->nlink = 1;

      int ffd = open(child, O_RDONLY);
      if (ffd < 0) {
        perror(child);
        ret = -1;
        break;
      }
      // 读取文件内容并写入 inode
      uint8_t buf[UFS_BLOCK_SIZE];
      ssize_t nread;
      uint32_t offset = 0;
      while ((nread = read(ffd, buf, sizeof(buf))) > 0) {
        if (inode_write(disk, sb, child_ino, offset, buf, (uint32_t)nread) !=
            0) {
          fprintf(stderr, "Error: failed to write file content: %s\n", child);
          ret = -1;
          break;
        }
        offset += (uint32_t)nread;
      }
      if (nread < 0) {
        perror(child);
        ret = -1;
      }
      close(ffd);
      if (ret != 0)
        break;
      if (dir_add(disk, sb, dir_ino, ent->d_name, child_ino) != 0) {
        fprintf(stderr, "Error: failed to add directory entry: %s\n", child);
        ret = -1;
        break;
      }
    } else {
      // 暂时不支持其他类型的文件（如符号链接、设备文件等）
      fprintf(stderr, "Error: unsupported file type: %s\n", child);
      ret = -1;
      break;
    }
  }
  closedir(d);
  return ret;
}

int main(int argc, char *argv[]) {
  if (argc != 4) {
    fprintf(stderr, "Usage: %s <SIZE_MiB> <IMAGE> <DIR>\n", argv[0]);
    return 1;
  }

  char *end = NULL;
  errno = 0;
  long mib = strtol(argv[1], &end, 10);
  if (errno != 0 || end == argv[1] || *end != '\0' || mib <= 0 ||
      (uint64_t)mib > UFS_AM_DISK_SIZE / (1u << 20)) {
    fprintf(stderr, "Error: SIZE_MiB must be an integer in [1, %u]\n",
            (unsigned)(UFS_AM_DISK_SIZE >> 20));
    return 1;
  }

  uint64_t size64 = (uint64_t)mib << 20;
  if (size64 <= UFS_BASE) {
    fprintf(stderr, "Error: image size must be greater than UFS_BASE (%u)\n",
            (unsigned)UFS_BASE);
    return 1;
  }
  size_t size = (size_t)size64;

  struct stat st;
  if (stat(argv[3], &st) != 0 || !S_ISDIR(st.st_mode)) {
    fprintf(stderr, "Error: DIR must be an existing directory\n");
    return 1;
  }

  int fd = open(argv[2], O_RDWR);
  if (fd < 0) {
    perror("open IMAGE");
    return 1;
  }
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    fprintf(stderr, "Error: IMAGE must be an existing regular file\n");
    close(fd);
    return 1;
  }
  if ((uint64_t)st.st_size > UFS_BASE) {
    fprintf(stderr,
            "Error: IMAGE prefix (%lld bytes) exceeds UFS_BASE (%u bytes)\n",
            (long long)st.st_size, (unsigned)UFS_BASE);
    close(fd);
    return 1;
  }
  if ((uint64_t)st.st_size > size64) {
    fprintf(stderr, "Error: IMAGE is larger than requested size\n");
    close(fd);
    return 1;
  }
  if (ftruncate(fd, (off_t)size) != 0) {
    perror("ftruncate");
    close(fd);
    return 1;
  }
  uint8_t *disk = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (disk == MAP_FAILED) {
    perror("mmap");
    close(fd);
    return 1;
  }

  /* Keep the kernel prefix intact and clear the filesystem area. */
  memset(disk + UFS_BASE, 0, size - UFS_BASE);

  // TODO: mkfs
  // 按递归目录树分配 inode、写入目录项、分配数据块、写入文件内容
  // 写入 inode/bitmap/superblock 等元数据
  uint32_t nblocks = (uint32_t)((size - UFS_BASE) / UFS_BLOCK_SIZE);
  uint32_t entries = count_entries(argv[3]);
  if (entries == 0) {
    goto fail_cleanup;
  }
  uint32_t need = entries + 1 + 2; /* inode 0 + optional /proc and /dev */
  uint32_t ninodes = need > 1024u ? need : 1024u;

  // 向上取整到 UFS_INODES_PER_BLOCK 的整数倍，确保 inode 表占据完整的块
  ninodes = (ninodes + UFS_INODES_PER_BLOCK - 1u) / UFS_INODES_PER_BLOCK *
            UFS_INODES_PER_BLOCK; /* round up to block size */
  uint32_t imap_blocks = UFS_BITMAP_BLOCKS(ninodes);
  uint32_t dmap_blocks = UFS_BITMAP_BLOCKS(nblocks);
  uint32_t inode_table_blocks = UFS_INODE_TABLE_BLOCKS(ninodes);

  struct ufs_sb sb = {.magic = UFS_MAGIC,
                      .version = UFS_VERSION,
                      .block_size = UFS_BLOCK_SIZE,
                      .fs_base = UFS_BASE,
                      .nblocks = nblocks,
                      .ninodes = ninodes,
                      .root_ino = UFS_ROOT_INO,
                      .imap_start = 1u, /* block 0 is superblock */
                      .dmap_start = 1u + imap_blocks,
                      .inode_start = 1u + imap_blocks + dmap_blocks,
                      .data_start =
                          1u + imap_blocks + dmap_blocks + inode_table_blocks};

  if (sb.data_start >= sb.nblocks) {
    fprintf(stderr, "Error: not enough space for filesystem metadata\n");
    goto fail_cleanup;
  }

  /* Mark metadata blocks and reserved/root inodes as allocated. */
  uint8_t *imap = fs_block(disk, sb.imap_start);
  uint8_t *dmap = fs_block(disk, sb.dmap_start);
  bit_set(imap, 0); /* inode 0 reserved */
  bit_set(imap, sb.root_ino);
  // 在数据块 bitmap 中标记所有元数据块为已分配，包括 inode
  // 位图、数据位图、inode 表和根目录数据块。
  for (uint32_t b = 0; b < sb.data_start; b++)
    bit_set(dmap, b);

  /* Write superblock to block 0 and initialize root inode. */
  memcpy(fs_block(disk, 0), &sb, sizeof(sb));
  if (init_dir_inode(disk, &sb, UFS_ROOT_INO, UFS_ROOT_INO) != 0) {
    fprintf(stderr, "Error: failed to initialize root directory inode\n");
    goto fail_cleanup;
  }
  if (pack_dir(disk, &sb, UFS_ROOT_INO, argv[3]) != 0) {
    fprintf(stderr, "Error: failed to pack directory %s\n", argv[3]);
    goto fail_cleanup;
  }
  // 确保 /proc 和 /dev 目录存在于根目录下，如果不存在则创建它们。
  if (ensure_root_mount_dirs(disk, &sb, argv[3]) != 0) {
    fprintf(stderr, "Error: failed to create /proc or /dev\n");
    goto fail_cleanup;
  }
  munmap(disk, size);
  close(fd);
  return 0;

fail_cleanup:
  munmap(disk, size);
  close(fd);
  return 1;
}
