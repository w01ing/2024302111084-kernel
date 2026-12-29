#include "types.h"
#include "riscv.h"
#include "trap.h"
#include "syscall.h"
#include "proc.h"
#include "vm.h"
#include "defs.h"

/* Lab 6 文件系统系统调用在 sysfile.c 实现，这里只声明并统一分发。 */
uint64 sys_dup(void);
uint64 sys_read(void);
uint64 sys_write(void);
uint64 sys_close(void);
uint64 sys_fstat(void);
uint64 sys_link(void);
uint64 sys_unlink(void);
uint64 sys_open(void);
uint64 sys_mkdir(void);
uint64 sys_mknod(void);
uint64 sys_chdir(void);
uint64 sys_crash_at(void);

static struct trapframe *
current_tf(void)
{
  // 参数帮助函数统一从当前进程 trapframe 读取 RISC-V a0..a5。
  struct proc *p = myproc();
  return p ? p->trapframe : 0;
}

uint64
argaddr(int n)
{
  struct trapframe *tf = current_tf();
  if (!tf)
    return 0;
  switch (n) {
  case 0: return tf->a0;
  case 1: return tf->a1;
  case 2: return tf->a2;
  case 3: return tf->a3;
  case 4: return tf->a4;
  case 5: return tf->a5;
  default: return 0;
  }
}

int
argint(int n)
{
  return (int)argaddr(n);
}

int
argstr(int n, char *buf, int max)
{
  // 用户字符串必须经 copyinstr 逐页验证并保证在 max 内遇到 NUL。
  if (max <= 0)
    return -1;
  return copyinstr(buf, argaddr(n), max);
}

static long
sys_schedstat(void)
{
  int cpu_ticks, last_slice_ticks;
  int pid = argint(0);
  uint64 cpu_addr = argaddr(1);
  uint64 slice_addr = argaddr(2);
  if (!cpu_addr || !slice_addr ||
      proc_schedstat(pid, &cpu_ticks, &last_slice_ticks) < 0)
    return -1;
  if (copyout_pt(myproc()->pagetable, cpu_addr, &cpu_ticks,
                 sizeof(cpu_ticks)) < 0 ||
      copyout_pt(myproc()->pagetable, slice_addr, &last_slice_ticks,
                 sizeof(last_slice_ticks)) < 0)
    return -1;
  return 0;
}

static long
sys_pmc(void)
{
  int which = argint(0);
  if (which == 0)
    return (long)kcow_copy_count();
  if (which == 1)
    return (long)kshared_count();
  return -1;
}

long
syscall_dispatch(struct trapframe *tf)
{
  // a7 保存系统调用号，返回值由 usertrap 写回 trapframe->a0。
  switch (tf->a7) {
  case SYS_fork: return proc_fork();
  case SYS_exit: proc_exit(argint(0));
  case SYS_wait: return proc_wait(argaddr(0));
  case SYS_read: return sys_read();
  case SYS_kill: return proc_kill(argint(0));
  case SYS_exec: return proc_exec(argaddr(0), argaddr(1));
  case SYS_fstat: return sys_fstat();
  case SYS_chdir: return sys_chdir();
  case SYS_dup: return sys_dup();
  case SYS_getpid: return myproc()->pid;
  case SYS_sbrk: return proc_sbrk(argint(0));
  case SYS_pause: return proc_pause(argint(0));
  case SYS_uptime: return ticks;
  case SYS_open: return sys_open();
  case SYS_write: return sys_write();
  case SYS_mknod: return sys_mknod();
  case SYS_unlink: return sys_unlink();
  case SYS_link: return sys_link();
  case SYS_mkdir: return sys_mkdir();
  case SYS_close: return sys_close();
  case SYS_sync: return 0;
  case SYS_schedstat: return sys_schedstat();
  case SYS_time_rdtime: return (long)r_time();
  case SYS_setickets: return proc_settickets(argint(0));
  case SYS_pmc: return sys_pmc();
  case SYS_crash_at: return sys_crash_at();
  default: return -1;
  }
}
