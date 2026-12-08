// sleeplock.c —— 睡眠锁框架（lab6 阶段一参考脚手架）
//
// 睡眠锁与自旋锁的区别：
//   - 自旋锁（spinlock）关中断忙等，持有期间严禁调用 sleep()/yield() 或等待磁盘中断；
//   - 睡眠锁（sleeplock）内部用一把自旋锁 lk->lk 保护自身的 locked 与 pid 字段：
//     获取睡眠锁时若发现 lk->locked != 0，调用 sleep(lk, &lk->lk) 释放内部自旋锁并休眠让出 CPU；
//     获得睡眠锁后立即释放内部自旋锁 lk->lk，使调用者能够在开中断状态下安全执行磁盘 I/O。
#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"
#include "sleeplock.h"

void
initsleeplock(struct sleeplock *lk, char *name)
{
  initlock(&lk->lk, "sleep lock");
  lk->name = name;
  lk->locked = 0;
  lk->pid = 0;
}

void
acquiresleep(struct sleeplock *lk)
{
  // TODO(lab6-stage1):
  // 1. 获取内部自旋锁 &lk->lk；
  // 2. 用 while 循环检查 lk->locked：若已被占用，调用 sleep(lk, &lk->lk) 休眠等待；
  // 3. 将 lk->locked 置 1，记录 lk->pid = myproc()->pid；
  // 4. 释放内部自旋锁 &lk->lk。
  (void)lk;
  panic("TODO(lab6): acquiresleep");
}

void
releasesleep(struct sleeplock *lk)
{
  // TODO(lab6-stage1):
  // 1. 获取内部自旋锁 &lk->lk；
  // 2. 清零 lk->locked 与 lk->pid；
  // 3. 调用 wakeup(lk) 唤醒等待该睡眠锁的进程；
  // 4. 释放内部自旋锁 &lk->lk。
  (void)lk;
  panic("TODO(lab6): releasesleep");
}

int
holdingsleep(struct sleeplock *lk)
{
  int r;

  acquire(&lk->lk);
  r = lk->locked && (lk->pid == myproc()->pid);
  release(&lk->lk);
  return r;
}
