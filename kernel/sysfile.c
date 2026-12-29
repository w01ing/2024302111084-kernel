// sysfile.c —— 文件描述符与目录系统调用脚手架（lab6 阶段四）
//
// 本文件已预置 fd 分配与基础包装（argfd/fdalloc/sys_dup/sys_read/sys_write/sys_close/
// sys_fstat/isdirempty/create/sys_mkdir/sys_mknod/sys_chdir）。
// 本文件实现以下 3 个核心系统调用，磁盘 ELF kexec 位于 exec.c：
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
  // 把用户传入的整数 fd 解析为当前进程打开文件表中的稳定指针。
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
  // 只安装到当前进程的首个空槽；struct file 的 ref 由调用者管理。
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
  // read 将由内核写用户缓冲，因此必须逐页验证可写并处理潜在 COW。
  if (uvm_check_range(myproc()->pagetable, p, (uint64)n, PTE_W) < 0)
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
  // write 从用户缓冲取数据，完整区间必须用户可读。
  if (uvm_check_range(myproc()->pagetable, p, (uint64)n, PTE_R) < 0)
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

  // 解析父目录 inode 和最后一段文件名
  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);   // 锁住父目录
  // O_CREATE 遇到已有普通文件时允许直接打开，其他类型冲突均失败。
  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;                 // 已存在：普通文件/设备可复用
    iunlockput(ip);
    return 0;                    // 类型不兼容，创建失败
  }

  // 分配新 inode，失败则释放父目录锁
  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  // 初始化新 inode 的元数据
  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) {
    // 新目录先建立自身的 . 和父目录 ..，父目录 nlink 对应新增的 ..
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
    dp->nlink++;
    iupdate(dp);
  }

  // 把新文件名加入父目录
  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  iunlockput(dp);
  return ip;

fail:
  // 整体事务最终不会留下可见目录项；nlink 清零后 iput 负责延迟回收。
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_link(void)
{
  char name[DIRSIZ], old[MAXPATH], new[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;
  begin_op();
  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  // 先持久化增加 nlink，再写新目录项；后半失败必须对称减回。
  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) != 0) {
    ilock(dp);
    if (dp->dev == ip->dev && dirlink(dp, name, ip->inum) == 0) {
      iunlockput(dp);
      iput(ip);
      end_op();
      return 0;
    }
    iunlockput(dp);
  }

  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 ||
      (dp = nameiparent(path, name)) == 0) {
    end_op();
    return -1;
  }
  ilock(dp);
  // 删除 . 或 .. 会破坏目录树；非空目录也不得解除链接。
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;
  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);
  if (ip->nlink < 1)
    panic("unlink nlink");
  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }
  // 先原子清除父目录项，再调整目录和目标 inode 的链接计数。
  memset(&de, 0, sizeof(de));
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink write");
  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

// sys_open：open 系统调用的内核实现。
uint64
sys_open(void)
{
  // 栈上缓冲区存放拷贝到内核的路径字符串。
  // 大小 MAXPATH（通常 128），足够容纳 xv6 的短路径。
  char path[MAXPATH];

  // fd    : 最终返回给用户的文件描述符
  // omode : 从 trapframe 里取出的第二个参数（打开模式）
  // f     : 全局打开文件表中的 struct file
  // ip    : 找到的 inode（内存 inode 缓存）
  int fd, omode = argint(1);
  struct file *f;
  struct inode *ip;

  // 从用户空间拷第一个参数（path 指针指向的字符串）到内核缓冲区。
  // argstr 内部用 copyinstr 做安全性检查：路径必须完整、以 '\0' 结尾、
  // 长度不超过 MAXPATH，且确实位于用户地址空间内。
  // 失败直接返回 -1（比如指针非法、路径太长）。
  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  // 即使只读打开，iput/O_TRUNC 等失败清理也可能修改磁盘，统一纳入事务。
  begin_op();

  // ===== 第一步：找到或创建目标 inode =====

  if (omode & O_CREATE) {
    // 带 O_CREATE：调用 create 处理"已存在就打开、不存在就创建"。
    // create 内部会 namei 找父目录、ialloc 分配 inode、dirlink 写目录项。
    // 返回的 ip 已经 ilock 过（create 的约定），调用者要负责 unlock。
    ip = create(path, T_FILE, 0, 0);
    if (ip == 0) {
      // 创建失败（父目录不存在、磁盘满、目录项满等）。
      // 事务里可能什么都没写，也可能写了一半——end_op 会提交或回滚。
      end_op();
      return -1;
    }
  } else {
    // 不带 O_CREATE：只查找，不创建。
    // namei 从根目录或 cwd 开始逐段解析路径，返回目标 inode。
    // 返回的 ip 尚未 ilock，需要手动加锁。
    ip = namei(path);
    if (ip == 0) {
      // 路径不存在。namei 内部已经 iput 掉沿途的中间 inode，
      // 这里只需 end_op 结束事务。
      end_op();
      return -1;
    }

    // 加 inode 锁，保护后面的 type/major 读取和可能的 itrunc。
    ilock(ip);

    // 目录只允许只读打开。
    // 如果以 O_WRONLY / O_RDWR / O_TRUNC 打开一个目录，拒绝。
    // 原因：目录的写操作（加/删目录项）只能由内核内部函数做，
    // 不允许用户直接 write 目录文件，否则可能破坏目录结构。
    if (ip->type == T_DIR && omode != O_RDONLY) {
      // iunlockput：解锁 + 减少 inode 引用（namei 拿到的是引用）。
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  // ===== 第二步：校验设备号 =====
  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  // ===== 第三步：分配全局 file 槽和进程 fd 槽 =====
  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
    // file 槽或进程 fd 槽任一不足，都撤销已获得的资源和 inode 引用。
    if (f)
      fileclose(f);       // f != 0 说明 filealloc 成功、fdalloc 失败，释放 file 槽
    iunlockput(ip);       // 释放 namei/create 拿到的 inode 引用
    end_op();
    return -1;
  }

  // ===== 第四步：处理 O_TRUNC =====
  if ((omode & O_TRUNC) && ip->type == T_FILE)
    itrunc(ip);

  // ===== 第五步：填充 struct file =====
  f->type = ip->type == T_DEVICE ? FD_DEVICE : FD_INODE;

  // 设备号。FD_DEVICE 时有效，FD_INODE 时可能是垃圾值（不用）。
  f->major = ip->major;

  // 关联到内存 inode。从此 f 持有 ip 的一个引用，
  // 直到 fileclose 时 iput 归还。
  f->ip = ip;

  // 每次 open 都是从偏移 0 开始（除非后续 lseek）。
  // 注意 off 在 struct file 里而不是 inode 里，所以同一个 inode
  // 被打开多次，各有各的偏移。
  f->off = 0;

  // 根据 omode 设置读写权限。
  // O_WRONLY 置位表示"只写"，此时 readable = 0；
  // O_RDWR 置位表示"读写"，此时 readable 和 writable 都为 1；
  // O_RDONLY（0）时 readable = 1、writable = 0。
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);

  // ===== 第六步：收尾 =====
  iunlock(ip);

  // 提交事务。begin_op 配对的 end_op。
  // 如果前面所有写操作（create/itrunc）都成功，日志提交、写回磁盘；
  // 如果中途有失败但没 return（本函数没有这种情况），end_op 也会正常结束事务。
  end_op();

  // 返回 fd 给用户。sys_open 的返回值通过 trapframe->a0 传回用户空间。
  return fd;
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
  // 先取得新目录引用，再释放旧 cwd，避免切换窗口失去有效工作目录。
  if (p->cwd)
    iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}
