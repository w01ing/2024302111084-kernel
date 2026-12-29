/*
 * Lab3 trapframe 布局。
 *
 * 这是 C 和 trampoline.S 共享的 ABI，不是可以随意重排的普通结构体。
 * 汇编代码用固定字节偏移保存和恢复寄存器，因此字段顺序、字段数量
 * 和每个字段的偏移必须始终与 trampoline.S 保持一致。
 */
#ifndef LAB2_TRAP_H
#define LAB2_TRAP_H

#include "types.h"

struct trapframe {
  uint64 kernel_satp;       /* 0：uservec 要写入 satp 的内核页表值 */
  uint64 kernel_sp;         /* 8：uservec 切换到的内核栈顶 */
  uint64 kernel_trap;       /* 16：jalr 前装入 t0 的 usertrap 地址 */
  uint64 epc;               /* 24：C 代码维护的用户返回 PC */
  uint64 kernel_hartid;     /* 32：恢复到 tp 的 hart 编号 */

  uint64 ra;                /* 40：用户返回地址寄存器 */
  uint64 sp;                /* 48：用户栈指针 */
  uint64 gp;                /* 56：用户全局指针 */
  uint64 tp;                /* 64：用户线程指针 */
  uint64 t0;                /* 72：用户临时寄存器 */
  uint64 t1;                /* 80：用户临时寄存器 */
  uint64 t2;                /* 88：用户临时寄存器 */
  uint64 s0;                /* 96：用户保存寄存器 */
  uint64 s1;                /* 104：用户保存寄存器 */
  uint64 a0;                /* 112：系统调用参数/返回值 */
  uint64 a1;                /* 120：系统调用第二个参数 */
  uint64 a2;                /* 128：系统调用第三个参数 */
  uint64 a3;                /* 136：用户参数寄存器 */
  uint64 a4;                /* 144：用户参数寄存器 */
  uint64 a5;                /* 152：用户参数寄存器 */
  uint64 a6;                /* 160：用户参数寄存器 */
  uint64 a7;                /* 168：系统调用号 */
  uint64 s2;                /* 176：用户保存寄存器 */
  uint64 s3;                /* 184：用户保存寄存器 */
  uint64 s4;                /* 192：用户保存寄存器 */
  uint64 s5;                /* 200：用户保存寄存器 */
  uint64 s6;                /* 208：用户保存寄存器 */
  uint64 s7;                /* 216：用户保存寄存器 */
  uint64 s8;                /* 224：用户保存寄存器 */
  uint64 s9;                /* 232：用户保存寄存器 */
  uint64 s10;               /* 240：用户保存寄存器 */
  uint64 s11;               /* 248：用户保存寄存器 */
  uint64 t3;                /* 256：用户临时寄存器 */
  uint64 t4;                /* 264：用户临时寄存器 */
  uint64 t5;                /* 272：用户临时寄存器 */
  uint64 t6;                /* 280：用户临时寄存器 */
};

/* 当前简化运行时只有一个活动用户进程，因此使用一个共享 trapframe。 */
extern struct trapframe stage1_tf;
/* LAB2-STAGE1：原阶段 1的 ecall 往返自测入口，保留用于排障回归。 */
extern char stage1_user_entry[];

/* LAB2-STAGE2：getpid/write/exit 系统调用自测入口。 */
extern char stage2_user_entry[];

/* LAB2-STAGE3：UART read/write 自测使用的用户入口和缓冲区。 */
extern char stage3_user_entry[];
extern char stage3_buffer[];

/* 阶段一手工构造的用户地址空间使用的一页用户栈。 */
#define STAGE1_USER_STACK 0x4000UL

/* 初始化内核页表、trapframe 的内核字段和用户 trap 入口。 */
void trap_init(void);

int trap_map_user_image(uint64 image_pa, uint64 image_size,
                        uint64 stack_pa, uint64 stack_va);

/* trampoline.uservec 完成寄存器保存和页表切换后进入这里。 */
void usertrap(void);

void kerneltrap(void);

/*
 * 准备 CSR 和 trapframe 状态，然后进入跳板中的 userret。
 * 本函数不直接执行 sret，真正的寄存器恢复和 sret 由汇编完成。
 */
void usertrapret(void) __attribute__((noreturn));

#endif
