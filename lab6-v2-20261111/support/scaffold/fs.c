// fs.c —— 文件系统核心实现脚手架（lab6 阶段四）
//
// 本文件已预置超级块读取（readsb/fsinit）、空闲块位图扫描（balloc/bfree）、
// 内存 inode 表基础维护（iinit/ialloc/iupdate/iget/idup/ilock/iunlock/readi/writei）及路径分词（skipelem）。
// 请重点完成以下 5 处核心机制（检索 TODO(lab6-stage4)）：
//   1. bmap()      ：直接块（0..11）与一级间接块（12..267）映射及按需分配；
//   2. itrunc()    ：释放文件的全部直接块、一级间接块内数据块及间接块自身；
//   3. iput()      ：当 ref == 1 && valid && nlink == 0 时截断并回收磁盘 dinode；
//   4. dirlookup() 与 dirlink()：目录项遍历查找与新目录项写入；
//   5. namex()     ：逐级路径解析（兼容 namei 与 nameiparent）。
#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "sleeplock.h"
#include "fs.h"
#include "buf.h"
#include "file.h"

#define min(a, b) ((a) < (b) ? (a) : (b))

struct superblock sb;

static void
readsb(int dev, struct superblock *sbp)
{
  struct buf *bp = bread(dev, 1);
  memmove(sbp, bp->data, sizeof(*sbp));
  brelse(bp);
}

// 初始化文件系统（必须在首个进程的 forkret 上下文中调用，不可在 main 关中断阶段直接调用）。
void
fsinit(int dev)
{
  readsb(dev, &sb);
  if (sb.magic != FSMAGIC)
    panic("invalid file system");
  initlog(dev, &sb);
}

static void
bzero(int dev, int bno)
{
  struct buf *bp = bread(dev, bno);
  memset(bp->data, 0, BSIZE);
  log_write(bp);
  brelse(bp);
}

// ---------------- 数据块位图分配与回收 ----------------

static uint
balloc(uint dev)
{
  for (int b = 0; b < (int)sb.size; b += BPB) {
    struct buf *bp = bread(dev, BBLOCK(b, sb));
    for (int bi = 0; bi < BPB && b + bi < (int)sb.size; bi++) {
      int m = 1 << (bi % 8);
      if ((bp->data[bi / 8] & m) == 0) {
        bp->data[bi / 8] |= m;
        log_write(bp);
        brelse(bp);
        bzero(dev, b + bi);
        return b + bi;
      }
    }
    brelse(bp);
  }
  printf("balloc: out of blocks\n");
  return 0;
}

static void
bfree(int dev, uint b)
{
  struct buf *bp = bread(dev, BBLOCK(b, sb));
  int bi = b % BPB;
  int m = 1 << (bi % 8);
  if ((bp->data[bi / 8] & m) == 0)
    panic("freeing free block");
  bp->data[bi / 8] &= ~m;
  log_write(bp);
  brelse(bp);
}

// ---------------- Inode 缓存、生命周期与块地址映射 ----------------

struct {
  struct spinlock lock;
  struct inode inode[NINODE];
} itable;

void
iinit(void)
{
  initlock(&itable.lock, "itable");
  for (int i = 0; i < NINODE; i++) {
    initsleeplock(&itable.inode[i].lock, "inode");
  }
}

static struct inode *iget(uint dev, uint inum);

struct inode *
ialloc(uint dev, short type)
{
  for (uint inum = 1; inum < sb.ninodes; inum++) {
    struct buf *bp = bread(dev, IBLOCK(inum, sb));
    struct dinode *dip = (struct dinode *)bp->data + inum % IPB;
    if (dip->type == 0) {
      memset(dip, 0, sizeof(*dip));
      dip->type = type;
      log_write(bp);
      brelse(bp);
      return iget(dev, inum);
    }
    brelse(bp);
  }
  printf("ialloc: no inodes\n");
  return 0;
}

void
iupdate(struct inode *ip)
{
  struct buf *bp = bread(ip->dev, IBLOCK(ip->inum, sb));
  struct dinode *dip = (struct dinode *)bp->data + ip->inum % IPB;
  dip->type = ip->type;
  dip->major = ip->major;
  dip->minor = ip->minor;
  dip->nlink = ip->nlink;
  dip->size = ip->size;
  memmove(dip->addrs, ip->addrs, sizeof(ip->addrs));
  log_write(bp);
  brelse(bp);
}

