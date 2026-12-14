#include "x86-qemu.h"

static Context *(*user_handler)(Event, Context *) = NULL;
// idt 数组表示中断描述符表，用于存储每个中断号对应的中断处理函数的入口地址
#if __x86_64__
static GateDesc64 idt[NR_IRQ];
#define GATE GATE64
#else
static GateDesc32 idt[NR_IRQ];
#define GATE GATE32
#endif

// 声明中断处理函数的入口地址，函数名为 __am_irq{id}，其中 {id} 为中断号
#define IRQHANDLE_DECL(id, dpl, err) void __am_irq##id();

IRQS(IRQHANDLE_DECL)
void __am_irqall();
void __am_kcontext_start();

void __am_irq_handle(struct trap_frame *tf) {
  Context *saved_ctx = &tf->saved_context;
  Event ev = {
      .event = EVENT_NULL, // 中断事件类型，初始为 EVENT_NULL，表示没有事件
      .cause = 0, // 中断原因，初始为 0，表示没有原因
      .ref = 0,
      .msg = "(no message)",
  };

#if __x86_64
  saved_ctx->rip = tf->rip;
  saved_ctx->cs = tf->cs;
  saved_ctx->rflags = tf->rflags;
  saved_ctx->rsp = tf->rsp;
  saved_ctx->rsp0 = CPU->tss.rsp0;
  saved_ctx->ss = tf->ss;
#else
  saved_ctx->eip = tf->eip;
  saved_ctx->cs = tf->cs;
  saved_ctx->eflags = tf->eflags;
  saved_ctx->esp0 = CPU->tss.esp0;
  saved_ctx->ss3 = USEL(SEG_UDATA);
  // no ss/esp saved for DPL_KERNEL
  saved_ctx->esp = (tf->cs & DPL_USER ? tf->esp : (uint32_t)(tf + 1) - 8);
#endif
  saved_ctx->cr3 = (void *)get_cr3();

#define IRQ T_IRQ0 +
#define MSG(m) ev.msg = m;

  // 如果中断号在 0 到 31 之间，表示是硬件中断或异常，需要向 LAPIC 发送 EOI
  // 信号，通知 LAPIC 中断处理完成
  if (IRQ 0 <= tf->irq && tf->irq < IRQ 32) {
    __am_lapic_eoi();
  }
  // 根据中断号，设置中断事件类型和原因，并打印中断信息
  switch (tf->irq) {
  case IRQ 0: // 时钟中断
    MSG("timer interrupt (lapic)")
    ev.event = EVENT_IRQ_TIMER;
    break;
  case IRQ 1: // I/O 设备中断，键盘
    MSG("I/O device IRQ1 (keyboard)")
    ev.event = EVENT_IRQ_IODEV;
    break;
  case IRQ 4: // I/O 设备中断，串口
    MSG("I/O device IRQ4 (COM1)")
    ev.event = EVENT_IRQ_IODEV;
    break;
  case EX_SYSCALL: // 系统调用中断
    MSG("int $0x80 system call")
    ev.event = EVENT_SYSCALL;
    break;
  case EX_YIELD: // 线程切换中断
    MSG("int $0x81 yield")
    ev.event = EVENT_YIELD;
    break;
  case EX_DE: // 除零异常
    MSG("DE #0 divide by zero")
    ev.event = EVENT_ERROR;
    break;
  case EX_UD: // 无效操作码异常
    MSG("UD #6 invalid opcode")
    ev.event = EVENT_ERROR;
    break;
  case EX_NM: // 协处理器异常
    MSG("NM #7 coprocessor error")
    ev.event = EVENT_ERROR;
    break;
  case EX_DF: // 双重故障异常
    MSG("DF #8 double fault")
    ev.event = EVENT_ERROR;
    break;
  case EX_TS: // 无效任务状态段异常
    MSG("TS #10 invalid TSS")
    ev.event = EVENT_ERROR;
    break;
  case EX_NP: // 段不存在异常
    MSG("NP #11 segment/gate not present")
    ev.event = EVENT_ERROR;
    break;
  case EX_SS: // 栈段异常
    MSG("SS #12 stack fault")
    ev.event = EVENT_ERROR;
    break;
  case EX_GP: // 通用保护异常
    MSG("GP #13, general protection fault")
    ev.event = EVENT_ERROR;
    break;
  case EX_PF: // 页错误异常
    MSG("PF #14, page fault, @cause: PROT_XXX")
    ev.event = EVENT_PAGEFAULT;
    if (tf->errcode & 0x1)
      ev.cause |= MMAP_NONE;
    if (tf->errcode & 0x2)
      ev.cause |= MMAP_WRITE;
    else
      ev.cause |= MMAP_READ;
    ev.ref = get_cr2();
    break;
  default:
    MSG("unrecognized interrupt/exception")
    ev.event = EVENT_ERROR;
    ev.cause = tf->errcode;
    break;
  }

  // 根据用户定义的中断处理函数，处理当前中断事件，并返回一个新的上下文，如果返回的上下文为空，则触发
  // panic
  Context *ret_ctx = user_handler(ev, saved_ctx);
  panic_on(!ret_ctx, "returning to NULL context");

  if (ret_ctx->cr3) {
    set_cr3(ret_ctx->cr3);
#if __x86_64__
    CPU->tss.rsp0 = ret_ctx->rsp0;
#else
    CPU->tss.ss0 = KSEL(SEG_KDATA);
    CPU->tss.esp0 = ret_ctx->esp0;
#endif
  }

  // 根据返回的上下文，恢复寄存器值，并使用 iret 指令返回到中断发生前的上下文
  __am_iret(ret_ctx);
}

