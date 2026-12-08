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
  bcache.clock++;
  b->last_use = bcache.clock;
  b->stamp = bcache.clock;
  b->ref_bit = 1;
  if (loaded) {
    b->seq = ++bcache.fifo_seq;
    b->freq = 1;
  } else {
    b->freq++;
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
    if (b->refcnt != 0 || b->evicting)
      continue;
    if (!best) {
      best = b;
      continue;
    }
#if LAB6_REPLACE_POLICY == 1
    if (b->seq < best->seq)
      best = b;
#elif LAB6_REPLACE_POLICY == 3
    if (b->freq < best->freq ||
        (b->freq == best->freq && b->stamp < best->stamp))
      best = b;
#else
    if (b->last_use < best->last_use)
      best = b;
#endif
  }
  return best;
}

void
binit(void)
{
  initlock(&bcache.lock, "bcache");
  for (int i = 0; i < LAB6_BUF_SLOTS; i++)
    initsleeplock(&bcache.buf[i].lock, "buffer");
}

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
      bcache.evictions++;
      bcache.dirty_writebacks++;
      bcache.last_evicted_block = b->blockno;
      b->evicting = 1;
      b->pending_dev = dev;
      b->pending_blockno = blockno;
      b->refcnt = 1;
      release(&bcache.lock);

      acquiresleep(&b->lock);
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

    if (b->valid) {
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
    acquiresleep(&b->lock);
    return b;

retry:
    ;
  }
}

struct buf *
bread(uint dev, uint blockno)
{
  struct buf *b = bget(dev, blockno);
  if (!b->valid) {
    virtio_disk_rw(b, 0);
    acquire(&bcache.lock);
    b->valid = 1;
    b->evicting = 0;
    bcache.disk_reads++;
    wakeup(b);
    release(&bcache.lock);
  }
  return b;
}

void
bwrite(struct buf *b)
{
  if (!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
  b->dirty = 0;
}

void
brelse(struct buf *b)
{
  if (!holdingsleep(&b->lock))
    panic("brelse");
  releasesleep(&b->lock);
  acquire(&bcache.lock);
  if (b->refcnt < 1)
    panic("brelse ref");
  b->refcnt--;
  release(&bcache.lock);
}

void
bpin(struct buf *b)
{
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