static struct inode *
iget(uint dev, uint inum)
{
  struct inode *ip, *empty = 0;

  acquire(&itable.lock);
  for (ip = &itable.inode[0]; ip < &itable.inode[NINODE]; ip++) {
    if (ip->ref > 0 && ip->dev == dev && ip->inum == inum) {
      ip->ref++;
      release(&itable.lock);
      return ip;
    }
    if (empty == 0 && ip->ref == 0)
      empty = ip;
  }

  if (empty == 0)
    panic("iget: no inodes");

  ip = empty;
  ip->dev = dev;
  ip->inum = inum;
  ip->ref = 1;
  ip->valid = 0;
  release(&itable.lock);

  return ip;
}

struct inode *
idup(struct inode *ip)
{
  acquire(&itable.lock);
  ip->ref++;
  release(&itable.lock);
  return ip;
}

void
ilock(struct inode *ip)
{
  if (ip == 0 || ip->ref < 1)
    panic("ilock");

  acquiresleep(&ip->lock);
  if (ip->valid == 0) {
    struct buf *bp = bread(ip->dev, IBLOCK(ip->inum, sb));
    struct dinode *dip = (struct dinode *)bp->data + ip->inum % IPB;
    ip->type = dip->type;
    ip->major = dip->major;
    ip->minor = dip->minor;
    ip->nlink = dip->nlink;
    ip->size = dip->size;
    memmove(ip->addrs, dip->addrs, sizeof(ip->addrs));
    brelse(bp);
    ip->valid = 1;
    if (ip->type == 0)
      panic("ilock: no type");
  }
}

void
iunlock(struct inode *ip)
{
  if (ip == 0 || !holdingsleep(&ip->lock) || ip->ref < 1)
    panic("iunlock");
  releasesleep(&ip->lock);
}

void
iput(struct inode *ip)
{
  // TODO(lab6-stage4):
  // 1. 获取 &itable.lock；
  // 2. 若 ip->ref == 1 && ip->valid && ip->nlink == 0（最后一个内存引用且目录硬链接已归零）：
  //    获取 ip->lock（此时无人竞争），释放 &itable.lock，调用 itrunc(ip) 释放全部数据块，
  //    将 ip->type = 0 并调用 iupdate(ip) 写回日志，置 ip->valid = 0，释放 ip->lock 后重取 &itable.lock；
  // 3. 执行 ip->ref-- 并释放 &itable.lock。
  (void)ip;
  panic("TODO(lab6): iput");
}

void
iunlockput(struct inode *ip)
{
  iunlock(ip);
  iput(ip);
}

static uint
bmap(struct inode *ip, uint bn)
{
  // TODO(lab6-stage4):
  // 将逻辑块号 bn 映射为磁盘物理块号（尚未分配时调用 balloc(ip->dev) 按需分配）：
  // 1. 若 bn < NDIRECT（0..11）：检查 ip->addrs[bn]，为 0 则分配并记录；
  // 2. 若 bn - NDIRECT < NINDIRECT（逻辑块 12..267）：
  //    先确保一级间接块 ip->addrs[NDIRECT] 已分配，再 bread 读取该间接块，
  //    检查 ((uint *)bp->data)[bn - NDIRECT]，若为 0 则分配新数据块、填入槽位并调用 log_write(bp)，
  //    最后 brelse(bp) 返回物理块号。
  (void)ip;
  (void)bn;
  (void)balloc;
  panic("TODO(lab6): bmap");
  return 0;
}

void
itrunc(struct inode *ip)
{
  // TODO(lab6-stage4):
  // 释放 ip 的所有数据块并将 ip->size 清零：
  // 1. 遍历 0..NDIRECT-1，若 ip->addrs[i] 非零，调用 bfree(ip->dev, ip->addrs[i]) 并置 0；
  // 2. 若 ip->addrs[NDIRECT] 非零，bread 读取间接块，逐项释放非零数据块，
  //    brelse 后再调用 bfree 释放间接块自身并置 ip->addrs[NDIRECT] = 0；
  // 3. 置 ip->size = 0 并调用 iupdate(ip)。
  (void)ip;
  (void)bfree;
  panic("TODO(lab6): itrunc");
}

void
stati(struct inode *ip, struct stat *st)
{
  st->dev = ip->dev;
  st->ino = ip->inum;
  st->type = ip->type;
  st->nlink = ip->nlink;
  st->size = ip->size;
}

int
readi(struct inode *ip, int user_dst, uint64 dst, uint off, uint n)
{
  uint tot, m;
  struct buf *bp;

  if (off > ip->size || off + n < off)
    return 0;
  if (off + n > ip->size)
    n = ip->size - off;

  for (tot = 0; tot < n; tot += m, off += m, dst += m) {
    uint addr = bmap(ip, off / BSIZE);
    if (addr == 0)
      break;
    bp = bread(ip->dev, addr);
    m = min(n - tot, BSIZE - off % BSIZE);
    if (user_dst) {
      if (copyout(myproc()->pagetable, dst, (char *)(bp->data + (off % BSIZE)), m) < 0) {
        brelse(bp);
        tot = -1;
        break;
      }
    } else {
      memmove((char *)dst, bp->data + (off % BSIZE), m);
    }
    brelse(bp);
  }
  return (int)tot;
}

