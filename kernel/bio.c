#include "types.h"
#include "defs.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "fs.h"
#include "buf.h"
#include "course_sid.h"

struct {
  struct spinlock lock;
  struct buf buf[LAB6_BUF_SLOTS];
  uint64 clock;
  uint64 fifo_seq;
  uint64 disk_reads;
  uint64 evictions;
  uint64 dirty_writebacks;
  uint last_evicted_block;
  int hand;
} bcache;

static void
touch_locked(struct buf *b, int loaded)
{
  // 调用者必须持有 bcache.lock；一次性维护所有可选替换策略的元数据。
  bcache.clock++;            // 全局时钟递增，作为逻辑时间戳
  b->last_use = bcache.clock; // 记录最近使用时间（LRU 用）
  b->stamp = bcache.clock;    // 记录时间戳（CLOCK/二次机会用）
  b->ref_bit = 1;             // 置位引用位，表示被访问过
  if (loaded) {
    b->seq = ++bcache.fifo_seq; // 首次载入：分配递增序号（FIFO 顺序）
    b->freq = 1;                // 首次载入：访问频次初始化为 1
  } else {
    b->freq++;                  // 再次访问：累加访问频次（LFU 用）
  }
}

static struct buf *
victim_locked(void)
{
  struct buf *best = 0;

  for (int i = 0; i < LAB6_BUF_SLOTS; i++) {
    struct buf *b = &bcache.buf[i];
    if (b->refcnt == 0 && !b->evicting && !b->valid)
      return b;
  }

#if LAB6_REPLACE_POLICY == 2
  for (int passes = 0; passes < 2 * LAB6_BUF_SLOTS; passes++) {
    struct buf *b = &bcache.buf[bcache.hand];
    bcache.hand = (bcache.hand + 1) % LAB6_BUF_SLOTS;

    if (b->refcnt != 0 || b->evicting)
      continue;

    if (b->ref_bit) {
      b->ref_bit = 0;
      continue;
    }

    return b;
  }
#endif

  for (int i = 0; i < LAB6_BUF_SLOTS; i++) {
    struct buf *b = &bcache.buf[i];

    // 被引用（refcnt != 0）说明有进程正在用，不能淘汰；
    // evicting == 1 说明正在被改造成新身份，不能抢。
    if (b->refcnt != 0 || b->evicting)
      continue;

    // 第一个候选，直接记为 best。
    if (!best) {
      best = b;
      continue;
    }

#if LAB6_REPLACE_POLICY == 1
    // FIFO：淘汰最早装入的（seq 最小）。
    // seq 在每次装入新块时递增，所以 seq 小 = 装入得早 = 该淘汰。
    if (b->seq < best->seq)
      best = b;

#elif LAB6_REPLACE_POLICY == 3
    if (b->freq < best->freq ||
        (b->freq == best->freq && b->stamp < best->stamp))
      best = b;

#else
    // 默认策略：LRU，淘汰最久未使用的（last_use 最小）。
    // last_use 在每次命中或装入时更新为当前时间戳。
    // 这里不处理相等情况：如果两个槽位 last_use 相同（极罕见），
    // 保留先遇到的 best，行为确定即可，不需要额外逻辑。
    if (b->last_use < best->last_use)
      best = b;
#endif
  }
  return best;
}

void
binit(void)
{
  // 静态区初值已全零，这里只需建立全局自旋锁和逐槽睡眠锁。
  initlock(&bcache.lock, "bcache");
  for (int i = 0; i < LAB6_BUF_SLOTS; i++)
    initsleeplock(&bcache.buf[i].lock, "buffer");
}

// bget：在块缓存中查找 (dev, blockno) 对应的缓冲区。
static struct buf *
bget(uint dev, uint blockno)
{
  for (;;) {
    acquire(&bcache.lock);

    for (int i = 0; i < LAB6_BUF_SLOTS; i++) {
      struct buf *b = &bcache.buf[i];

      if ((b->valid && b->dev == dev && b->blockno == blockno) ||
          (b->evicting && b->pending_dev == dev &&
           b->pending_blockno == blockno)) {

        if (b->evicting) {
          sleep(b, &bcache.lock);
          release(&bcache.lock);
          goto retry;
        }

        b->refcnt++;

        touch_locked(b, 0);

        release(&bcache.lock);

        acquiresleep(&b->lock);
        return b;
      }
    }

    struct buf *b = victim_locked();
    if (!b) {
      release(&bcache.lock);
      panic("bget: no buffers");
    }

    if (b->valid && b->dirty) {
      bcache.evictions++;           // 统计：发生了一次淘汰
      bcache.dirty_writebacks++;    // 统计：发生了一次脏块写回
      bcache.last_evicted_block = b->blockno;  // 调试：记录被淘汰的块号

      b->evicting = 1;              // 宣布：这个槽位正在被改造成新身份
      b->pending_dev = dev;         // 新目标设备号（占位）
      b->pending_blockno = blockno; // 新目标块号（占位）
      b->refcnt = 1;                // 独占，防止别人淘汰它或加引用

      release(&bcache.lock);

      // 加 b->lock 后再写盘：virtio_disk_rw 会读写 b->data，
      // 必须防止其他进程同时操作这个缓冲区。
      acquiresleep(&b->lock);

      // write = 1：把 b->data 写回 b 的当前身份（旧块的 dev/blockno）。
      // 注意此时 b->dev/b->blockno 还是旧值，pending_* 才是新目标，
      // 所以写回的是旧数据、旧块号，不会把新块内容错写出去。
      virtio_disk_rw(b, 1);
      b->dirty = 0;

      acquire(&bcache.lock);
      b->dev = dev;
      b->blockno = blockno;
      b->valid = 0;
      touch_locked(b, 1);
      release(&bcache.lock);
      return b;
    }

    // 干净牺牲块：无需 I/O，可以直接改为新身份并交给 bread 装入。
    //
    // "干净"指 b->dirty == 0，即内容和磁盘一致（或本来就是无效槽位）。
    // 直接改身份不会丢数据，因为旧内容在磁盘上已经有了。
    if (b->valid) {
      // 统计：被淘汰的是一个曾经有效的干净块。
      bcache.evictions++;
      bcache.last_evicted_block = b->blockno;
    }

    b->evicting = 1;
    b->pending_dev = dev;
    b->pending_blockno = blockno;
    b->dev = dev;
    b->blockno = blockno;
    b->valid = 0;
    b->dirty = 0;
    b->refcnt = 1;
    touch_locked(b, 1);
    release(&bcache.lock);

    // 加 b->lock 后返回，与命中路径一致：
    // 调用者（bread）会在持锁状态下发起 virtio_disk_rw 读盘。
    acquiresleep(&b->lock);
    return b;

retry:
    // goto retry 的落点。空语句，回到 for(;;) 顶部重新扫描。
    ;
  }
}

