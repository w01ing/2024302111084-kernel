#include "types.h"
#include "defs.h"
#include "param.h"
#include "spinlock.h"
#include "fs.h"
#include "buf.h"
#include "course_sid.h"

#define LOG_PIN_CAP \
  ((LAB6_BUF_SLOTS - 3 < LAB6_LOG_BLOCKS) ? \
   (LAB6_BUF_SLOTS - 3) : LAB6_LOG_BLOCKS)
#define OP_MAX_BLOCKS \
  ((LOG_PIN_CAP < MAXOPBLOCKS) ? LOG_PIN_CAP : MAXOPBLOCKS)

#define CRASH_LOG_WRITING  1
#define CRASH_LOG_WRITTEN  2
#define CRASH_HEADER_DONE  3
#define CRASH_INSTALL_HALF 4
#define CRASH_INSTALL_DONE 5

struct logheader {
  int n;
  int block[LAB6_LOG_BLOCKS];
};

static struct {
  struct spinlock lock;
  int start;
  int size;
  int dev;
  int outstanding;
  int committing;
  struct logheader lh;
} log;

static void
read_head(void)
{
  struct buf *b = bread(log.dev, log.start);
  struct logheader *lh = (struct logheader *)b->data;
  if (lh->n < 0 || lh->n > LAB6_LOG_BLOCKS || lh->n > LOG_PIN_CAP)
    panic("log header");
  log.lh.n = lh->n;
  for (int i = 0; i < log.lh.n; i++)
    log.lh.block[i] = lh->block[i];
  brelse(b);
}

static void
write_head(void)
{
  struct buf *b = bread(log.dev, log.start);
  struct logheader *hb = (struct logheader *)b->data;
  hb->n = log.lh.n;
  for (int i = 0; i < log.lh.n; i++)
    hb->block[i] = log.lh.block[i];
  bwrite(b);
  brelse(b);
}

static void
install_trans(int recovering)
{
  int half = (log.lh.n + 1) / 2;
  for (int tail = 0; tail < log.lh.n; tail++) {
    struct buf *lbuf = bread(log.dev, log.start + tail + 1);
    struct buf *dbuf = bread(log.dev, log.lh.block[tail]);
    memmove(dbuf->data, lbuf->data, BSIZE);
    bwrite(dbuf);
    if (!recovering)
      bunpin(dbuf);
    brelse(lbuf);
    brelse(dbuf);
    if (!recovering && tail + 1 == half &&
        crash_should_fire(CRASH_INSTALL_HALF))
      crash_at(CRASH_INSTALL_HALF);
  }
}

static void
recover_from_log(void)
{
  read_head();
  if (log.lh.n > 0) {
    printf("recover_from_log: replaying %d blocks\n", log.lh.n);
    install_trans(1);
    log.lh.n = 0;
    write_head();
  }
}

void
initlog(int dev, struct superblock *sb)
{
  if (sizeof(struct logheader) >= BSIZE)
    panic("initlog header");
  if (sb->nlog != LAB6_LOG_BLOCKS + 1)
    panic("initlog size");
  initlock(&log.lock, "log");
  log.start = sb->logstart;
  log.size = sb->nlog;
  log.dev = dev;
  recover_from_log();
}

void
begin_op(void)
{
  acquire(&log.lock);
  for (;;) {
    if (log.committing) {
      sleep(&log, &log.lock);
    } else if (log.lh.n + (log.outstanding + 1) * OP_MAX_BLOCKS >
               LOG_PIN_CAP) {
      sleep(&log, &log.lock);
    } else {
      log.outstanding++;
      release(&log.lock);
      return;
    }
  }
}

static void
write_log(void)
{
  int half = (log.lh.n + 1) / 2;
  for (int tail = 0; tail < log.lh.n; tail++) {
    struct buf *to = bread(log.dev, log.start + tail + 1);
    struct buf *from = bread(log.dev, log.lh.block[tail]);
    memmove(to->data, from->data, BSIZE);
    bwrite(to);
    brelse(from);
    brelse(to);
    if (tail + 1 == half && crash_should_fire(CRASH_LOG_WRITING))
      crash_at(CRASH_LOG_WRITING);
  }
}

static void
commit(void)
{
  if (log.lh.n == 0)
    return;
  write_log();
  if (crash_should_fire(CRASH_LOG_WRITTEN))
    crash_at(CRASH_LOG_WRITTEN);
  write_head();
  if (crash_should_fire(CRASH_HEADER_DONE))
    crash_at(CRASH_HEADER_DONE);
  install_trans(0);
  if (crash_should_fire(CRASH_INSTALL_DONE))
    crash_at(CRASH_INSTALL_DONE);
  log.lh.n = 0;
  write_head();
}

void
end_op(void)
{
  int do_commit = 0;
  acquire(&log.lock);
  if (log.committing || log.outstanding < 1)
    panic("end_op");
  log.outstanding--;
  if (log.outstanding == 0) {
    log.committing = 1;
    do_commit = 1;
  } else {
    wakeup(&log);
  }
  release(&log.lock);

  if (do_commit) {
    commit();
    acquire(&log.lock);
    log.committing = 0;
    wakeup(&log);
    release(&log.lock);
  }
}

void
log_write(struct buf *b)
{
  acquire(&log.lock);
  if (log.outstanding < 1)
    panic("log_write outside trans");
  int i;
  for (i = 0; i < log.lh.n; i++)
    if (log.lh.block[i] == (int)b->blockno)
      break;
  if (i == log.lh.n) {
    if (log.lh.n >= LAB6_LOG_BLOCKS || log.lh.n >= LOG_PIN_CAP)
      panic("too big a transaction");
    log.lh.block[log.lh.n++] = b->blockno;
    bpin(b);
  }
  b->dirty = 1;
  release(&log.lock);
}

void
log_selftest(void)
{
  begin_op();
  struct buf *b = bread(ROOTDEV, 1902);
  acquire(&log.lock);
  int before = log.lh.n;
  release(&log.lock);
  for (int i = 0; i < 5; i++) {
    b->data[0] = (uchar)i;
    log_write(b);
  }
  acquire(&log.lock);
  int absorbed = log.lh.n - before;
  release(&log.lock);
  brelse(b);
  if (absorbed != 1)
    panic("log selftest absorb");
  end_op();

  b = bread(ROOTDEV, 1902);
  if (b->data[0] != 4)
    panic("log selftest commit");
  brelse(b);
  printf("lab6 log selftest: PASS writes=5 slots=1 final=4\n");
}
