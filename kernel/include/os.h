#ifndef KERNEL_OS_H
#define KERNEL_OS_H

// When we test your kernel implementation, the framework
// directory will be replaced. Any modifications you make
// to its files (e.g., kernel.h) will be lost.

// Note that some code requires data structure definitions
// (such as `sem_t`) to compile, and these definitions are
// not present in kernel.h.

// Include these definitions in os.h.

#include <common.h>
#include <stdint.h>

// 定义调试日志宏
#ifdef DEBUG_LOCAL
#define klog(fmt, ...)                                                         \
  printf("[CPU#%d] " fmt "\n", cpu_current(), ##__VA_ARGS__)
#else
#define klog(fmt, ...) ((void)0)
#endif

#define MAX_CPU 8
#define MAX_IRQ 32
#define MAX_FDS 256     // 每个进程最多打开的文件描述符数量
#define MAX_NAME_LEN 64 // 线程/进程名称最大长度
#define KSTACK_SIZE 8192
#define STACK_CANARY 0xdeadbeefcafebabeULL
#define TASK_MAGIC 0x5441534bU
#define TASK_POISON 0xdeadbeefU
#define EFLAGS_IF (1u << 9)
#define KERNEL_CS 0x08
#define USER_CS 0x1b
#define DPL_USER 3
#define USER_BASE 0x100000000000
#define USER_END 0x108000000000
#define PGSIZE (1 << 12)
#define IRQ_SEQ_MIN (-2147483647 - 1)
#define IRQ_SEQ_MAX 2147483647
#define MAX(x, y) ((x) > (y) ? (x) : (y))
#define MIN(x, y) ((x) < (y) ? (x) : (y))

enum task_state {
  TASK_UNUSED = 0,
  TASK_RUNNABLE,
  TASK_RUNNING,
  TASK_BLOCKED,
  TASK_DEAD,
};

enum proc_state {
  PROC_EMBRYO = 0,
  PROC_ALIVE,
  PROC_DYING,
  PROC_ZOMBIE_REAP,
};

struct vfs_ctx;

typedef struct task {
  uint32_t tid; // 线程 ID，唯一标识一个线程
  const char *name;
  char name_buf
      [MAX_NAME_LEN]; // 用于存储线程名称的缓冲区，避免使用外部字符串指针
  Context *context;
  Context *uctx;     // 指向系统调用最外层的 trap frame
  struct proc *proc; // 所属进程（NULL 表示内核线程）
  enum task_state state;
  bool on_cpu;   // 表示当前线程是否正在 CPU 上运行
  bool on_runq;  // 是否在全局就绪队列
  bool in_waitq; // 是否在某个 sem wait 队列中
  bool is_idle;  // per-CPU idle
  int last_cpu; // 上次运行的 CPU 编号（-1 表示尚未运行），用于跨核迁移
  unsigned int cpu_seen_mask; // 已经运行过的 CPU 位掩码（Hard Test 迁移公平性）
  void *stack_base;
  Area kstack;
  struct task *runq_next;
  struct task *wait_next;
  struct task *active_next; // 用于全局活动线程列表
  uint32_t magic;
  struct vfs_ctx *vfs_ctx; // 所属进程的 VFS 上下文（NULL 表示内核线程）
} task_t;

bool task_check(task_t *task);
// t == NULL 时只做 Context 基础合法性检查（步骤 5 尚无线程控制块）。
bool sane_context(task_t *t, Context *ctx);
bool check_stack_canary(task_t *t);

// 线程销毁前回收其 VFS 上下文（fd 表与 cwd 引用）。由 kmt_teardown 调用；
// vfs 尚未初始化或线程从未使用 VFS 时安全返回。
void vfs_task_cleanup(task_t *task);

struct kmt_stack_info {
  uint32_t tid;
  char name[MAX_NAME_LEN];
  enum task_state state;
};

// 返回活动（非 idle）线程总数；最多向 buf 写入 min(总数, buf_len) 条，
// buf 可为 NULL（此时只查询总数）。
size_t kmt_task_snapshot(struct kmt_stack_info *buf, size_t buf_len);
bool kmt_task_lookup(uint32_t tid, struct kmt_stack_info *info);
uint32_t kmt_active_count(void);

void kmt_create_ustack(task_t *task, const char *name);
void kmt_enqueue_utask(task_t *task);

// 用链表串起虚拟内存区域（VMA），每个进程维护自己的 VMA 链表。
typedef struct vma {
  uintptr_t start;  // 页对齐的虚拟内存区域的起始地址
  uintptr_t end;    // 页对齐的虚拟内存区域的结束地址
  int prot;         // 访问权限标志
  int flags;        // mmap 的标志
  struct vma *next; // 指向下一个虚拟内存区域的指针
} vma_t;

// 定义 CPU 数据结构
typedef struct percpu {
  int noff;        // 中断嵌套计数
  bool intena;     // 中断使能状态
  task_t *current; // 当前正在运行的线程
  task_t *idle;    // 当前 CPU 专属的空闲线程
  task_t *prev; // 上一次 trap 刚从本 CPU 切走，等待下次进 trap 彻底释放栈占用
} percpu_t;

typedef struct spinlock {
  int locked;       // 锁的状态，0 表示未锁定，1 表示已锁定
  const char *name; // 锁的名称
  int cpu;          // 持有锁的 CPU ID
} spinlock_t;

typedef struct semaphore {
  const char *name;    // 信号量的名称
  int count;           // 信号量的计数值
  task_t *head, *tail; // 等待队列的头尾指针
  spinlock_t lock;     // 保护信号量的锁
} sem_t;

typedef struct irq {
  int seq;           // 中断序号
  int event;         // 中断事件类型
  handler_t handler; // 中断处理函数
} irq_t;

typedef struct proc {
  int pid;
  enum proc_state state;
  task_t *task;              // 关联的调度线程
  AddrSpace as;              // 进程的地址空间
  vma_t *vmas;               // 进程的虚拟内存区域链表
  struct proc *parent;       // 父进程指针
  struct proc *children;     // 子进程链表头指针
  struct proc *sibling_next; // 子进程链表的下一个兄弟
  int alive_children;        // 活跃子进程计数
  int child_exit_code;       // 子进程退出码
  bool has_exited_child;     // 是否有子进程已经退出
  bool is_waiting;           // 是否正在等待子进程退出
  sem_t wait_sem;            // 用于 wait() 的信号量
  uint64_t wake_us;          // 用于 sleep() 的唤醒时间
  sem_t sleep_sem;           // 用于 sleep() 的信号量
  struct proc *next;         // 用于链表连接所有进程
  struct proc *sleep_next;   // 用于链表连接睡眠队列中的进程
} proc_t;

extern percpu_t percpu[MAX_CPU];
// IRQ 回调表（按 seq 升序存放，启动期注册完毕后只读）
extern irq_t irqs[MAX_IRQ];
extern int irq_count;

#endif /* KERNEL_OS_H */
