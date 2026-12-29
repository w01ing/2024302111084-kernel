// mkfs：Lab 6 宿主机镜像构建工具
//
// 该程序运行在宿主机（Linux/Unix）上，不属于 xv6 内核代码。
// 它的作用是创建一个 xv6 文件系统镜像文件 fs.img：
//   1. 按磁盘布局写入全零镜像；
//   2. 写入超级块；
//   3. 创建根目录 inode，并写入 "." 和 ".." 目录项；
//   4. 把命令行指定的用户 ELF 文件逐个写入根目录；
//   5. 最后把已经使用的块在位图中标记出来。
//
// 磁盘布局大致为：
//   [启动块 | 超级块 | 日志区 | inode 区 | 空闲位图 | 数据区]
//
// 注意：本文件直接按 RISC-V 小端格式生成磁盘结构，避免宿主机字节序影响镜像。

#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <assert.h>

// 避免宿主机系统头文件中的 struct stat 与 xv6 的 stat 结构冲突。
// 在本文件中，stat 被宏替换为 xv6_stat。
#define stat xv6_stat
#include "kernel/types.h"
#include "kernel/fs.h"
#include "kernel/stat.h"
#include "kernel/param.h"
#include "kernel/course_sid.h"

/*
 * Lab 6 宿主机镜像构建工具：创建空磁盘布局、根目录和位图，再把命令行
 * 指定的用户 ELF 逐个写成根目录文件。它在宿主机运行，不属于内核代码。
 */

// 如果编译器没有提供 static_assert，则提供一个简易替代实现。
// 这里主要用于编译期检查 int 是否为 4 字节。
#ifndef static_assert
#define static_assert(a, b)                                                    \
  do {                                                                         \
    switch (0)                                                                 \
    case 0:                                                                    \
    case (a):;                                                                 \
    } while (0)
#endif

// 文件系统中 inode 的总数。本实验固定为 200 个。
#define NINODES 200

// 磁盘布局：[启动块 | 超级块 | 日志区 | inode 区 | 空闲位图 | 数据区]。

// 空闲位图占用的块数。
// BPB 表示每个块可以表示的 bit 数，通常为 BSIZE * 8。
// +1 是为了在不能整除时多留一个位图块；本实验实际使用一个位图块。
int nbitmap = FSSIZE / BPB + 1;

// inode 区占用的块数。
// IPB 表示每个块能容纳多少个 dinode。
// +1 同样是为了处理不能整除的情况。
int ninodeblocks = NINODES / IPB + 1;

// 日志区块数：1 个日志头块 + LAB6_LOG_BLOCKS 个日志数据块。
// 如果编译时没有定义 LAB6_LOG_BLOCKS，则使用默认的 LOGBLOCKS。
#ifndef LAB6_LOG_BLOCKS
#define LAB6_LOG_BLOCKS LOGBLOCKS
#endif
int nlog = LAB6_LOG_BLOCKS + 1;

// nmeta：元数据块总数，包括启动块、超级块、日志区、inode 区、位图区。
int nmeta;

// nblocks：真正可供文件内容使用的数据块数。
int nblocks;

// 镜像文件描述符。
int fsfd;

// 超级块结构，描述整个文件系统的布局。
struct superblock sb;

// 全零块，用于初始化镜像文件。
char zeroes[BSIZE];

// mkfs 在创建镜像时顺序分配 inode。
// inode 编号从 1 开始，因为 0 号 inode 不使用。
uint freeinode = 1;

// 下一个可分配的数据块号。
uint freeblock;

// 函数声明。
void balloc(int);
void wsect(uint, void *);
void winode(uint, struct dinode *);
void rinode(uint inum, struct dinode *ip);
void rsect(uint sec, void *buf);
uint ialloc(ushort type);
void iappend(uint inum, void *p, int n);
void die(const char *);

// 将 16 位整数显式转换为小端格式。
// 因为磁盘镜像按 RISC-V 小端格式组织，不能依赖宿主机自身字节序。
ushort
xshort(ushort x)
{
  ushort y;
  uchar *a = (uchar *)&y;
  a[0] = x;
  a[1] = x >> 8;
  return y;
}