// 初始化中断处理程序，设置中断描述符表，并注册用户定义的中断处理函数
bool cte_init(Context *(*handler)(Event, Context *)) {
  // CTE 初始化只能在引导 CPU 上进行，且必须提供一个有效的中断处理函数
  panic_on(cpu_current() != 0, "init CTE in non-bootstrap CPU");
  panic_on(!handler, "no interrupt handler");

  for (int i = 0; i < NR_IRQ; i++) {
    idt[i] = GATE(STS_TG, KSEL(SEG_KCODE), __am_irqall, DPL_KERN);
  }
#define IDT_ENTRY(id, dpl, err)                                                \
  idt[id] = GATE(STS_TG, KSEL(SEG_KCODE), __am_irq##id, DPL_##dpl);
  IRQS(IDT_ENTRY)

  user_handler = handler;
  return true;
}

void yield() { interrupt(0x81); }

bool ienabled() { return (get_efl() & FL_IF) != 0; }

// 设置中断使能状态，如果 enable 为 true，则开启中断，否则关闭中断
void iset(bool enable) {
  if (enable)
    sti(); // 开启中断
  else
    cli(); // 关闭中断
}

// kernel context 不能返回，若返回则触发 panic
void __am_panic_on_return() { panic("kernel context returns"); }

// 创造一个内核上下文
// kstack 表示内核栈的区域，entry 表示内核上下文的入口函数，arg
// 表示传递给入口函数的参数
Context *kcontext(Area kstack, void (*entry)(void *), void *arg) {
  Context *ctx = kstack.end - sizeof(Context);
  *ctx = (Context){0};

#if __x86_64__
  ctx->cs = KSEL(SEG_KCODE); // 设置代码段选择子为内核代码段
  ctx->rip = (uintptr_t)
      __am_kcontext_start; // 下一条指令的地址为跳板
                           // __am_kcontext_start，跳板会跳转到 entry 函数
  ctx->rflags = FL_IF; // 设置标志寄存器的中断标志位为 1，表示允许中断
  ctx->rsp = (uintptr_t)kstack.end; // 设置栈指针为内核栈的结束地址，栈向下增长
#else
  ctx->ds = KSEL(SEG_KDATA);
  ctx->cs = KSEL(SEG_KCODE);
  ctx->eip = (uintptr_t)__am_kcontext_start;
  ctx->eflags = FL_IF;
  ctx->esp = (uintptr_t)kstack.end;
#endif

  ctx->GPR1 = (uintptr_t)arg; // x86-64 架构中，函数参数通过寄存器传递，arg
                              // 作为第一个参数传递给内核上下文的入口函数
  ctx->GPR2 = (uintptr_t)
      entry; // 第二个参数对应于内核上下文的入口函数的地址，内核上下文的入口函数会在执行时跳转到该地址

  return ctx;
}

// 每个 CPU 都初始化 irq，并设置中断描述符表，启用时钟中断和 I/O 设备中断
void __am_percpu_initirq() {
  __am_ioapic_enable(IRQ_KBD, 0);
  __am_ioapic_enable(IRQ_COM1, 0);
  set_idt(
      idt,
      sizeof(idt)); // 设置中断描述符表的基址和大小，告诉 CPU 中断描述符表的位置
}
