#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "fs.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "file.h"
#include "stat.h"
#include "proc.h"
#include "course_sid.h"

#define LOG_PIN_CAP   ((LAB6_BUF_SLOTS - 3 < LAB6_LOG_BLOCKS) ? (LAB6_BUF_SLOTS - 3) : LAB6_LOG_BLOCKS)
#define OP_MAX_BLOCKS ((LOG_PIN_CAP < MAXOPBLOCKS) ? LOG_PIN_CAP : MAXOPBLOCKS)

struct devsw devsw[NDEV];

struct {
  struct spinlock lock;
  struct file file[NFILE];
} ftable;

static int
console_dev_read(int user_dst, uint64 dst, int n)
{
  // 业务控制台锁不跨 copyout；先读到短内核缓冲，再安全复制到用户页表。
  char buf[128];
  int done = 0;
  (void)user_dst;
  while (done < n) {
    int want = n - done;
    if (want > (int)sizeof(buf))
      want = sizeof(buf);
    int r = console_read(buf, want);
    if (r <= 0)
      return done ? done : r;
    if (copyout_pt(myproc()->pagetable, dst + done, buf, r) < 0)
      return -1;
    done += r;
    if (r < want || buf[r - 1] == '\n')
      break;
  }
  return done;
}

static int
console_dev_write(int user_src, uint64 src, int n)
{
  // 分段 copyin 防止直接解引用用户指针，也限制单次内核栈占用。
  char buf[128];
  int done = 0;
  (void)user_src;
  while (done < n) {
    int want = n - done;
    if (want > (int)sizeof(buf))
      want = sizeof(buf);
    if (copyin(buf, src + done, want) < 0)
      return -1;
    if (console_write_raw(buf, want) != want)
      return -1;
    done += want;
  }
  return done;
}

void
fileinit(void)
{
  initlock(&ftable.lock, "ftable");
  devsw[CONSOLE].read = console_dev_read;
  devsw[CONSOLE].write = console_dev_write;
}

// 在全局打开文件表中分配一个空闲槽位（ref = 1）。
struct file *
filealloc(void)
{
  struct file *f;

  acquire(&ftable.lock);
  for (f = ftable.file; f < ftable.file + NFILE; f++) {
    if (f->ref == 0) {
      f->ref = 1;
      release(&ftable.lock);
      return f;
    }
  }
  release(&ftable.lock);
  return 0;
}

// 递增文件结构体 f 的引用计数。
struct file *
filedup(struct file *f)
{
  acquire(&ftable.lock);
  if (f->ref < 1)
    panic("filedup");
  f->ref++;
  release(&ftable.lock);
  return f;
}

// 关闭文件 f（递减引用计数，归零时在事务内调用 iput 释放底层 inode）。
void
fileclose(struct file *f)
{
  struct file ff;

  acquire(&ftable.lock);
  if (f->ref < 1)
    panic("fileclose");
  if (--f->ref > 0) {
    release(&ftable.lock);
    return;
  }
  // 锁内摘除全局槽位，锁外再执行可能睡眠的 inode 日志事务。
  ff = *f;
  f->ref = 0;
  f->type = FD_NONE;
  release(&ftable.lock);

  if (ff.type == FD_INODE || (ff.type == FD_DEVICE && ff.ip != 0)) {
    begin_op();
    iput(ff.ip);
    end_op();
  }
}

// 获取文件 f 的元数据并拷出至用户态虚拟地址 addr。
int
filestat(struct file *f, uint64 addr)
{
  struct proc *p = myproc();
  struct stat st;

  if (f->type == FD_INODE || (f->type == FD_DEVICE && f->ip != 0)) {
    ilock(f->ip);
    stati(f->ip, &st);
    iunlock(f->ip);
    if (copyout_pt(p->pagetable, addr, (char *)&st, sizeof(st)) < 0)
      return -1;
    return 0;
  }
  return -1;
}

// 从文件 f 读取至多 n 字节到用户虚拟地址 addr。
int
fileread(struct file *f, uint64 addr, int n)
{
  int r = 0;

  // 文件不可读则直接失败
  if (f->readable == 0)
    return -1;

  if (f->type == FD_DEVICE) {
    // 设备文件：检查主设备号合法且已注册 read 回调，再分派给驱动
    if (f->major < 0 || f->major >= NDEV || !devsw[f->major].read)
      return -1;
    r = devsw[f->major].read(1, addr, n);   // 1 表示用户态缓冲区
  } else if (f->type == FD_INODE) {
    // 普通文件：加 inode 锁后从偏移 f->off 读入
    ilock(f->ip);
    if ((r = readi(f->ip, 1, addr, f->off, n)) > 0)
      f->off += r;                          // 读成功则推进文件偏移
    iunlock(f->ip);
  } else {
    panic("fileread");
  }

  return r;   // 返回实际读取字节数，失败为 -1
}

int
filewrite(struct file *f, uint64 addr, int n)
{
  // r   : 本次 writei 实际写入的字节数
  // ret : 最终返回值
  int r, ret = 0;

  // 权限检查：不可写的 file 直接拒绝。
  if (f->writable == 0)
    return -1;

  if (f->type == FD_DEVICE) {
    // ===== 设备文件：分派给设备驱动 =====
    if (f->major < 0 || f->major >= NDEV || !devsw[f->major].write)
      return -1;

    ret = devsw[f->major].write(1, addr, n);

  } else if (f->type == FD_INODE) {
    // ===== 普通文件：走 writei，按事务预算切分 =====
    int max = ((OP_MAX_BLOCKS - 1 - 1 - 2) / 2) * BSIZE;

    // i 是"已写入的字节数"，循环直到写满 n 或出错。
    int i = 0;
    while (i < n) {
      // n1 是本次子事务打算写的字节数，先假设"剩下的都写"。
      int n1 = n - i;

      if (max > 0) {
        // 预算足够支持整块写：把 n1 限制在 max 以内。
        // 这是"按块数切分"——每个子事务最多碰 max/BSIZE 个数据块。
        if (n1 > max)
          n1 = max;
      } else {
        // 预算太紧（max == 0），退化成"按当前块剩余空间切分"。
        int rem = BSIZE - (f->off % BSIZE);
        if (n1 > rem)
          n1 = rem;
      }

      // 为本次子事务开启一个独立事务。
      begin_op();

      // 加 inode 锁，保护 writei 期间的 size/addrs 修改。
      ilock(f->ip);

      // 调用 writei 写数据。
      if ((r = writei(f->ip, 1, addr + i, f->off, n1)) > 0)
        // 只有写成功才推进偏移。
        f->off += r;

      // 释放 inode 锁（不 iput，引用还在 f->ip 里）。
      iunlock(f->ip);

      // 结束子事务：提交日志、install_trans、清头。
      end_op();

      // 如果实际写的不是计划写的（writei 失败或部分成功），
      // 停止循环，不再继续后续子事务。
      if (r != n1)
        break;

      // 推进已写字节数。
      i += r;
    }

    ret = (i == n ? n : -1);

  } else {
    panic("filewrite");
  }

  return ret;
}