// 将 32 位整数显式转换为小端格式。
uint
xint(uint x)
{
  uint y;
  uchar *a = (uchar *)&y;
  a[0] = x;
  a[1] = x >> 8;
  a[2] = x >> 16;
  a[3] = x >> 24;
  return y;
}

int
main(int argc, char *argv[])
{
  int i, cc, fd;
  uint rootino, inum, off;
  struct dirent de;
  char buf[BSIZE];
  struct dinode din;

  // 编译期检查：本程序假设 int 为 4 字节。
  static_assert(sizeof(int) == 4, "Integers must be 4 bytes!");

  // 至少需要一个参数：输出镜像文件名。
  if (argc < 2) {
    fprintf(stderr, "Usage: mkfs fs.img files...\n");
    exit(1);
  }

  // 断言一个块大小可以整除一个 dinode 大小。
  assert((BSIZE % sizeof(struct dinode)) == 0);

  // 断言一个块大小可以整除一个目录项大小。
  assert((BSIZE % sizeof(struct dirent)) == 0);

  // 打开或创建镜像文件。
  // O_TRUNC 表示如果文件已存在则截断为 0。
  fsfd = open(argv[1], O_RDWR | O_CREAT | O_TRUNC, 0666);
  if (fsfd < 0)
    die(argv[1]);

  // 本实验镜像把一个文件系统块直接作为一个宿主文件扇区处理。
  // 元数据块总数 = 启动块(1) + 超级块(1) + 日志区 + inode 区 + 位图区。
  nmeta = 2 + nlog + ninodeblocks + nbitmap;

  // 数据块总数 = 文件系统总块数 - 元数据块数。
  nblocks = FSSIZE - nmeta;

  // 初始化超级块字段。
  // 注意：写入磁盘前需要转换为小端格式，因此这里使用 xint。
  sb.magic = FSMAGIC;              // 文件系统魔数
  sb.size = xint(FSSIZE);          // 文件系统总块数
  sb.nblocks = xint(nblocks);      // 数据块数量
  sb.ninodes = xint(NINODES);      // inode 总数
  sb.nlog = xint(nlog);            // 日志区块数
  sb.logstart = xint(2);           // 日志区起始块号：0 启动块，1 超级块
  sb.inodestart = xint(2 + nlog);  // inode 区起始块号
  sb.bmapstart = xint(2 + nlog + ninodeblocks); // 位图区起始块号

  // 打印磁盘布局信息，便于调试。
  printf(
    "nmeta %d (boot, super, log blocks %u, inode blocks %u, bitmap blocks %u) blocks %d total %d\n",
    nmeta, nlog, ninodeblocks, nbitmap, nblocks, FSSIZE);

  // 元数据区之后的第一个块是第一个可分配数据块。
  freeblock = nmeta;

  // 先建立固定大小的全零镜像，再写入超级块和目录内容。
  // 循环 FSSIZE 次，每次写入一个块，从而把镜像文件扩展到固定大小。
  for (i = 0; i < FSSIZE; i++)
    wsect(i, zeroes);

  // 准备超级块所在的块缓冲区，并写入第 1 号块。
  // 0 号块通常保留为启动块。
  memset(buf, 0, sizeof(buf));
  memmove(buf, &sb, sizeof(sb));
  wsect(1, buf);

  // 分配根目录 inode。
  // ROOTINO 通常为 1，因此 freeinode 从 1 开始。
  rootino = ialloc(T_DIR);
  assert(rootino == ROOTINO);

  // 向根目录写入 "." 目录项，指向根目录自身。
  bzero(&de, sizeof(de));
  de.inum = xshort(rootino);
  strcpy(de.name, ".");
  iappend(rootino, &de, sizeof(de));

  // 向根目录写入 ".." 目录项，根目录的父目录仍然是根目录自身。
  bzero(&de, sizeof(de));
  de.inum = xshort(rootino);
  strcpy(de.name, "..");
  iappend(rootino, &de, sizeof(de));

  // 从命令行第 2 个参数开始，每个参数都是一个要写入镜像的用户文件。
  for (i = 2; i < argc; i++) {
    // 根目录文件名去掉构建路径前缀 user/。
    // 例如 "user/_cat" 在镜像中应写成 "_cat"，随后再处理下划线。
    char *shortname;
    if (strncmp(argv[i], "user/", 5) == 0)
      shortname = argv[i] + 5;
    else
      shortname = argv[i];

    // 根目录中的文件名不允许再包含 '/'。
    // index(shortname, '/') 返回第一个 '/' 的位置；返回 0 表示没有斜杠。
    assert(index(shortname, '/') == 0);

    // 打开宿主机上的输入文件。
    if ((fd = open(argv[i], 0)) < 0)
      die(argv[i]);

    // 构建产物名 `_sh` 写入文件系统时改为用户可执行的 `sh`。
    if (shortname[0] == '_')
      shortname += 1;

    // 文件名长度不能超过目录项中的名字字段大小。
    assert(strlen(shortname) <= DIRSIZ);

    // 为普通文件分配一个 inode。
    inum = ialloc(T_FILE);

    // 在根目录中追加一个目录项，把文件名和 inode 编号关联起来。
    bzero(&de, sizeof(de));
    de.inum = xshort(inum);
    strncpy(de.name, shortname, DIRSIZ);
    iappend(rootino, &de, sizeof(de));

    // 把输入文件内容逐块追加到新文件的 inode 中。
    while ((cc = read(fd, buf, sizeof(buf))) > 0)
      iappend(inum, buf, cc);

    // 关闭宿主机输入文件。
    close(fd);
  }

  // 根目录大小扩展到完整块，使后续新增目录项可直接复用空槽。
  // 这里读取根目录 inode，取得当前大小，然后向上扩展到下一个块边界。
  rinode(rootino, &din);
  off = xint(din.size);
  off = ((off / BSIZE) + 1) * BSIZE;
  din.size = xint(off);
  winode(rootino, &din);

  // 镜像创建结束后，把所有已经使用的块在位图中标记为已占用。
  // freeblock 此时指向下一个尚未分配的块，因此 [0, freeblock) 都已被使用。
  balloc(freeblock);

  exit(0);
}

