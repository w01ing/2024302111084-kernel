#include "types.h"
#include "riscv.h"
#include "memlayout.h"
#include "course_sid.h"
#include "console.h"
#include "exec.h"
#include "proc.h"
#include "spinlock.h"
#include "trap.h"
#include "vm.h"
#include "defs.h"
#include "file.h"
#include "fs.h"
#include "elf.h"

#define USER_STACK_PAGE 0x40000UL
#define USER_STACK_TOP  (USER_STACK_PAGE + PGSIZE)
#define STRIDE_BIG 1000000UL
#define TIMER_INTERVAL 100000UL

extern void printf(const char *, ...);

struct cpu cpus[NCPU];
struct proc proc[NPROC];
uint ticks;

static struct proc *initproc;
static struct spinlock wait_lock;
static struct spinlock pid_lock;
static struct spinlock ticks_lock;
static int nextpid = 1;
static int rr_idx = -1;
static uint64 lottery_state;
static uint8 proc_stacks[NPROC][PGSIZE] __attribute__((aligned(PGSIZE)));

static int kexec(char *path, char **argv);

static void
memzero(void *ptr, uint64 n)
{
  uint8 *p = ptr;
  while (n--)
    *p++ = 0;
}

static int
same_name(const char *a, const char *b)
{
  for (int i = 0; i < 64; i++) {
    if (a[i] == '\0' || a[i] == '\n' || a[i] == '\r')
      return b[i] == '\0';
    if (a[i] != b[i])
      return 0;
  }
  return 0;
}

static void
set_name(struct proc *p, const char *name)
{
  int i = 0;
  while (i + 1 < (int)sizeof(p->name) && name[i] &&
         name[i] != '\n' && name[i] != '\r') {
    p->name[i] = name[i];
    i++;
  }
  p->name[i] = 0;

  if (!p->tickets_set && (LAB4_POLICY_ID == 5 || LAB4_POLICY_ID == 7)) {
    if (same_name(p->name, "hi"))
      p->tickets = 1;
    else if (same_name(p->name, "spin"))
      p->tickets = 2;
    else if (same_name(p->name, "sh"))
      p->tickets = 4;
  }
}

int
cpuid(void)
{
  return (int)r_tp();
}

struct cpu *
mycpu(void)
{
  int id = cpuid();
  if (id < 0 || id >= NCPU)
    panic("cpuid");
  return &cpus[id];
}

struct proc *
myproc(void)
{
  push_off();
  struct proc *p = mycpu()->proc;
  pop_off();
  return p;
}

static int
allocpid(void)
{
  acquire(&pid_lock);
  int pid = nextpid++;
  release(&pid_lock);
  return pid;
}

static uint64
minimum_pass_excluding(struct proc *skip)
{
  uint64 minimum = ~0UL;
  for (int i = 0; i < NPROC; i++) {
    struct proc *p = &proc[i];
    if (p == skip)
      continue;
    acquire(&p->lock);
    if ((p->state == RUNNABLE || p->state == RUNNING) && p->pass < minimum)
      minimum = p->pass;
    release(&p->lock);
  }
  return minimum == ~0UL ? 0 : minimum;
}

static void
freeproc(struct proc *p)
{
  // 只有 wait 回收或分配失败时调用；文件和 cwd 应已由 exit/回滚路径释放。
  if (p->pagetable)
    vm_free_user(p->pagetable, p->sz);
  if (p->trapframe)
    kfree(p->trapframe);
  p->pagetable = 0;
  p->trapframe = 0;
  p->sz = 0;
  p->base = 0;
  p->pid = 0;
  p->parent = 0;
  p->name[0] = 0;
  p->chan = 0;
  p->killed = 0;
  p->xstate = 0;
  p->cpu_ticks = 0;
  p->last_slice_ticks = 0;
  /* 进程槽回收后，下一位使用者必须从全新的 COW 预算状态开始。 */
  p->cow_copies = 0;
  p->cow_budget_warned = 0;
  // 清空 Lab 6 文件系统资源槽，防止复用 PCB 时继承陈旧指针。
  for (int i = 0; i < NOFILE; i++)
    p->ofile[i] = 0;
  p->cwd = 0;
  p->state = UNUSED;
}

// 从进程表中分配一个空闲进程槽位，做好运行前的内核态初始化。
// 成功返回时：p->state == USED，且 p->lock 仍被持有（调用方负责 release）。
// 失败返回 0（不持有任何锁）。
static struct proc *
allocproc(void)
{
  struct proc *p;

  // 线性扫描进程表，找第一个 state == UNUSED 的槽位。
  // 每个槽位在检查前先 acquire 自己的锁，避免和别的 CPU 同时抢同一个槽。
  for (p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state == UNUSED)
      goto found;          // 找到空闲槽：此时持有 p->lock，直接跳出去
    release(&p->lock);     // 不是空闲：释放锁，继续找下一个
  }
  return 0;                // 进程表满，分配失败

