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

// readsb：从磁盘读出超级块。
static void
readsb(int dev, struct superblock *sbp)
{
  // 超级块固定在 1 号块，描述日志、inode、位图和数据区的位置。
  struct buf *bp = bread(dev, 1);

  // 把块内数据拷贝到调用者提供的 superblock 缓冲区。
  memmove(sbp, bp->data, sizeof(*sbp));

  // 释放块缓存引用。
  brelse(bp);
}

// fsinit：初始化根文件系统。
void
fsinit(int dev)
{
  // 从 dev 的 1 号块读出超级块，填进全局 sb。
  // readsb 内部：bread(dev, 1) 读块 → memmove 到 sb → brelse。
  // 0 号块是启动块（保留），1 号块固定是超级块，这是 xv6 的布局约定。
  readsb(dev, &sb);

  // 校验魔数。FSMAGIC 是 mkfs 写进超级块的固定值（0x10203040）。
  if (sb.magic != FSMAGIC)
    panic("invalid file system");

  // 初始化日志层。
  initlog(dev, &sb);
}

static void
bzero(int dev, int bno)
{
  // 新分配块必须先清零，并作为当前事务的一部分写入日志。
  struct buf *bp = bread(dev, bno);
  memset(bp->data, 0, BSIZE);
  log_write(bp);
  brelse(bp);
}

// ---------------- 数据块位图分配与回收 ----------------

static uint
balloc(uint dev)
{
  // 从位图低地址开始寻找首个 0 位；位图修改和清零必须在同一事务内。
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
  // 只清位图，不直接清数据块；后续重新分配时 bzero 会消除旧内容。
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
  // lock 只保护 (dev, inum, ref, valid) 身份；inode 内容由逐项睡眠锁保护。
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
  // 遍历 inode 号 1..ninodes-1（0 号保留不用），找一个空闲 inode
  // 磁盘 dinode 的 type==0 表示空闲；占用动作通过 WAL 持久化
  for (uint inum = 1; inum < sb.ninodes; inum++) {
    struct buf *bp = bread(dev, IBLOCK(inum, sb));      // 读入该 inode 所在的磁盘块
    struct dinode *dip = (struct dinode *)bp->data + inum % IPB;  // 定位块内偏移
    if (dip->type == 0) {                               // 找到空闲 inode
      memset(dip, 0, sizeof(*dip));                     // 清零所有字段
      dip->type = type;                                 // 设为待分配类型
      log_write(bp);                                    // 写日志（保证崩溃一致性）
      brelse(bp);
      return iget(dev, inum);                           // 返回内存 inode 引用
    }
    brelse(bp);
  }
  printf("ialloc: no inodes\n");                        // 无空闲 inode
  return 0;
}

void
iupdate(struct inode *ip)
{
  // 调用者应持有 ip->lock，把内存 inode 的持久字段写回磁盘副本。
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

  // 同一 (dev, inum) 只能对应一个活动内存 inode，查重与占槽必须原子。
  acquire(&itable.lock);                // 获取 inode 表锁，保证查找与占槽原子
  for (ip = &itable.inode[0]; ip < &itable.inode[NINODE]; ip++) {
    if (ip->ref > 0 && ip->dev == dev && ip->inum == inum) {
      ip->ref++;                        // 命中缓存：引用计数加一并直接返回
      release(&itable.lock);
      return ip;
    }
    if (empty == 0 && ip->ref == 0)
      empty = ip;                       // 记录第一个空闲槽位备用
  }

  if (empty == 0)                       // 无空闲 inode 槽位，表已满
    panic("iget: no inodes");

  ip = empty;                           // 占用空闲槽位
  ip->dev = dev;                        // 初始化设备号
  ip->inum = inum;                      // 初始化 inode 号
  ip->ref = 1;                          // 新建引用计数为 1
  ip->valid = 0;                        // 标记内容无效，待 ilock 时从磁盘加载
  release(&itable.lock);                // 释放 inode 表锁

  return ip;
}