int
writei(struct inode *ip, int user_src, uint64 src, uint off, uint n)
{
  uint tot, m;
  struct buf *bp;

  if (off > ip->size || off + n < off)
    return -1;
  if (off + n > MAXFILE * BSIZE)
    return -1;

  for (tot = 0; tot < n; tot += m, off += m, src += m) {
    uint addr = bmap(ip, off / BSIZE);
    if (addr == 0)
      break;
    bp = bread(ip->dev, addr);
    m = min(n - tot, BSIZE - off % BSIZE);
    if (user_src) {
      if (copyin(myproc()->pagetable, (char *)(bp->data + (off % BSIZE)), src, m) < 0) {
        brelse(bp);
        break;
      }
    } else {
      memmove(bp->data + (off % BSIZE), (char *)src, m);
    }
    log_write(bp);
    brelse(bp);
  }

  if (off > ip->size)
    ip->size = off;

  iupdate(ip);
  return (int)tot;
}

// ---------------- 目录查找、链接与路径解析 ----------------

int
namecmp(const char *s, const char *t)
{
  uint n = DIRSIZ;
  while (n > 0 && *s && *s == *t) {
    n--;
    s++;
    t++;
  }
  if (n == 0)
    return 0;
  return (uchar)*s - (uchar)*t;
}

struct inode *
dirlookup(struct inode *dp, char *name, uint *poff)
{
  // TODO(lab6-stage4):
  // 在目录 inode dp（须为 T_DIR）中按 sizeof(struct dirent) 步进遍历 [0, dp->size)：
  // 用 readi 读取每个 dirent；跳过 de.inum == 0 的空槽；
  // 若 namecmp(name, de.name) == 0，记录 *poff（若非空）并返回 iget(dp->dev, de.inum)。
  (void)dp;
  (void)name;
  (void)poff;
  panic("TODO(lab6): dirlookup");
  return 0;
}

int
dirlink(struct inode *dp, char *name, uint inum)
{
  // TODO(lab6-stage4):
  // 1. 先调用 dirlookup 检查同名项是否已存在（若已存在，iput 后返回 -1）；
  // 2. 遍历目录寻找首个 de.inum == 0 的空闲槽偏移 off（若无空槽则 off 停在 dp->size 追加）；
  // 3. 构造 struct dirent（memset 清零后拷贝至多 DIRSIZ 字节的 name，置 de.inum = inum），调用 writei 写入 dp。
  (void)dp;
  (void)name;
  (void)inum;
  panic("TODO(lab6): dirlink");
  return -1;
}

static char *
skipelem(char *path, char *name)
{
  while (*path == '/')
    path++;
  if (*path == 0)
    return 0;
  char *s = path;
  while (*path != '/' && *path != 0)
    path++;
  int len = path - s;
  if (len >= DIRSIZ)
    memmove(name, s, DIRSIZ);
  else {
    memmove(name, s, len);
    name[len] = 0;
  }
  while (*path == '/')
    path++;
  return path;
}

static struct inode *
namex(char *path, int nameiparent, char *name)
{
  // TODO(lab6-stage4):
  // 逐级解析路径 path：
  // 1. 起点选择：若 *path == '/'（或当前进程 cwd 尚未初始化），起点 ip = iget(ROOTDEV, ROOTINO)；
  //    否则起点 ip = idup(myproc()->cwd)。
  // 2. 循环调用 (path = skipelem(path, name)) != 0：
  //    - ilock(ip)；若 ip->type != T_DIR，执行 iunlockput(ip) 并返回 0；
  //    - 若 nameiparent != 0 且 *path == '\0'（已到达最后一级分量），执行 iunlock(ip) 并直接返回父目录 ip；
  //    - 调用 next = dirlookup(ip, name, 0)，若为 0 则 iunlockput(ip) 返回 0；
  //    - 执行 iunlockput(ip)，令 ip = next 继续下一级。
  // 3. 循环结束后若 nameiparent != 0（如对 "/" 求父目录），iput(ip) 并返回 0；否则返回 ip。
  (void)path;
  (void)nameiparent;
  (void)name;
  (void)skipelem;
  panic("TODO(lab6): namex");
  return 0;
}

struct inode *
namei(char *path)
{
  char name[DIRSIZ];
  return namex(path, 0, name);
}

struct inode *
nameiparent(char *path, char *name)
{
  return namex(path, 1, name);
}