found:
  // 走到这里时 p->lock 已持有，且 state 是 UNUSED。
  // 先把它标记为 USED，防止其他 CPU 再抢到这个槽。
  p->state = USED;

  // 分配一个全局唯一的 pid（内部用 pid_lock 保护 nextpid）
  p->pid = allocpid();
  for (int i = 0; i < NOFILE; i++)
    p->ofile[i] = 0;
  p->cwd = 0;

  // 分配 trapframe 所在的一页：保存用户态寄存器、内核栈指针等，
  // trap 进入/返回时靠它保存/恢复现场
  p->trapframe = kalloc();
  if (!p->trapframe) {     // 内存不足：回滚已分配的资源
    freeproc(p);           // freeproc 会把 state 改回 UNUSED、释放已分配页
    release(&p->lock);
    return 0;
  }

  // 创建该进程的用户页表（vm_new_user 内部通常会映射 trampoline、
  // trapframe 等内核需要的页，并返回 satp 可用的根页表指针）
  p->pagetable = vm_new_user(p->trapframe);
  if (!p->pagetable) {     // 页表创建失败：同样回滚
    freeproc(p);
    release(&p->lock);
    return 0;
  }

  // ---- 初始化内核上下文（context）----
  // context 保存的是"内核态"的 callee-saved 寄存器，
  // 第一次被调度器 swtch 切进来时，就从这里恢复执行。
  memzero(&p->context, sizeof(p->context));
  p->context.ra = (uint64)forkret;         // 首次被调度时跳到 forkret（trap 返回用户态前的收尾）
  p->context.sp = p->kstack + PGSIZE;      // 内核栈顶：栈向下增长，从栈顶开始用

  // 彩票调度：每个进程初始彩票数 = 7 + (学号 % 13)，范围 [7, 19]，
  // 用 COURSE_SID 区分不同课程/学生，便于实验和复现
  p->tickets = 7 + COURSE_SID % 13;
  p->tickets_set = 0;                       // 标记"用户是否显式设置过 tickets"，0 表示还没设置

  // stride 调度用的 pass 值：取当前所有可运行进程中（排除自己）最小的 pass，
  // 保证新进程不会因为 pass 过大而长期得不到调度
  p->pass = minimum_pass_excluding(p);

  // MLFQ（多级反馈队列）初始状态：最高优先级队列 0、priority 0
  p->mlfq_level = 0;
  p->priority = 0;

  // 统计/调度辅助字段清零：
  p->wait_ticks = 0;        // 在就绪队列里等待的 tick 数（用于优先级提升/老化）
  p->cpu_ticks = 0;         // 累计占用 CPU 的 tick 数
  p->last_slice_ticks = 0;  // 上一个时间片用了多少 tick（MLFQ 降级判断用）
  p->cow_copies = 0;        // LAB5：本进程真正复制的 COW 页数
  p->cow_budget_warned = 0; // LAB5：尚未输出过预算告警

  // 注意：这里没有 release(&p->lock)！
  // 返回时仍持有锁，调用方（userinit / fork / exec 等）负责在
  // 设置完 state（如 RUNNABLE）后 release。
  return p;
}

void
procinit(void)
{
  initlock(&pid_lock, "pid");
  initlock(&wait_lock, "wait");
  initlock(&ticks_lock, "ticks");
  // 彩票调度状态用"读时间戳 ^ 学号"做随机种子。
  // 这里在单线程启动阶段执行，无竞争，普通写即可；此后由 lottery 相关逻辑更新。
  lottery_state = r_time() ^ COURSE_SID;

  // 遍历进程表，逐个初始化
  for (int i = 0; i < NPROC; i++) {
    // 每个进程一把自己的锁：保护 proc[i] 各字段（state、chan、kstack 等）
    // 注意：必须每把锁单独 init，不能靠 BSS 全零"碰巧"可用
    initlock(&proc[i].lock, "proc");

    // 初始状态为未使用，表示这个槽位可以分配给新进程
    proc[i].state = UNUSED;

    // 记录该进程的内核栈基址。发生 trap 时，硬件/汇编切换到这里，
    // 后续由 usertrapret / kernelvec 等使用
    proc[i].kstack = (uint64)&proc_stacks[i][0];
  }
}

void
userinit(void)
{
  // 从进程表里分配一个进程槽位（allocproc 内部会初始化
  // trapframe、pagetable、kstack 等，并把 state 设为 USED，
  // 最后仍持有 p->lock 返回，需要调用方自己 release）
  struct proc *p = allocproc();
  if (!p)
    panic("userinit allocproc");

  /* 首个进程在 forkret 中完成文件系统恢复，并从 fs.img 加载 /sh。 */
  p->sz = 0;
  p->base = 0;
  memzero(p->trapframe, sizeof(*p->trapframe));

  // 设置进程名字为 "sh"，方便 ps 等调试工具显示
  set_name(p, "sh");

  // 记录全局 initproc 指针（内核可据此找到第一个用户进程，
  initproc = p;

  // 把进程状态设为"可运行"，之后调度器（scheduler）就会把它调度到 CPU 上
  p->state = RUNNABLE;

  // 将该进程的用户页表安装为当前 CPU 的活动页表
  // 让后续 trap 返回用户态时能直接用上（或者只是建立一个全局映射关系）
  vm_set_user_pagetable(p->pagetable);

  // allocproc() 返回时持有 p->lock，这里必须释放，
  // 否则该进程永远不会被调度，且任何想访问它的代码都会阻塞
  release(&p->lock);
}

