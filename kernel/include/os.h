// When we test your kernel implementation, the framework
// directory will be replaced. Any modifications you make
// to its files (e.g., kernel.h) will be lost.

// Note that some code requires data structure definitions
// (such as `sem_t`) to compile, and these definitions are
// not present in kernel.h.

// Include these definitions in os.h.

#include <common.h>

// 定义调试日志宏
#ifdef DEBUG_LOCAL
#define klog(fmt, ...)                                                         \
  printf("[CPU#%d] " fmt "\n", cpu_current(), ##__VA_ARGS__)
#else
#define klog(fmt, ...) ((void)0)
#endif

#define MAX_CPU 8
#define MAX_IRQ 32
#define KSTACK_SIZE 8192
#define STACK_CANARY 0xdeadbeefcafebabeULL
#define TASK_MAGIC 0x5441534bU
#define TASK_POISON 0xdeadbeefU
#define EFLAGS_IF (1u << 9)
#define KERNEL_CS 0x08
#define IRQ_SEQ_MIN (-2147483647 - 1)
#define IRQ_SEQ_MAX 2147483647

enum task_state {
  TASK_UNUSED = 0,
  TASK_RUNNABLE,
  TASK_RUNNING,
  TASK_BLOCKED,
  TASK_DEAD,
};

// 线程控制块
struct task {
  const char *name;
  Context *context;
  enum task_state state;
  bool on_cpu;   // 表示当前线程是否正在 CPU 上运行
  bool on_runq;  // 是否在全局就绪队列
  bool in_waitq; // 是否在某个 sem wait 队列中
  bool is_idle;  // per-CPU idle
  int last_cpu;  // 上次运行的 CPU 编号（-1 表示尚未运行），用于跨核迁移
  unsigned int cpu_seen_mask; // 已经运行过的 CPU 位掩码（Hard Test 迁移公平性）
  void *stack_base;
  Area kstack;
  struct task *runq_next;
  struct task *wait_next;
  uint32_t magic;
};

bool task_check(task_t *task);
// t == NULL 时只做 Context 基础合法性检查（步骤 5 尚无线程控制块）。
bool sane_context(task_t *t, Context *ctx);
bool check_stack_canary(task_t *t);

// 定义 CPU 数据结构
typedef struct percpu {
  int noff;        // 中断嵌套计数
  bool intena;     // 中断使能状态
  task_t *current; // 当前正在运行的线程
  task_t *idle;    // 当前 CPU 专属的空闲线程
  task_t *prev; // 上一次 trap 刚从本 CPU 切走，等待下次进 trap 彻底释放栈占用
} percpu_t;

struct spinlock {
  int locked;       // 锁的状态，0 表示未锁定，1 表示已锁定
  const char *name; // 锁的名称
  int cpu;          // 持有锁的 CPU ID
};

struct semaphore {
  const char *name;    // 信号量的名称
  int count;           // 信号量的计数值
  task_t *head, *tail; // 等待队列的头尾指针
  spinlock_t lock;     // 保护信号量的锁
};

typedef struct irq {
  int seq;           // 中断序号
  int event;         // 中断事件类型
  handler_t handler; // 中断处理函数
} irq_t;

extern percpu_t percpu[MAX_CPU];
// IRQ 回调表（按 seq 升序存放，启动期注册完毕后只读）
extern irq_t irqs[MAX_IRQ];
extern int irq_count;