struct inode *
idup(struct inode *ip)
{
  // ref 是内存指针引用数，不等于磁盘目录硬链接数 nlink。
  acquire(&itable.lock);   // 获取 inode 表锁
  ip->ref++;               // 增加内存引用计数
  release(&itable.lock);   // 释放 inode 表锁
  return ip;
}

void
ilock(struct inode *ip)
{
  // 空指针或没有任何持有者的 inode 都不允许加锁，通常表示引用管理出错。
  if (ip == 0 || ip->ref < 1)
    panic("ilock");

  // inode 内容可能在磁盘 I/O 中等待，因此使用可睡眠锁，而不是自旋锁。
  acquiresleep(&ip->lock);

  // valid==1 表示磁盘 dinode 已经装入过，后续直接复用内存副本即可。
  if (ip->valid == 0) {
    // IBLOCK 根据 inode 号计算它位于 inode 区的哪一个磁盘块。
    struct buf *bp = bread(ip->dev, IBLOCK(ip->inum, sb));

    // 一个磁盘块存放 IPB 个 dinode；取模得到该 inode 在块内的槽位。
    struct dinode *dip = (struct dinode *)bp->data + ip->inum % IPB;

    // 把需要长期使用的持久字段复制到内存 inode，不能长期保存 dip 指针，
    // 因为 brelse 后这个缓存块将来可能被淘汰并改作其他磁盘块。
    ip->type = dip->type;
    ip->major = dip->major;
    ip->minor = dip->minor;
    ip->nlink = dip->nlink;
    ip->size = dip->size;
    memmove(ip->addrs, dip->addrs, sizeof(ip->addrs));

    // 数据已复制到 ip，释放 bread 取得的缓存块锁与引用。
    brelse(bp);

    // 必须在所有字段都装入完成后再置 valid，避免别人看到半初始化内容。
    ip->valid = 1;

    // type==0 在磁盘格式中表示空闲 inode；路径查找到它说明元数据损坏
    // 或 inode 生命周期管理出现错误，不能把它当成有效文件继续使用。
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
  acquire(&itable.lock);
  if (ip->ref == 1 && ip->valid && ip->nlink == 0) {
    // 持 itable.lock 取得 inode 睡眠锁，阻止同一槽位被并发重新占用。
    acquiresleep(&ip->lock);
    // 截断会访问磁盘并可能睡眠，取得 inode 锁后立即释放全局自旋锁。
    release(&itable.lock);
    itrunc(ip);
    ip->type = 0;
    iupdate(ip);
    ip->valid = 0;
    releasesleep(&ip->lock);
    acquire(&itable.lock);
  }
  if (ip->ref < 1)
    panic("iput ref");
  ip->ref--;
  release(&itable.lock);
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
  uint addr;
  struct buf *bp;

  if (bn < NDIRECT) {
    // 直接块：逻辑块号可以直接作为 addrs[] 下标，不需要再读索引块。
    if ((addr = ip->addrs[bn]) == 0)
      // 0 表示文件尚未拥有这个块；分配后同时写入内存 inode 地址槽。
      // 调用者稍后通过 iupdate(ip) 把 addrs[] 持久化到磁盘 dinode。
      ip->addrs[bn] = addr = balloc(ip->dev);
    return addr;
  }

  // 越过 12 个直接块后，把 bn 改成一级间接块内部的下标 0..255。
  bn -= NDIRECT;
  if (bn < NINDIRECT) {
    // addrs[NDIRECT] 还没有间接索引块时，先为索引块本身分配一个块。
    // balloc 会同步修改位图并清零新块，所以其中所有地址项初始都是 0。
    if ((addr = ip->addrs[NDIRECT]) == 0)
      ip->addrs[NDIRECT] = addr = balloc(ip->dev);

    // 读入一级间接块；它的 1024 字节内容被解释为 256 个 uint 块号。
    bp = bread(ip->dev, addr);
    uint *a = (uint *)bp->data;

    // a[bn]==0 表示这个间接数据块尚未分配，按需分配并填入索引项。
    if ((addr = a[bn]) == 0) {
      a[bn] = addr = balloc(ip->dev);

      // 间接块内容发生变化，登记到当前 WAL 事务；不能直接 bwrite 绕过日志。
      log_write(bp);
    }

    // 释放间接块缓存。若刚刚 log_write，bpin 引用仍会让它保持到提交结束。
    brelse(bp);
    return addr;
  }

  // 12+256 个逻辑块已经是本文件系统支持的上限，继续访问属于内核错误。
  panic("bmap: out of range");
}

void
itrunc(struct inode *ip)
{
  // 先释放所有数据块，再释放间接索引块本身，最后持久化空 inode。
  for (int i = 0; i < NDIRECT; i++) {
    if (ip->addrs[i]) {
      bfree(ip->dev, ip->addrs[i]);
      ip->addrs[i] = 0;
    }
  }
  if (ip->addrs[NDIRECT]) {
    struct buf *bp = bread(ip->dev, ip->addrs[NDIRECT]);
    uint *a = (uint *)bp->data;
    for (int i = 0; i < NINDIRECT; i++)
      if (a[i])
        bfree(ip->dev, a[i]);
    brelse(bp);
    bfree(ip->dev, ip->addrs[NDIRECT]);
    ip->addrs[NDIRECT] = 0;
  }
  ip->size = 0;
  iupdate(ip);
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

  // 同时检查文件边界和无符号加法回绕；越过 EOF 的部分截短。
  if (off > ip->size || off + n < off)   // 偏移越界或 off+n 溢出回绕
    return 0;
  if (off + n > ip->size)                // 请求范围超出文件末尾，截断到 EOF
    n = ip->size - off;

  for (tot = 0; tot < n; tot += m, off += m, dst += m) { // 按块循环搬运数据
    uint addr = bmap(ip, off / BSIZE);   // 将文件块号映射为磁盘块号
    if (addr == 0)
      break;                             // 空洞/未分配块，停止读取
    bp = bread(ip->dev, addr);           // 读入该磁盘块到缓冲区
    m = min(n - tot, BSIZE - off % BSIZE); // 本次最多读到当前块末尾
    // 每次最多处理到当前块末尾，因此天然支持跨块读。
    if (user_dst) {
      if (copyout_pt(myproc()->pagetable, dst,
                     (char *)(bp->data + (off % BSIZE)), m) < 0) {
        brelse(bp);                      // 拷贝到用户空间失败：释放缓冲并报错
        tot = -1;
        break;
      }
    } else {
      memmove((char *)dst, bp->data + (off % BSIZE), m); // 拷贝到内核空间
    }
    brelse(bp);                          // 释放缓冲区引用
  }
  return (int)tot;                       // 返回实际读取字节数（-1 表示出错）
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

    // addr == 0 说明 bmap 失败——通常是磁盘满，balloc 拿不到新块。
    // 此时停止写入，已写的 tot 字节会作为返回值返回（部分成功）。
    if (addr == 0)
      break;

    bp = bread(ip->dev, addr);

    m = min(n - tot, BSIZE - off % BSIZE);

    if (user_src) {
      if (copyin((char *)(bp->data + (off % BSIZE)), src, m) < 0) {
        brelse(bp);
        break;
      }
    } else {
      // 数据来自内核空间：直接 memmove。
      // 内核地址不需要 copyin 的合法性检查（内核自己保证）。
      // 典型场景：内核内部构造数据写入文件（比如 initcode、日志恢复等）。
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
  // 目录本质是定长 dirent 数组；返回 inode 时只增加 ref，不持其锁。
  struct dirent de;
  if (dp->type != T_DIR)                // 断言：只能对目录 inode 查找
    panic("dirlookup not dir");
  for (uint off = 0; off < dp->size; off += sizeof(de)) { // 按 dirent 大小遍历目录项
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("dirlookup read");          // 读目录项失败（不足一整个 dirent）
    if (de.inum == 0)                   // inum 为 0 表示空目录项，跳过
      continue;
    if (namecmp(name, de.name) == 0) {  // 名字匹配
      if (poff)
        *poff = off;                    // 可选：回传该目录项在目录中的偏移
      return iget(dp->dev, de.inum);    // 获取并返回对应 inode（ref 加一）
    }
  }
  return 0;                             // 未找到，返回 NULL
}

int
dirlink(struct inode *dp, char *name, uint inum)
{
  // 先拒绝同名项，再优先复用 inum==0 的空槽，否则追加到目录末尾。
  struct inode *ip = dirlookup(dp, name, 0);
  if (ip) {
    iput(ip);
    return -1;
  }

  struct dirent de;
  uint off;
  for (off = 0; off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("dirlink read");
    if (de.inum == 0)
      break;
  }
  memset(&de, 0, sizeof(de));
  strncpy(de.name, name, DIRSIZ);
  de.inum = inum;
  return writei(dp, 0, (uint64)&de, off, sizeof(de)) == sizeof(de) ? 0 : -1;
}

static char *
skipelem(char *path, char *name)
{
  // 跳过重复斜杠并取出一个最多 DIRSIZ 字节的路径分量。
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
  struct inode *ip, *next;

  // 选择解析起点：
  //   - 绝对路径（首字符为 '/'）从根目录 ROOTINO 开始；
  //   - 相对路径从当前进程工作目录 cwd 开始，并用 idup 增加稳定引用；
  //   - 首个进程尚未设置 cwd 时也退回根目录，供启动阶段安全使用。
  // iget/idup 都只取得 inode 引用，并不持有 inode 的睡眠锁。
  if (*path == '/' || myproc()->cwd == 0)
    ip = iget(ROOTDEV, ROOTINO);
  else
    ip = idup(myproc()->cwd);

  // skipelem 每次跳过多余的 '/'，从 path 剥离一个路径分量写入 name，
  // 并返回剩余路径。例如 "/a//b" 依次得到 "a"、"b"。
  while ((path = skipelem(path, name)) != 0) {
    // dirlookup 要读取当前 inode 的 type、size 和目录数据，因此必须先锁住。
    // 如果 valid==0，ilock 还会在这里把磁盘 dinode 延迟装入内存 inode。
    ilock(ip);

    // 路径还没解析完，当前节点却不是目录，就不可能继续向下查找。
    // iunlockput 同时释放睡眠锁和当前 inode 引用，避免失败路径泄漏。
    if (ip->type != T_DIR) {
      iunlockput(ip);
      return 0;
    }

    // 父目录模式下，如果当前剥出的 name 已是最后一个分量，就停止下钻。
    // 例如解析 "/a/b"：走到 a 后剥出 "b"，此时 path 已到字符串结尾，
    // 因而返回 a，把 "b" 留给 create/link/unlink 操作目录项。
    if (nameiparent && *path == '\0') {
      // 返回值只保留引用、不持锁，让调用者按自己的锁序再 ilock(ip)。
      iunlock(ip);
      return ip;
    }

    // 在当前目录的定长 dirent 数组中查找 name。
    // dirlookup 返回下一级 inode 的新引用，但不会锁住 next；这样不会同时
    // 持有父、子两个 inode 睡眠锁，降低路径并发时的死锁风险。
    next = dirlookup(ip, name, 0);
    if (next == 0) {
      // 当前目录中没有这个名字：释放当前级后报告整条路径不存在。
      iunlockput(ip);
      return 0;
    }

    // 先由 dirlookup 取得 next 的稳定引用，再释放当前级；这样交接期间
    // 始终至少持有一个有效 inode 引用，不会让正在解析的对象提前回收。
    iunlockput(ip);
    ip = next;
  }

  // skipelem 返回 0 表示整个路径已经解析完。普通 namei 模式下，ip 就是
  // 最终目标；例如路径 "/" 没有普通分量，会直接返回根 inode。
  if (nameiparent) {
    // 父目录模式必须至少存在一个“最后分量”。对于 "/" 或空路径，没有
    // 可交给调用者创建/删除的名字，因此归还起点 inode 引用并返回失败。
    iput(ip);
    return 0;
  }

  // 返回最终 inode 的未锁定引用，所有权交给调用者。
  return ip;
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