// 新进程第一次被调度器 swtch 进来时的落脚点。
// 它做两件事：① 释放调度器一直持有的 p->lock；
//             ② 调用 usertrapret() 走标准 trap 返回路径，sret 回到用户态。
// 之后这个函数不会再被进入（每个进程只走一次），
// 进程再次被调度时是从它上次 swtch 出去的地方恢复，而不是 forkret。
void
forkret(void)
{
  // first 是函数内静态变量，所有进程共享同一份。
  // 只有"第一个被调度到的进程"第一次进 forkret 时 first == 1；
  // 之后任何进程（包括这个进程再次被调度）进来时 first 都已是 0，直接跳过初始化。
  // 这保证 fsinit 等全局初始化在系统生命周期内只执行一次。
  static int first = 1;

  // 取得当前进程，并释放调度器在 swtch 前持有的 p->lock。
  // 不释放的话，后续任何需要这把锁的操作（比如 sleep/wakeup、等待磁盘中断）都会死锁。
  struct proc *p = myproc();
  release(&p->lock);

  if (first) {
    first = 0;
    intr_on();

#ifdef LAB6_SELFTEST
    bio_selftest();
#endif
    fsinit(ROOTDEV);

#ifdef LAB6_SELFTEST
    log_selftest();
#endif

    // 为初始进程建立根工作目录 "/"。
    // namei 会遍历根目录的目录项，同样依赖已初始化的文件系统。
    p->cwd = namei("/");
    if (!p->cwd)
      panic("forkret cwd");

    // 为初始进程建立 0/1/2 三个控制台文件描述符（stdin / stdout / stderr）。
    // 这里手工构造 struct file，而不走 sys_open：
    // 因为此时还没有用户态、没有系统调用路径，只能在内核里直接填。
    struct file *in = filealloc();
    struct file *out = filealloc();
    if (!in || !out)
      panic("forkret stdio");

    // fd 0：只读控制台。
    in->type = FD_DEVICE;   // 设备文件
    in->major = CONSOLE;    // 主设备号 = 控制台
    in->readable = 1;       // 可读
    in->writable = 0;       // 不可写
    in->ip = 0;             // 设备文件没有 inode

    // fd 1：只写控制台。
    out->type = FD_DEVICE;
    out->major = CONSOLE;
    out->readable = 0;
    out->writable = 1;
    out->ip = 0;

    // 挂到进程的打开文件表上。
    p->ofile[0] = in;
    p->ofile[1] = out;
    // fd 2（stderr）与 fd 1 指向同一个 file，用 filedup 增加引用计数。
    p->ofile[2] = filedup(out);

    // 文件系统与标准输入输出就绪后，按普通 ELF exec 路径启动 /sh。
    // kexec 是内核态直接 exec 的版本，不经过系统调用入口。
    // argv 以 NULL 结尾，kexec 内部会把它拷进新用户栈。
    char *argv[] = { "sh", 0 };
    if (kexec("/sh", argv) < 0)
      panic("forkret exec /sh");

    // 调试用：打印新进程的页表内容。
    // 正常发行版不会打印这个，Lab6 里保留下来方便观察 exec 后的地址空间。
    dump_pagetable(p->pagetable);
  }

  usertrapret();
}

static uint64
lottery_next(void)
{
  lottery_state = lottery_state * 6364136223846793005UL +
                  1442695040888963407UL;
  return lottery_state >> 16;
}

static struct proc *
pick_rr(void)
{
  for (int n = 1; n <= NPROC; n++) {
    int i = (rr_idx + n) % NPROC;
    struct proc *p = &proc[i];
    acquire(&p->lock);
    if (p->state == RUNNABLE) {
      rr_idx = i;
      return p;
    }
    release(&p->lock);
  }
  return 0;
}

static struct proc *
pick_mlfq(void)
{
  int levels = LAB4_POLICY_ID + 2;
  for (int level = 0; level < levels; level++) {
    for (int n = 1; n <= NPROC; n++) {
      int i = (rr_idx + n) % NPROC;
      struct proc *p = &proc[i];
      acquire(&p->lock);
      if (p->state == RUNNABLE && p->mlfq_level == level) {
        rr_idx = i;
        return p;
      }
      release(&p->lock);
    }
  }
  return 0;
}

static struct proc *
pick_lottery(void)
{
  uint64 total = 0;

  // ---- 第一遍：统计所有"可运行且有票"进程的总票数 ----
  // 只统计 state==RUNNABLE 且 tickets>0 的进程：
  //   - 非 RUNNABLE（USED/SLEEPING/ZOMBIE）不参与抽签
  //   - tickets==0 的进程相当于"放弃被调度"，不计入总票数
  for (int i = 0; i < NPROC; i++) {
    acquire(&proc[i].lock);
    if (proc[i].state == RUNNABLE && proc[i].tickets > 0)
      total += (uint64)proc[i].tickets;
    release(&proc[i].lock);
  }

  if (total == 0)
    return pick_rr();

  // ---- 抽签：在 [0, total) 里随机取一张票 ----
  // lottery_next() 返回伪随机数，% total 把它映射到总票数区间内。
  // winner 表示"第几张票中奖"，后面用它去各进程的票段里定位
  uint64 winner = lottery_next() % total;

  // ---- 第二遍：找出 winner 落在哪个进程的票段里 ----
  // 用 (rr_idx + n) % NPROC 从 rr_idx 的下一个开始遍历，
  // 让起点轮转，避免每次都从 0 开始导致低索引进程有微小偏置。
  for (int n = 1; n <= NPROC; n++) {
    int i = (rr_idx + n) % NPROC;
    struct proc *p = &proc[i];
    acquire(&p->lock);

    if (p->state == RUNNABLE && p->tickets > 0) {
      if (winner < (uint64)p->tickets) {
        rr_idx = i;              // 记住本次选中的位置，作为下次轮转起点
        return p;                // 返回时仍持有 p->lock，符合调度器约定
      }
      // 不在本进程区间：从 winner 中减去本进程的票数，继续找下一个
      winner -= (uint64)p->tickets;
    }
    release(&p->lock);
  }

  return pick_rr();
}
static struct proc *
pick_stride(void)
{
  struct proc *best = 0;
  int best_index = -1;
  uint64 best_pass = ~0UL;
  for (int n = 1; n <= NPROC; n++) {
    int i = (rr_idx + n) % NPROC;
    struct proc *p = &proc[i];
    acquire(&p->lock);
    if (p->state == RUNNABLE && p->pass < best_pass) {
      if (best)
        release(&best->lock);
      best = p;
      best_index = i;
      best_pass = p->pass;
    } else {
      release(&p->lock);
    }
  }
  if (best) {
    rr_idx = best_index;
    int tickets = best->tickets > 0 ? best->tickets : 1;
    best->pass += STRIDE_BIG / (uint64)tickets;
  }
  return best;
}