// 向镜像文件的指定块号写入一个完整块。
void
wsect(uint sec, void *buf)
{
  // 在镜像文件中按文件系统块号定位并完整写入一个块。
  if (lseek(fsfd, sec * BSIZE, 0) != sec * BSIZE)
    die("lseek");
  if (write(fsfd, buf, BSIZE) != BSIZE)
    die("write");
}

// 写入指定编号的 inode。
// inode 区按块组织，每个块中包含多个 dinode。
void
winode(uint inum, struct dinode *ip)
{
  // 读改写包含目标 dinode 的整个 inode 块。
  char buf[BSIZE];
  uint bn;
  struct dinode *dip;

  // 根据 inode 编号计算它所在的磁盘块号。
  bn = IBLOCK(inum, sb);

  // 先读出该块。
  rsect(bn, buf);

  // 定位到块内对应的 dinode 槽位，并覆盖写入。
  dip = ((struct dinode *)buf) + (inum % IPB);
  *dip = *ip;

  // 再把整个块写回磁盘。
  wsect(bn, buf);
}

// 读取指定编号的 inode。
void
rinode(uint inum, struct dinode *ip)
{
  char buf[BSIZE];
  uint bn;
  struct dinode *dip;

  // 计算 inode 所在块号。
  bn = IBLOCK(inum, sb);

  // 读出整个 inode 块。
  rsect(bn, buf);

  // 定位到目标 dinode 并复制出来。
  dip = ((struct dinode *)buf) + (inum % IPB);
  *ip = *dip;
}

// 从镜像文件中读取指定块到缓冲区。
void
rsect(uint sec, void *buf)
{
  if (lseek(fsfd, sec * BSIZE, 0) != sec * BSIZE)
    die("lseek");
  if (read(fsfd, buf, BSIZE) != BSIZE)
    die("read");
}

// 分配一个 inode，并初始化其类型、链接数和大小。
// mkfs 是单线程顺序构建镜像，因此不需要像运行时文件系统那样操作 inode 位图。
uint
ialloc(ushort type)
{
  // mkfs 单线程顺序分配 inode，无需运行时位图或锁。
  uint inum = freeinode++;
  struct dinode din;

  // 清零 inode 结构。
  bzero(&din, sizeof(din));

  // 设置 inode 类型、链接数和文件大小。
  // 写入磁盘时使用小端格式。
  din.type = xshort(type);
  din.nlink = xshort(1);
  din.size = xint(0);

  // 将初始化后的 inode 写入 inode 区。
  winode(inum, &din);
  return inum;
}

