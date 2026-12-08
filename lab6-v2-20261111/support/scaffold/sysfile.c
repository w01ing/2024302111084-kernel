// sysfile.c —— 文件描述符与目录系统调用脚手架（lab6 阶段四）
//
// 本文件已预置 fd 分配与基础包装（argfd/fdalloc/sys_dup/sys_read/sys_write/sys_close/
// sys_fstat/isdirempty/create/sys_mkdir/sys_mknod/sys_chdir）。
// 请重点完成以下 3 个核心系统调用（检索 TODO(lab6-stage4)），并在 proc.c 中实现 ELF kexec：
//   1. sys_open()   ：事务边界控制、O_CREATE 分支与普通打开分支、分配 struct file 与 fd、处理 O_TRUNC；
//   2. sys_link()   ：在单笔事务内递增目标 inode 的 nlink 并在新父目录写入目录项（失败时回滚 nlink）；
//   3. sys_unlink() ：禁止删除 "." 与 ".." 及非空目录，清空父目录项并递减目标 nlink。
#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"

static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd = argint(n);
  struct file *f;

  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

static int
fdalloc(struct file *f)
{
  struct proc *p = myproc();

  for (int fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n = argint(2);
  uint64 p = argaddr(1);

  if (n < 0 || argfd(0, 0, &f) < 0)
    return -1;
  if (!uvm_check_range(myproc()->pagetable, p, (uint64)n, PTE_W))
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n = argint(2);
  uint64 p = argaddr(1);

  if (n < 0 || argfd(0, 0, &f) < 0)
    return -1;
  if (!uvm_check_range(myproc()->pagetable, p, (uint64)n, PTE_R))
    return -1;
  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st = argaddr(1);

  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

static int
isdirempty(struct inode *dp)
{
  struct dirent de;

  for (uint off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

static struct inode *
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);
  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) {
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
    dp->nlink++;
    iupdate(dp);
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  iunlockput(dp);
  return ip;

fail:
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_link(void)
{
  // TODO(lab6-stage4):
  // 为已存在的文件 old 创建新目录项 new（包裹在 begin_op/end_op 事务内）：
  // 1. 读取参数 old 与 new；调用 namei(old) 查找目标 ip，禁止对 T_DIR 建立硬链接；
  // 2. 加锁 ip，执行 ip->nlink++ 并调用 iupdate(ip)，随后先释放 ip 睡眠锁（避免跨目录锁死锁）；
  // 3. 调用 nameiparent(new, name) 获取目标父目录 dp，加锁后调用 dirlink(dp, name, ip->inum)；
  // 4. 若父目录不存在或 dirlink 失败，重新加锁 ip 将 ip->nlink-- 回滚并 iunlockput(ip) 后 end_op() 返回 -1。
  return -1;
}

uint64
sys_unlink(void)
{
  // TODO(lab6-stage4):
  // 删除路径 path 对应的目录项并递减目标 nlink（包裹在 begin_op/end_op 事务内）：
  // 1. 调用 nameiparent(path, name) 获取父目录 dp 并加锁；拒绝删除 "." 与 ".."；
  // 2. 调用 dirlookup(dp, name, &off) 找到目标 ip 并加锁（注意固定父→子加锁顺序）；
  // 3. 若 ip->type == T_DIR 且 !isdirempty(ip)，释放锁并返回 -1；
  // 4. 将全零 struct dirent 通过 writei 写回 dp 的偏移 off 处（若删除子目录，同步递减 dp->nlink）；
  // 5. 执行 ip->nlink--、iupdate(ip)、iunlockput(ip) 与 end_op()（若文件已无打开引用，iput 会自动回收数据块）。
  (void)isdirempty;
  return -1;
}

uint64
sys_open(void)
{
  // TODO(lab6-stage4):
  // 打开或创建文件并返回文件描述符 fd（包裹在 begin_op/end_op 事务内）：
  // 1. 读取路径 path（argstr）与标志位 omode（argint）；
  // 2. 若 (omode & O_CREATE) 非零，调用 create(path, T_FILE, 0, 0)（返回时已持有 ip->lock）；
  //    否则调用 namei(path) 并 ilock(ip)（禁止以非 O_RDONLY 模式打开 T_DIR）；
  // 3. 调用 filealloc() 与 fdalloc(f) 分配文件表项和描述符（失败时注意回收 f 并 iunlockput(ip)）；
  // 4. 初始化 f->type、f->ip、f->off = 0、f->readable、f->writable；
  //    若 (omode & O_TRUNC) 且 ip->type == T_FILE，调用 itrunc(ip)；
  // 5. 调用 iunlock(ip)（保留 ip->ref 归 f->ip 持有！）与 end_op()，返回 fd。
  (void)create;
  return -1;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major = argint(1);
  int minor = argint(2);

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  if (p->cwd)
    iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}