static struct proc *
pick_priority(void)
{
  struct proc *best = 0;
  int best_index = -1;
  int best_priority = -1;
  for (int n = 1; n <= NPROC; n++) {
    int i = (rr_idx + n) % NPROC;
    struct proc *p = &proc[i];
    acquire(&p->lock);
    int priority = p->priority;
    if (LAB4_POLICY_ID == 9)
      priority += p->wait_ticks / 8;
    if (p->state == RUNNABLE && priority > best_priority) {
      if (best)
        release(&best->lock);
      best = p;
      best_index = i;
      best_priority = priority;
    } else {
      release(&p->lock);
    }
  }
  if (best) {
    rr_idx = best_index;
    best->wait_ticks = 0;
  }
  return best;
}

static struct proc *
pick_next(void)
{
  if (LAB4_POLICY_ID <= 2)
    return pick_mlfq();
  if (LAB4_POLICY_ID <= 5)
    return pick_lottery();
  if (LAB4_POLICY_ID <= 7)
    return pick_stride();
  return pick_priority();
}

void
scheduler(void)
{
  struct cpu *c = mycpu();     // 取当前 CPU 的 cpu 结构体（每核一份，存 proc 指针和 context）
  c->proc = 0;                 // 初始化：当前没有进程在这个核上跑

  for (;;) {
    // ---- 开中断 ----
    intr_on();

    // ---- 按调度策略挑下一个可运行进程 ----
    struct proc *p = pick_next();
    if (!p) {
      // 没有可运行进程：执行 wfi（wait for interrupt）让 CPU 休眠省电，
      // 直到有中断（定时器/外部）到来才继续循环。
      // 不能在这里忙等空转，否则白耗 CPU。
      asm volatile("wfi");
      continue;
    }

    // ---- 准备切换到进程 p ----
    p->state = RUNNING;          // 状态改为"正在运行"（持有 p->lock，安全）
    p->last_slice_ticks = 0;     // 新时间片开始，清零"本片已用 tick"（MLFQ 降级判断用）
    c->proc = p;                 // 记录当前核正在跑哪个进程（mycpu()->proc 查询用）

    // 把这个进程的用户页表设为本核的活动页表。
    vm_set_user_pagetable(p->pagetable);

    swtch(&c->context, &p->context);

    // ---- 从进程切回调度器之后 ----
    c->proc = 0;                 // 当前核不再有运行中的进程
    vm_set_user_pagetable(0);    // 清除活动用户页表（回到内核页表或"无用户页表"状态）

    // 释放刚才那个进程的锁。
    release(&p->lock);
  }
}

void
sched(void)
{
  struct proc *p = myproc();
  struct cpu *c = mycpu();

  // ---- 四个前置条件断言，任何一条不满足都是内核 bug ----

  // ① 必须持有 p->lock：保护 state/chan/context 的修改不被其他核并发干扰
  if (!holding(&p->lock))
    panic("sched p->lock");

  // ② noff == 1：表示只持有一把锁（p->lock）且只关了一层中断。
  //    - 如果 noff > 1，说明还持有别的锁；在持有多把锁的情况下让出 CPU，
  //      那些锁会被"锁住"直到进程再次被调度，可能造成死锁/长延迟；
  //    - 如果 noff == 0，说明没关中断，切出去后可能被中断打断导致状态不一致。
  //    xv6 要求 sched 时只持有 p->lock 这一把锁。
  if (c->noff != 1)
    panic("sched locks");

  // ③ state 不能还是 RUNNING：调用方（sleep/yield/exit）必须先把
  //    state 改成 SLEEPING / RUNNABLE / ZOMBIE，否则调度器会误以为
  //    这个进程还在跑，可能又把它调度出去，造成"两个 CPU 同时跑同一进程"。
  if (p->state == RUNNING)
    panic("sched running");

  // ④ 中断必须关着：如果开着中断就切出去，
  //    可能在 swtch 恢复调度器现场的过程中被中断打断，
  //    此时栈/寄存器处于"半切换"状态，极易崩溃。
  if (intr_get())
    panic("sched interruptible");

  // ---- 保存/恢复中断使能状态，然后切换 ----
  int intena = c->intena;

  // 核心：保存当前进程内核现场到 p->context，
  // 恢复调度器现场 c->context，跳回 scheduler() 里 swtch 的下一句。
  // 等本进程将来再次被调度，会从这里"返回"（swtch 另一侧执行）。
  swtch(&p->context, &c->context);

  // ---- 再次被调度、切回来之后才执行到这里 ----
  c->intena = intena;
}

void
yield(void)
{
  struct proc *p = myproc();
  acquire(&p->lock);
  p->state = RUNNABLE;
  sched();
  release(&p->lock);
}

