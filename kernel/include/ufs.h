#ifndef KERNEL_UFS_H
#define KERNEL_UFS_H

#include <stdint.h>

/*
 * ufs on-disk layout, shared by host mkfs and kernel vfs.
 *
 * All on-disk block numbers in ufs_sb and ufs_inode are filesystem-relative:
 *   sda byte offset = UFS_BASE + blkno * UFS_BLOCK_SIZE
 * Block 0 is the superblock. UFS_BASE leaves room for the AM kernel prefix.
 *
 * Bitmap format:
 *   - inode bitmap: bit i (0 <= i < ninodes), 1 = allocated; bit 0 reserved.
 *   - data bitmap : bit b (0 <= b < nblocks), 1 = allocated;
 *                   metadata blocks 0 .. data_start-1 are always allocated.
 *   - Bit i is byte i / 8, mask 1u << (i % 8).
 */

#define UFS_MAGIC 0x55465331u /* "UFS1" */
#define UFS_VERSION 1u

#define UFS_BLOCK_SIZE 4096u
#define UFS_BASE (1u << 20)          /* 1 MiB; must be 4 KiB aligned */
#define UFS_AM_DISK_SIZE (64u << 20) /* AM ioe.c DISKSZ = 64 MiB */

#define UFS_NDIRECT 12u
#define UFS_NINDIRECT 1u
#define UFS_ADDRS_PER_BLOCK (UFS_BLOCK_SIZE / sizeof(uint32_t))
#define UFS_MAX_FILE_BLOCKS (UFS_NDIRECT + UFS_ADDRS_PER_BLOCK * UFS_NINDIRECT)
#define UFS_MAX_FILE_SIZE ((uint64_t)UFS_MAX_FILE_BLOCKS * UFS_BLOCK_SIZE)

#define UFS_ROOT_INO 1u
/* sizeof(struct ufs_dirent) in framework/user.h: 4-byte inode + 28-byte name. */
#define UFS_DIRENT_SIZE 32u
#define UFS_NAME_MAX 27u /* ufs_dirent.name has 28 bytes including '\0' */

struct ufs_sb {
  uint32_t magic;       /* UFS_MAGIC */
  uint32_t version;     /* UFS_VERSION */
  uint32_t block_size;  /* UFS_BLOCK_SIZE */
  uint32_t fs_base;     /* byte offset of block 0 on sda: UFS_BASE */
  uint32_t nblocks;     /* total fs blocks, including metadata */
  uint32_t ninodes;     /* number of inode slots, 0 .. ninodes-1 */
  uint32_t root_ino;    /* root inode number, >= 1 */
  uint32_t inode_start; /* fs-relative block of inode table */
  uint32_t imap_start;  /* fs-relative block of inode bitmap */
  uint32_t dmap_start;  /* fs-relative block of data-block bitmap */
  uint32_t data_start;  /* fs-relative first data block */
  uint32_t reserved[5]; /* zero-filled; pads struct to 64 bytes */
};

struct ufs_inode {
  uint16_t type;    /* 0 = free; T_DIR (1) / T_FILE (2) from user.h */
  uint16_t nlink;   /* hard link count */
  uint32_t size;    /* file bytes; directory size multiple of UFS_DIRENT_SIZE */
  uint32_t addrs[UFS_NDIRECT + UFS_NINDIRECT]; /* fs-relative block numbers */
  uint32_t reserved; /* zero-filled; pads struct to 64 bytes */
};

#define UFS_INODE_SIZE ((uint32_t)sizeof(struct ufs_inode))
#define UFS_INODES_PER_BLOCK (UFS_BLOCK_SIZE / UFS_INODE_SIZE)
#define UFS_INODE_TABLE_BLOCKS(ninodes)                                        \
  ((uint32_t)((((uint64_t)(ninodes)) * UFS_INODE_SIZE + UFS_BLOCK_SIZE - 1u) / \
              UFS_BLOCK_SIZE))
#define UFS_BITMAP_BYTES(nbits) ((((uint64_t)(nbits)) + 7u) / 8u)
#define UFS_BITMAP_BLOCKS(nbits)                                               \
  ((uint32_t)((UFS_BITMAP_BYTES(nbits) + UFS_BLOCK_SIZE - 1u) /               \
              UFS_BLOCK_SIZE))

_Static_assert(UFS_BASE % UFS_BLOCK_SIZE == 0,
               "UFS_BASE must be block-aligned");
_Static_assert(UFS_BASE < UFS_AM_DISK_SIZE,
               "UFS_BASE must leave room in the AM disk");
_Static_assert(UFS_BLOCK_SIZE % sizeof(uint32_t) == 0,
               "UFS_BLOCK_SIZE must be a multiple of 4");
_Static_assert(UFS_BLOCK_SIZE % UFS_INODE_SIZE == 0,
               "UFS_BLOCK_SIZE must hold an integer number of inodes");
_Static_assert(sizeof(struct ufs_sb) == 64, "ufs_sb must be 64 bytes");
_Static_assert(sizeof(struct ufs_inode) == 64, "ufs_inode must be 64 bytes");
_Static_assert(UFS_DIRENT_SIZE == 4u + UFS_NAME_MAX + 1u,
               "UFS_DIRENT_SIZE must match struct ufs_dirent");

#endif /* KERNEL_UFS_H */