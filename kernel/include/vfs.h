#ifndef KERNEL_VFS_H
#define KERNEL_VFS_H

#include <os.h>
#include <stdint.h>

struct ufs_stat;
struct vfs_inode; // 内核态 inode 结构体，包含元数据和缓存
struct vfs_file; // 内核态文件结构体，包含文件描述符、偏移量和缓存
struct vfs_ctx; // 内核态上下文结构体，包含当前进程的文件描述符表和工作目录
struct vfs_mount; // 内核态挂载结构体，包含挂载点和文件系统信息

typedef struct fs_ops {
  struct vfs_inode *(*lookup)(struct vfs_inode *dir,
                              const char *name); // 查找目录下的文件或子目录
  // 从/向 file->offset 读写数据；不修改 offset，由 VFS 核心在成功后推进
  int (*read)(struct vfs_file *file, void *buf, size_t count);
  int (*write)(struct vfs_file *file, const void *buf, size_t count);
  int (*fstat)(struct vfs_inode *inode,
               struct ufs_stat *buf); // 获取文件或目录的元数据
  // 在 dir 下创建文件；成功时 *out 指向新 inode（持有 1 个引用）
  int (*create)(struct vfs_inode *dir, const char *name, int flags,
                struct vfs_inode **out);
  int (*mkdir)(struct vfs_inode *dir, const char *name); // 在目录下创建子目录
  int (*link)(struct vfs_inode *dir, const char *name,
              struct vfs_inode *target); // 在 dir 下创建指向 target 的硬链接
  int (*unlink)(struct vfs_inode *dir, const char *name); // 删除目录项
  void (*release)(struct vfs_inode *inode);               // 释放 inode 资源
} fs_ops_t;

struct vfs_inode {
  uint32_t ino;  // 文件系统内部编号，fstat 的 id 字段
  uint16_t type; // 文件类型，T_DIR 或 T_FILE
  uint32_t size; // 文件大小，fstat 的 size 字段
  uint32_t refcnt; // 引用计数，表示有多少文件描述符或目录项引用该 inode
  const fs_ops_t *ops;      // 文件系统操作函数指针表
  struct vfs_mount *mount;  // 所属挂载点
  struct vfs_inode *parent; // 父目录 inode；根目录的 parent 指向自身
  void *priv; // 文件系统私有数据，具体类型由不同文件系统实现
  struct vfs_inode *cache_next; // ufs inode 缓存链表（vfs.c 内部使用）
};

struct vfs_file {
  struct vfs_inode *inode; // 文件的 inode
  int32_t offset;          // 当前文件偏移量
  int flags;       // 打开文件的标志，O_RDONLY、O_WRONLY、O_RDWR 等
  uint32_t refcnt; // 引用计数，表示有多少文件描述符
};

struct vfs_ctx {
  struct vfs_inode *cwd; // 当前工作目录 inode
  struct vfs_file
      *fs_table[MAX_FDS]; // 文件描述符表，索引为 fd，值为 vfs_file 指针
};

// 表示 inode 所属的文件系统挂载实例
struct vfs_mount {
  const char *path; // 挂载点路径，如 "/mnt/ufs"
  struct vfs_inode *root;
  const fs_ops_t *ops; // 文件系统操作函数指针表
};

#endif /* KERNEL_VFS_H */