void
sleep(void *chan, struct spinlock *lk)
{
  struct proc *p = myproc();

  // 防御性检查：没有当前进程或没传锁，属于内核 bug
  if (!p || !lk)
    panic("sleep");

  // ---- 关键顺序：先 acquire(p->lock)，再 release(lk) ----
  acquire(&p->lock);
  release(lk);

  // 记录在哪个通道上睡，供 wakeup 匹配
  p->chan = chan;

  // 标记为 SLEEPING：调度器从此不会再挑它，直到有人把它改回 RUNNABLE
  p->state = SLEEPING;

  // ---- 彩票调度的补偿 ----
  // 策略 4 下，进程睡眠时给它"加票"（上限 32），
  // 目的是补偿 I/O 密集/频繁睡眠的进程，避免它们票数被 CPU 密集进程越拉越远，
  // 从而在彩票调度里获得更公平的 CPU 份额。
  if (LAB4_POLICY_ID == 4 && p->tickets < 32)
    p->tickets++;

  // ---- 让出 CPU ----
  sched();

  // ---- 被唤醒后从这里继续 ----
  // 清理通道记录：已经不在睡眠了
  p->chan = 0;

  // 释放 p->lock：睡眠期间一直持有它（保护 state/chan），现在可以放了
  release(&p->lock);

  // 重新拿回调用者传进来的 lk，保持"返回时持有 lk"的约定，
  // 让调用者能在锁保护下重新检查睡眠条件（经典 while 循环模式）
  acquire(lk);
}

void
wakeup(void *chan)
{
  struct proc *current = myproc();
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    if (p == current)
      continue;
    acquire(&p->lock);
    if (p->state == SLEEPING && p->chan == chan) {
      p->state = RUNNABLE;
      if (LAB4_POLICY_ID == 6 || LAB4_POLICY_ID == 7)
        p->pass = minimum_pass_excluding(p);
    }
    release(&p->lock);
  }
}

int
proc_fork(void)
{
  // 获取当前（父）进程
  struct proc *p = myproc();

  // 分配一个新的进程结构体（子进程），失败则返回 -1
  struct proc *np = allocproc();
  if (!np)
    return -1;

  /*
   * LAB5：np 已经拥有空页表框架；vm_copy 只复制用户态的叶子页映射，
   * 让父子进程指向同一批物理页，并把原来的可写页改成只读的 COW 页。
   * 此处不逐页复制数据，真正的复制推迟到写时发生。
   */
  if (vm_copy(np->pagetable, p->pagetable, p->sz) < 0) {
    /* vm_copy 失败时已经销毁了子进程页表，这里置零避免 freeproc 二次释放。 */
    np->pagetable = 0;
    freeproc(np);          // 释放子进程结构体
    release(&np->lock);    // 释放子进程锁
    return -1;
  }

  // 复制用户地址空间大小和基址（lab 相关字段）
  np->sz = p->sz;
  np->base = p->base;

  /* 复制父进程的用户寄存器现场；子进程 fork 返回 0，父进程得到子 pid。 */
  *np->trapframe = *p->trapframe;   // 整份拷贝 trapframe（寄存器等）
  np->trapframe->a0 = 0;            // a0 为返回值寄存器，子进程返回 0

  // 继承父进程的调度相关属性：彩票数、是否手动设置、优先级
  np->tickets = p->tickets;
  np->tickets_set = p->tickets_set;
  np->priority = p->priority;

  // MLFQ 调度：子进程从最高优先级（level 0）开始
  np->mlfq_level = 0;
  // 初始化子进程的 pass 值（步幅调度，取当前最小 pass 作起点）
  np->pass = minimum_pass_excluding(np);

  // 复制进程名（逐字节拷贝，长度为 name 数组大小）
  for (int i = 0; i < (int)sizeof(np->name); i++)
    np->name[i] = p->name[i];

  for (int i = 0; i < NOFILE; i++)
    if (p->ofile[i])
      // fork 后父子共享 struct file，因而共享其当前文件偏移。
      np->ofile[i] = filedup(p->ofile[i]);
  if (p->cwd)
    // cwd 仅增加内存 inode 引用，不增加目录硬链接数。
    np->cwd = idup(p->cwd);

  // 保存子进程 pid，稍后作为 fork 的返回值交给父进程
  int pid = np->pid;

  // 在 wait_lock 保护下设置父子关系，避免与 wait/exit 并发竞争
  acquire(&wait_lock);
  np->parent = p;
  release(&wait_lock);

  // 将子进程状态设为可运行，等待调度器调度
  np->state = RUNNABLE;

  // 释放子进程锁（allocproc 时加锁）
  release(&np->lock);

  // 返回子进程 pid 给父进程
  return pid;
}

int
proc_wait(uint64 status_addr)
{
  struct proc *parent = myproc();
  acquire(&wait_lock);
  for (;;) {
    int have_children = 0;
    for (struct proc *p = proc; p < &proc[NPROC]; p++) {
      if (p->parent != parent)
        continue;
      acquire(&p->lock);
      have_children = 1;
      if (p->state == ZOMBIE) {
        int pid = p->pid;
        int status = p->xstate;
        if (status_addr && copyout(status_addr, &status, sizeof(status)) < 0) {
          release(&p->lock);
          release(&wait_lock);
          return -1;
        }
        freeproc(p);
        release(&p->lock);
        release(&wait_lock);
        return pid;
      }
      release(&p->lock);
    }
    if (!have_children || parent->killed) {
      release(&wait_lock);
      return -1;
    }
    sleep(parent, &wait_lock);
  }
}

