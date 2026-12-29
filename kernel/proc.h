#ifndef LAB4_PROC_H
#define LAB4_PROC_H

#include "types.h"
#include "riscv.h"
#include "param.h"
#include "spinlock.h"
#include "trap.h"

struct file;
struct inode;

struct context {
  uint64 ra;
  uint64 sp;
  uint64 s0;
  uint64 s1;
  uint64 s2;
  uint64 s3;
  uint64 s4;
  uint64 s5;
  uint64 s6;
  uint64 s7;
  uint64 s8;
  uint64 s9;
  uint64 s10;
  uint64 s11;
};

enum procstate { UNUSED, USED, SLEEPING, RUNNABLE, RUNNING, ZOMBIE };

struct proc {
  struct spinlock lock;
  enum procstate state;
  void *chan;
  int killed;
  int xstate;
  int pid;

  struct proc *parent;
  uint64 kstack;
  uint64 sz;
  uint64 base;
  pagetable_t pagetable;
  struct trapframe *trapframe;
  struct context context;
  char name[16];
  /* Lab 6：每进程文件描述符表；各项指向全局 struct file。 */
  struct file *ofile[NOFILE];
  /* Lab 6：当前工作目录持有一个内存 inode 引用。 */
  struct inode *cwd;

  int cpu_ticks;
  int last_slice_ticks;
  int tickets;
  int tickets_set;
  uint64 pass;
  int mlfq_level;
  int priority;
  int wait_ticks;
  /* LAB5：本进程实际分配并复制过的 COW 页数；原地恢复写权限不计数。 */
  uint64 cow_copies;
  /* LAB5：保证达到个性化复制预算时只打印一次降级告警。 */
  int cow_budget_warned;
};

struct cpu {
  struct proc *proc;
  struct context context;
  int noff;
  int intena;
};

extern struct cpu cpus[NCPU];
extern struct proc proc[NPROC];
extern uint ticks;

struct cpu *mycpu(void);
struct proc *myproc(void);
int cpuid(void);

void procinit(void);
void userinit(void);
void scheduler(void) __attribute__((noreturn));
void sched(void);
void yield(void);
void sleep(void *chan, struct spinlock *lk);
void wakeup(void *chan);
void clockintr(void);
void timerinit(void);
void procdump(void);

int proc_fork(void);
int proc_wait(uint64 status_addr);
int proc_exec(uint64 name_addr, uint64 argv_addr);
int proc_sbrk(int n);
void proc_exit(int status) __attribute__((noreturn));
int proc_kill(int pid);
int proc_pause(int n);
int proc_schedstat(int pid, int *cpu_ticks, int *last_slice_ticks);
int proc_settickets(int tickets);

void forkret(void) __attribute__((noreturn));
void swtch(struct context *old, struct context *new);

#endif
