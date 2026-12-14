#include "x86-qemu.h"

// 声明全局符号 __am_kcontext_start，表示内核上下文的起始点
// 该符号在汇编代码中定义，用于在内核上下文切换时跳转到指定的入口函数
.globl __am_kcontext_start
__am_kcontext_start:
  // rdi = arg, rsi = entry
  pushq $__am_panic_on_return
  jmpq *%rsi

// 声明全局符号 trap，表示中断处理程序的入口点
trap:
  cli // 关闭中断，防止在处理中断时被其他中断打断
  subq  $48, %rsp // 依次保存从 rax 到 r15 的寄存器值，以及 cr3 寄存器的值，供中断处理程序使用
  pushq %r15
  pushq %r14
  pushq %r13
  pushq %r12
  pushq %r11
  pushq %r10
  pushq %r9
  pushq %r8
  pushq %rdi
  pushq %rsi
  pushq %rbp
  pushq %rdx
  pushq %rcx
  pushq %rbx
  pushq %rax
  pushq $0  // cr3, saved in __am_irq_handle

  movq  %rsp, %rdi // 栈指针传给 __am_irq_handle 函数，供其使用
  call  __am_irq_handle // 调用中断处理函数，处理完中断后返回

// 全局符号 __am_iret，表示中断返回的入口点
// 逆序恢复之前保存的寄存器值，并使用 iretq 指令返回到中断发生前的上下文
.globl __am_iret
__am_iret:
  movq  %rdi, %rsp
  movq  160(%rsp), %rax
  movw  %ax, %ds
  movw  %ax, %es
  addq  $8, %rsp
  popq  %rax
  popq  %rbx
  popq  %rcx
  popq  %rdx
  popq  %rbp
  popq  %rsi
  popq  %rdi
  popq  %r8
  popq  %r9
  popq  %r10
  popq  %r11
  popq  %r12
  popq  %r13
  popq  %r14
  popq  %r15
  iretq

#define NOERR     push $0 // 不需要错误码时，压入 0 作为占位符
#define ERR // 需要错误码时，不做任何操作，由 CPU 自动压入错误码
// 为每个中断号定义一个中断处理函数，函数名为 __am_irq{id}，其中 {id} 为中断号
#define IRQ_DEF(id, dpl, err) \
  .globl __am_irq##id; __am_irq##id: cli;      err; push $id; jmp trap;
IRQS(IRQ_DEF)
  .globl  __am_irqall;  __am_irqall: cli; push $0; push $-1; jmp trap;