void
proc_exit(int status)
{
  struct proc *p = myproc();
  if (p == initproc)
    panic("init exiting");

  // 先逐一关闭 fd；最后引用的 fileclose 可能触发 inode 延迟回收事务。
  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd]) {
      struct file *f = p->ofile[fd];
      p->ofile[fd] = 0;
      fileclose(f);
    }
  }
  // cwd 也是一个 inode 引用，必须在 WAL 事务内交给 iput 释放。
  begin_op();
  if (p->cwd) {
    iput(p->cwd);
    p->cwd = 0;
  }
  end_op();

  acquire(&wait_lock);
  for (struct proc *child = proc; child < &proc[NPROC]; child++) {
    if (child->parent == p) {
      child->parent = initproc;
      wakeup(initproc);
    }
  }
  wakeup(p->parent);
  acquire(&p->lock);
  p->xstate = status;
  p->state = ZOMBIE;
  release(&wait_lock);
  sched();
  panic("zombie exit");
}


static int
elf_perm(uint flags)
{
  // ELF 段权限逐位转换为用户叶子 PTE 权限，保留代码/数据隔离。
  int perm = PTE_U;
  if (flags & ELF_PROG_FLAG_READ)
    perm |= PTE_R;
  if (flags & ELF_PROG_FLAG_WRITE)
    perm |= PTE_W;
  if (flags & ELF_PROG_FLAG_EXEC)
    perm |= PTE_X;
  return perm;
}

static int
load_elf_segment(pagetable_t pt, struct inode *ip, struct proghdr *ph,
                 uint64 *sizep)
{
  uint64 end = ph->vaddr + ph->memsz;
  uint64 file_end = ph->off + ph->filesz;
  int perm = elf_perm(ph->flags);

  // 校验长度、加法回绕、页对齐、用户上界以及至少一种访问权限。
  if (ph->memsz < ph->filesz || end < ph->vaddr ||
      file_end < ph->off || (ph->vaddr % PGSIZE) != 0 ||
      end > USER_STACK_PAGE - (uint64)LAB3_GUARD_PAGES * PGSIZE ||
      !(perm & (PTE_R | PTE_W | PTE_X)))
    return -1;

  // 先为 memsz 覆盖范围建立清零页；filesz 之外天然成为 .bss。
  for (uint64 va = ph->vaddr; va < PGROUNDUP(end); va += PGSIZE) {
    pte_t *pte = walk(pt, va, 0);
    if (!pte || !(*pte & PTE_V)) {
      uint64 pa = (uint64)kalloc();
      if (!pa)
        return -1;
      if (vm_map(pt, va, PGSIZE, pa, perm) < 0) {
        kfree((void *)pa);
        return -1;
      }
    } else {
      // 两个 ELF 段可能共享边界页，此时合并权限而不重复分配物理页。
      uint64 pa = PTE2PA(*pte);
      uint64 merged = PTE_FLAGS(*pte) | perm | PTE_A;
      if (merged & PTE_W)
        merged |= PTE_D;
      *pte = PA2PTE(pa) | merged | PTE_V;
    }
    if (va + PGSIZE > *sizep)
      *sizep = va + PGSIZE;
  }

  // 再从 inode 分块读入文件有效内容，跨页时重新查询目标 PTE。
  uint64 copied = 0;
  while (copied < ph->filesz) {
    uint64 va = ph->vaddr + copied;
    pte_t *pte = walk(pt, va, 0);
    if (!pte || !(*pte & PTE_V))
      return -1;
    uint64 offset = va & (PGSIZE - 1);
    uint64 n = PGSIZE - offset;
    if (n > ph->filesz - copied)
      n = ph->filesz - copied;
    if (readi(ip, 0, PTE2PA(*pte) + offset,
              (uint)(ph->off + copied), (uint)n) != (int)n)
      return -1;
    copied += n;
  }
  return 0;
}

