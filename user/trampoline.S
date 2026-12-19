#include "../kernel/framework/syscall.h"
// 这段汇编是 x86-64 Linux 下的程序入口点，定义了 _start 标签作为程序的起始位置。它调用 main 函数
// 并将返回值存储在 %rax 寄存器中，然后将其移动到 %rdi 寄存器中，准备作为 exit 系统调用的参数。
// 最后，它设置 %rax 寄存器为 SYS_exit 系统调用号，并触发中断 0x80 来退出程序。
.globl _start
_start:
  call main
  mov %rax, %rdi
  mov $SYS_exit, %rax
  int $0x80