// bread：从块缓存中读取一个块，必要时从磁盘装入。

struct buf *
bread(uint dev, uint blockno)
{
  // 在块缓存中定位 (dev, blockno)。
  struct buf *b = bget(dev, blockno);

  // valid == 0 表示这个缓冲区的内容还不是磁盘上的真实数据，
  // 需要发起一次磁盘读。
  if (!b->valid) {
    // bget 返回时已持有 b->lock，因此只有当前调用者负责首次装入。
    virtio_disk_rw(b, 0);

    // 读盘完成后，更新 bcache 的元数据。
    // 这些字段（valid、evicting、disk_reads）受 bcache.lock 保护，
    // 而 b->lock 只保护单个 buf 的内容和状态位，
    // 所以这里需要短暂地拿一下 bcache.lock。
    acquire(&bcache.lock);

    // 标记该缓冲区内容已有效，后续 bread 命中时可直接返回，不再读盘。
    b->valid = 1;

    // 清除"正在淘汰"标志。
    // evicting 表示这个槽位正在被回收（可能正在写回磁盘或等待被复用）。
    // 现在数据已经装入、槽位被有效占用，就不再处于淘汰状态。
    // 这是 Lab6/该版本 bcache 为处理回收与并发访问加的标志位。
    b->evicting = 0;

    // 统计磁盘读次数，便于调试和性能观察（bcache.disk_reads 是全局计数器）。
    bcache.disk_reads++;

    wakeup(b);

    release(&bcache.lock);
  }

  return b;
}

void
bwrite(struct buf *b)
{
  // 写盘期间必须独占块数据，避免设备读取缓冲区时内容又被修改。
  if (!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
  b->dirty = 0;
}

void
brelse(struct buf *b)
{
  if (!holdingsleep(&b->lock))   // 断言：调用者确实持有该缓冲区睡眠锁
    panic("brelse");
  releasesleep(&b->lock);        // 释放缓冲区数据锁，允许其他进程访问
  // 先释放数据锁，再在全局锁下减少引用，使槽位重新具备淘汰资格。
  acquire(&bcache.lock);         // 获取 bcache 全局锁，保护引用计数
  if (b->refcnt < 1)             // 断言：引用计数不会下溢
    panic("brelse ref");
  b->refcnt--;                   // 引用减一；归零后该块可被替换策略回收
  release(&bcache.lock);         // 释放全局锁
}

void
bpin(struct buf *b)
{
  // WAL 用额外引用固定脏块，直到提交安装完成才允许缓存淘汰。
  acquire(&bcache.lock);
  b->refcnt++;
  release(&bcache.lock);
}

void
bunpin(struct buf *b)
{
  acquire(&bcache.lock);
  if (b->refcnt < 1)
    panic("bunpin");
  b->refcnt--;
  release(&bcache.lock);
}

void
bio_selftest(void)
{
  // 测试 1：同一块连续读取两次，第二次必须命中缓存而不访问磁盘。
  uint64 reads_before, dirty_before;
  struct buf *b;

  acquire(&bcache.lock);
  reads_before = bcache.disk_reads;
  dirty_before = bcache.dirty_writebacks;
  release(&bcache.lock);

  b = bread(ROOTDEV, 1900);
  brelse(b);
  b = bread(ROOTDEV, 1900);
  brelse(b);
  acquire(&bcache.lock);
  if (bcache.disk_reads != reads_before + 1)
    panic("bio selftest hit");
  release(&bcache.lock);

  // 测试 2：制造一个脏的 LRU 牺牲块，验证淘汰前同步写回。
  b = bread(ROOTDEV, 1901);
  b->data[0] = 0x6a;
  b->dirty = 1;
  brelse(b);
  for (uint block = 1910; block < 1920; block++) {
    b = bread(ROOTDEV, block);
    brelse(b);
  }
  b = bread(ROOTDEV, 1900);
  brelse(b);
  b = bread(ROOTDEV, 1920);
  brelse(b);

  acquire(&bcache.lock);
  if (bcache.last_evicted_block != 1901 ||
      bcache.dirty_writebacks != dirty_before + 1)
    panic("bio selftest lru");
  release(&bcache.lock);
  b = bread(ROOTDEV, 1901);
  if (b->data[0] != 0x6a)
    panic("bio selftest writeback");
  brelse(b);
  printf("lab6 bio selftest: PASS hit=1 dirty_writeback=1 lru_victim=1901\n");
}