static int
kexec(char *path, char **argv)
{
  struct proc *p = myproc();
  struct inode *ip = 0;       // path 对应的 ELF 文件 inode。
  struct elfhdr elf;          // ELF 总头，描述入口地址和程序头表。
  struct proghdr ph;          // 循环读取时暂存一个 ELF 程序段描述。
  pagetable_t newpt = 0;      // 旁路构造的新用户页表，成功前不替换 p->pagetable。
  struct trapframe newtf;     // 旁路构造的新用户寄存器现场。
  uint64 newsz = 0;           // 新 ELF 各可加载段覆盖到的最高用户地址。
  uint64 ustack[MAXARG + 1];  // argv[i] 在新用户栈中的虚拟地址，末尾留 NULL。
  int argc = 0;               // 已装入的新程序参数个数。
  int inode_locked = 0;       // bad 路径判断 ip 是否还持有睡眠锁。
  int in_op = 0;              // bad 路径判断是否需要与 begin_op 配对。

  // 文件查找、读取及 iput 可能涉及磁盘，统一放入文件系统事务边界。
  begin_op();
  in_op = 1;

  // 逐级解析路径，得到 ELF 文件的内存 inode 引用；此时尚未持 inode 锁。
  if ((ip = namei(path)) == 0)
    goto bad;

  // 锁住 inode；若 ip->valid==0，ilock 还会从磁盘延迟装入 dinode 内容。
  ilock(ip);
  inode_locked = 1;

  // 文件头和程序头表必须完整、数量受限且偏移计算不回绕。
  // readi 的 user_dst=0 表示目标 &elf 是内核地址，直接拷入内核栈变量。
  if (readi(ip, 0, (uint64)&elf, 0, sizeof(elf)) != sizeof(elf) ||
      elf.magic != ELF_MAGIC || elf.phnum > 64 ||
      elf.phoff + (uint64)elf.phnum * sizeof(ph) < elf.phoff)
    goto bad;

  // 只创建新地址空间框架；旧 p->pagetable 仍是当前进程的正式页表。
  newpt = vm_new_user(p->trapframe);
  if (!newpt)
    goto bad;

  // 新现场从全零开始，防止旧程序寄存器值泄漏到新程序。
  memzero(&newtf, sizeof(newtf));

  // ELF 程序头表逐项描述代码段、数据段等；只装载 PT_LOAD 段。
  for (int i = 0; i < elf.phnum; i++) {
    // 程序头 i 在 ELF 文件中的字节偏移。
    uint64 off = elf.phoff + (uint64)i * sizeof(ph);
    if (readi(ip, 0, (uint64)&ph, (uint)off, sizeof(ph)) != sizeof(ph))
      goto bad;
    if (ph.type != ELF_PROG_LOAD)
      continue;

    // 为 memsz 分配清零页、按 ELF flags 设置 R/W/X，再把 filesz 内容
    // 从 inode 复制到对应用户页；filesz..memsz 的零区自然成为 .bss。
    if (load_elf_segment(newpt, ip, &ph, &newsz) < 0)
      goto bad;
  }

  // sret 的第一条用户指令必须落在有效、用户可访问且可执行的叶子页。
  pte_t *entry = walk(newpt, elf.entry, 0);
  if (!entry || !(*entry & PTE_V) || !(*entry & PTE_U) ||
      !(*entry & PTE_X))
    goto bad;

  // ELF 文件读取结束后尽早释放 inode 和日志事务，再构造用户参数栈。
  // iunlockput = iunlock + iput；随后把 ip 清零，避免 bad 路径重复释放。
  iunlockput(ip);
  ip = 0;
  inode_locked = 0;
  end_op();
  in_op = 0;

  // 固定用户栈位于 USER_STACK_PAGE；其下一页为空洞，形成保护页。
  // stack_pa 在映射成功后归 newpt 所有，失败时则由当前分支直接释放。
  uint64 stack_pa = (uint64)kalloc();
  if (!stack_pa || vm_map(newpt, USER_STACK_PAGE, PGSIZE, stack_pa,
                          PTE_U | PTE_R | PTE_W) < 0) {
    if (stack_pa)
      kfree((void *)stack_pa);
    goto bad;
  }

  // 栈从 USER_STACK_TOP 向低地址增长；先逐个放参数字符串。
  uint64 sp = USER_STACK_TOP;
  for (argc = 0; argv[argc]; argc++) {
    // argv 必须在 MAXARG 内以 NULL 结束，防止无限扫描和栈数组越界。
    if (argc >= MAXARG)
      goto bad;
    uint64 len = strlen(argv[argc]) + 1;
    // 连当前字符串都放不下时直接失败，不允许越过用户栈底。
    if (len > sp - USER_STACK_PAGE)
      goto bad;
    // 字符串从高地址向下压栈，每次保持 RISC-V ABI 的 16 字节对齐。
    sp = (sp - len) & ~0xfUL;
    if (sp < USER_STACK_PAGE ||
        copyout_pt(newpt, sp, argv[argc], len) < 0)
      goto bad;
    // 记录该字符串在新地址空间里的用户虚拟地址，稍后组成 argv[]。
    ustack[argc] = sp;
  }
  // argv 末尾必须有 NULL 哨兵，随后整体复制指针数组。
  ustack[argc] = 0;
  uint64 argv_size = (uint64)(argc + 1) * sizeof(uint64);
  if (argv_size > sp - USER_STACK_PAGE)
    goto bad;
  sp = (sp - argv_size) & ~0xfUL;
  if (sp < USER_STACK_PAGE ||
      copyout_pt(newpt, sp, ustack, argv_size) < 0)
    goto bad;

  // 构造 sret 后新程序能看到的最小用户现场：
  //   epc = ELF入口；sp = 新栈顶；a0/a1 = main(argc, argv) 参数。
  newtf.epc = elf.entry;
  newtf.sp = sp;
  newtf.a0 = argc;
  newtf.a1 = sp;

  // 唯一提交点：先保存旧对象，再切换 PCB/现场，最后释放旧地址空间。
  pagetable_t oldpt = p->pagetable;
  uint64 oldsz = p->sz;
  p->pagetable = newpt;
  p->sz = newsz;
  p->base = newsz;
  *p->trapframe = newtf;
  set_name(p, path);

  // 让本核记录新的活动用户页表，随后旧页表才可以安全销毁。
  vm_set_user_pagetable(newpt);
  vm_free_user(oldpt, oldsz);
  return argc;

bad:
  // 按资源所属层逆序回滚；所有标志位用于避免重复解锁或结束事务。
  if (ip) {
    // namei 成功但 ilock 尚未完成时只 iput；已经锁住时必须先解锁。
    if (inode_locked)
      iunlockput(ip);
    else
      iput(ip);
  }
  // begin_op 成功后，无论后续在哪里失败都必须保证恰好一次 end_op。
  if (in_op)
    end_op();
  // newpt 从未提交给 p，因此失败时只需释放这张临时页表及其物理页。
  if (newpt)
    vm_free_user(newpt, newsz);
  return -1;
}

