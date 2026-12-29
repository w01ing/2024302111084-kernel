// 用户态桩与内核分发表共同遵守的系统调用号。
#define SYS_fork        1
#define SYS_exit        2
#define SYS_wait        3
#define SYS_pipe        4
#define SYS_read        5
#define SYS_kill        6
#define SYS_exec        7
#define SYS_fstat       8
#define SYS_chdir       9
#define SYS_dup        10
#define SYS_getpid     11
#define SYS_sbrk       12
#define SYS_pause      13
#define SYS_uptime     14
#define SYS_open       15
#define SYS_write      16
#define SYS_mknod      17
#define SYS_unlink     18
#define SYS_link       19
#define SYS_mkdir      20
#define SYS_close      21
#define SYS_sync       22
#define SYS_schedstat  23
#define SYS_time_rdtime 24
#define SYS_setickets  25
#define SYS_pmc        26
#define SYS_crash_at   27 // Lab 6：受控断电阶段 0..5

#ifndef __ASSEMBLER__
struct trapframe;
long syscall_dispatch(struct trapframe *);
#endif