// 根据已使用块数 used，把位图中 [0, used) 的块标记为已占用。
void
balloc(int used)
{
  // 镜像创建结束后，一次性把 [0, used) 标记为已占用。
  uchar buf[BSIZE];
  int i;

  printf("balloc: first %d blocks have been allocated\n", used);

  // 本实验的位图只使用一个块来记录所有块状态。
  assert(used < BPB);

  // 清空位图块。
  bzero(buf, BSIZE);

  // 对每个已使用块，将位图中对应的 bit 置 1。
  // 第 i 个块对应 buf[i / 8] 的第 (i % 8) 位。
  for (i = 0; i < used; i++) {
    buf[i / 8] = buf[i / 8] | (0x1 << (i % 8));
  }

  printf("balloc: write bitmap block at sector %d\n", sb.bmapstart);

  // 将位图块写入磁盘的位图区起始块。
  wsect(sb.bmapstart, buf);
}

// 取两个数中的较小值。
#define min(a, b) ((a) < (b) ? (a) : (b))

// 向指定 inode 的文件末尾追加 n 字节数据。
// 该函数会在需要时分配直接块和一级间接块。
void
iappend(uint inum, void *xp, int n)
{
  // 向 inode 末尾追加数据，同时按需建立直接块和一级间接块。
  char *p = (char *)xp;
  uint fbn, off, n1;
  struct dinode din;
  char buf[BSIZE];
  uint indirect[NINDIRECT];
  uint x;

  // 读取目标 inode，以获得当前文件大小和已有块地址。
  rinode(inum, &din);

  // off 表示当前文件末尾的字节偏移。
  off = xint(din.size);

  // 循环处理待追加数据，每次处理当前文件块中剩余的空间。
  while (n > 0) {
    // fbn 表示当前要写入的文件逻辑块号。
    fbn = off / BSIZE;

    // 文件逻辑块号不能超过最大文件块数。
    assert(fbn < MAXFILE);

    if (fbn < NDIRECT) {
      // 如果当前块属于直接块范围，则使用 dinode 中的直接块地址。
      // 如果该逻辑块还没有分配，则从 freeblock 中分配一个新块。
      if (xint(din.addrs[fbn]) == 0) {
        din.addrs[fbn] = xint(freeblock++);
      }
      x = xint(din.addrs[fbn]);
    } else {
      // 如果当前块超直接块范围，则使用一级间接块。
      // din.addrs[NDIRECT] 保存一级间接块的块号。
      if (xint(din.addrs[NDIRECT]) == 0) {
        din.addrs[NDIRECT] = xint(freeblock++);
      }

      // 读出一级间接块。
      rsect(xint(din.addrs[NDIRECT]), (char *)indirect);

      // 一级间接块中对应槽位如果为空，则分配一个新数据块。
      if (indirect[fbn - NDIRECT] == 0) {
        indirect[fbn - NDIRECT] = xint(freeblock++);

        // 将更新后的一级间接块写回磁盘。
        wsect(xint(din.addrs[NDIRECT]), (char *)indirect);
      }

      // 取得实际数据块块号。
      x = xint(indirect[fbn - NDIRECT]);
    }

    // n1 表示本次可以写入的字节数：
    // 不能超过剩余数据量 n，也不能超过当前文件块剩余空间。
    n1 = min(n, (fbn + 1) * BSIZE - off);

    // 读出目标数据块，把新数据拷贝到块内合适偏移处，再写回。
    rsect(x, buf);
    bcopy(p, buf + off - (fbn * BSIZE), n1);
    wsect(x, buf);

    // 更新剩余字节数、文件偏移和源数据指针。
    n -= n1;
    off += n1;
    p += n1;
  }

  // 更新 inode 中的文件大小并写回。
  din.size = xint(off);
  winode(inum, &din);
}

// 错误处理：打印错误信息并退出。
void
die(const char *s)
{
  perror(s);
  exit(1);
}