int
proc_exec(uint64 name_addr, uint64 argv_addr)
{
  char path[MAXPATH];
  char *arg_page = 0;
  char *argv[MAXARG + 1];
  uint64 used = 0;
  int argc;

  /*
   * 必须在旧用户页表仍有效时，把 path、argv[] 和每个字符串复制为
   * 内核快照；若只保存用户指针，kexec 切页表后地址含义会改变。
   */
  if (copyinstr(path, name_addr, sizeof(path)) < 0)
    return -1;
  arg_page = kalloc();
  if (!arg_page)
    return -1;

  for (argc = 0; argc < MAXARG; argc++) {
    // 对指针数组下标计算做回绕检查，并逐项安全读取旧用户地址空间。
    uint64 slot = argv_addr + (uint64)argc * sizeof(uint64);
    uint64 uarg;
    if (slot < argv_addr || copyin(&uarg, slot, sizeof(uarg)) < 0)
      goto bad_args2;
    if (uarg == 0)
      break;
    if (used >= PGSIZE ||
        copyinstr(arg_page + used, uarg, PGSIZE - used) < 0)
      goto bad_args2;
    argv[argc] = arg_page + used;
    used += strlen(argv[argc]) + 1;
  }
  if (argc == MAXARG)
    goto bad_args2;
  argv[argc] = 0;

  int result = kexec(path, argv);
  kfree(arg_page);
  return result;

bad_args2:
  kfree(arg_page);
  return -1;
}

int
proc_sbrk(int n)
{
  struct proc *p = myproc();
  uint64 old = p->sz;
  if (n < 0) {
    uint64 amount = (uint64)(-(long)n);
    if (amount > old || old - amount < PGSIZE)
      return -1;
    uint64 new_size = old - amount;
    vm_unmap(p->pagetable, PGROUNDUP(new_size),
             (PGROUNDUP(old) - PGROUNDUP(new_size)) / PGSIZE, 1);
    p->sz = new_size;
    return (int)old;
  }
  uint64 new_size = old + (uint64)n;
  if (new_size < old || new_size > USER_STACK_PAGE - PGSIZE)
    return -1;
  uint64 va;
  for (va = PGROUNDUP(old); va < PGROUNDUP(new_size); va += PGSIZE) {
    uint64 pa = (uint64)kalloc();
    if (!pa || vm_map(p->pagetable, va, PGSIZE, pa,
                      PTE_U | PTE_R | PTE_W) < 0) {
      if (pa)
        kfree((void *)pa);
      vm_unmap(p->pagetable, PGROUNDUP(old),
               (va - PGROUNDUP(old)) / PGSIZE, 1);
      return -1;
    }
  }
  p->sz = new_size;
  return (int)old;
}

int
proc_kill(int pid)
{
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == pid && p->state != UNUSED && p->state != ZOMBIE) {
      p->killed = 1;
      if (p->state == SLEEPING)
        p->state = RUNNABLE;
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

int
proc_pause(int n)
{
  if (n < 0)
    return -1;
  acquire(&ticks_lock);
  uint start = ticks;
  while (ticks - start < (uint)n) {
    if (myproc()->killed) {
      release(&ticks_lock);
      return -1;
    }
    sleep(&ticks, &ticks_lock);
  }
  release(&ticks_lock);
  return 0;
}

int
proc_schedstat(int pid, int *cpu_ticks, int *last_slice_ticks)
{
  struct proc *self = myproc();
  int wanted = pid == -1 ? self->pid : pid;
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->pid == wanted && p->state != UNUSED && p->state != ZOMBIE) {
      *cpu_ticks = p->cpu_ticks;
      *last_slice_ticks = p->last_slice_ticks;
      release(&p->lock);
      return 0;
    }
    release(&p->lock);
  }
  return -1;
}

int
proc_settickets(int tickets_value)
{
  if (tickets_value < 1)
    return -1;
  struct proc *p = myproc();
  acquire(&p->lock);
  p->tickets = tickets_value;
  p->tickets_set = 1;
  p->priority = tickets_value;
  if (LAB4_POLICY_ID == 6 || LAB4_POLICY_ID == 7)
    p->pass = minimum_pass_excluding(p);
  release(&p->lock);
  return 0;
}


void
clockintr(void)
{
  // ---- ① 重新上发条 ----
  w_stimecmp(r_time() + TIMER_INTERVAL);

  // ---- ② 加锁保护 ticks 和相关操作 ----
  acquire(&ticks_lock);

  ticks++;              // 全局时钟 tick 加一（所有进程共享）
  wakeup(&ticks);       // 唤醒所有 chan == &ticks 的睡眠进程
                        // 典型用途：nanosleep/sleep(n) 的实现基于 ticks 变化

  // ---- ③ LAB4 策略 9：统计就绪进程的等待时间（用于老化）----
  if (LAB4_POLICY_ID == 9) {
    struct proc *current = myproc();
    for (struct proc *p = proc; p < &proc[NPROC]; p++) {
      if (p == current)          // 跳过自己：自己正在 CPU 上跑，不算"等待中"
        continue;
      acquire(&p->lock);         // 逐个进程加锁：state/wait_ticks 是共享可变字段
      if (p->state == RUNNABLE)  // 只统计就绪队列里的进程
        p->wait_ticks++;         // 每 tick 累加一次等待时间
      release(&p->lock);
    }
  }

  release(&ticks_lock);
}

void
timerinit(void)
{
  w_stimecmp(r_time() + TIMER_INTERVAL);

  w_sie(r_sie() | SIE_STIE);
}

void
procdump(void)
{
  static const char *states[] = {
    "unused", "used", "sleep", "runble", "run", "zombie"
  };
  printf("\nPID STATE CPU SLICE TICKETS NAME\n");
  for (struct proc *p = proc; p < &proc[NPROC]; p++) {
    acquire(&p->lock);
    if (p->state != UNUSED)
      printf("%d %s %d %d %d %s\n", p->pid, states[p->state],
             p->cpu_ticks, p->last_slice_ticks, p->tickets, p->name);
    release(&p->lock);
  }
}

pagetable_t
stage4_current_pagetable(void)
{
  struct proc *p = myproc();
  return p ? p->pagetable : 0;
}
