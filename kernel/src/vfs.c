#include <common.h>
#include <user.h>

// VFS 实验: https://jyywiki.cn/OS/2021/labs/L3.html
// 三个文件系统: ufs (挂载在 /) + procfs (/proc) + devfs (/dev)
// 磁盘设备通过 dev->lookup("sda") 拿到，接口语义见实验页面 2.2 节。
// 注意: 全部 API 除了 vfs->init() 之外都可能被多个线程并发调用。

static void vfs_init() {
    // TODO: 初始化根文件系统，并挂载 /proc 与 /dev
}

static int vfs_write(int fd, void *buf, int count) {
    return -1;  // TODO
}

static int vfs_read(int fd, void *buf, int count) {
    return -1;  // TODO
}

static int vfs_close(int fd) {
    return -1;  // TODO
}

static int vfs_open(const char *pathname, int flags) {
    return -1;  // TODO
}

static int vfs_lseek(int fd, int offset, int whence) {
    return -1;  // TODO
}

static int vfs_link(const char *oldpath, const char *newpath) {
    return -1;  // TODO
}

static int vfs_unlink(const char *pathname) {
    return -1;  // TODO
}

static int vfs_fstat(int fd, struct ufs_stat *buf) {
    return -1;  // TODO
}

static int vfs_mkdir(const char *pathname) {
    return -1;  // TODO
}

static int vfs_chdir(const char *path) {
    return -1;  // TODO
}

static int vfs_dup(int fd) {
    return -1;  // TODO
}

MODULE_DEF(vfs) = {
    .init   = vfs_init,
    .write  = vfs_write,
    .read   = vfs_read,
    .close  = vfs_close,
    .open   = vfs_open,
    .lseek  = vfs_lseek,
    .link   = vfs_link,
    .unlink = vfs_unlink,
    .fstat  = vfs_fstat,
    .mkdir  = vfs_mkdir,
    .chdir  = vfs_chdir,
    .dup    = vfs_dup,
};
