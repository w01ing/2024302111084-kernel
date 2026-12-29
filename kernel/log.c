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
  int n;                       // 本事务不同原位块的数量
  int block[LAB6_LOG_BLOCKS]; // 第 i 个日志数据块对应的原位块号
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
  // 启动恢复只信任经过容量校验的磁盘日志头，防止坏头越界访问。
  struct buf *b = bread(log.dev, log.start);   // 读入磁盘上的日志头块
  struct logheader *lh = (struct logheader *)b->data; // 将缓冲区数据视为日志头结构
  if (lh->n < 0 || lh->n > LAB6_LOG_BLOCKS || lh->n > LOG_PIN_CAP)
    panic("log header");                        // 校验日志项数量，非法则崩溃
  log.lh.n = lh->n;                             // 记录有效日志项数到内存日志头
  for (int i = 0; i < log.lh.n; i++)
    log.lh.block[i] = lh->block[i];             // 逐项拷贝日志块号数组
  brelse(b);                                    // 释放缓冲区引用
}

static void
write_head(void)
{
  // bwrite 同步落盘；当 n>0 时，这次写入就是事务的原子提交点。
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

  // 遍历本次事务写入的每一个块。
  // log.lh.n 是块数，log.lh.block[tail] 是第 tail 个块的真实磁盘块号，
  // 日志槽在 log.start + tail + 1（+1 因为 log.start 是头块，槽从下一块开始）。
  for (int tail = 0; tail < log.lh.n; tail++) {
    // 读日志槽：log.start + tail + 1 是第 tail 个日志槽的块号。
    // lbuf->data 里是事务期间写入的块内容（日志副本）。
    struct buf *lbuf = bread(log.dev, log.start + tail + 1);

    // 读目标块：log.lh.block[tail] 是它在文件系统中的真实块号。
    // dbuf->data 里是原位当前的内容（可能是旧数据，也可能部分已更新）。
    // 读它是为了拿到 buf 结构，后面 memmove 覆盖后 bwrite 写回。
    struct buf *dbuf = bread(log.dev, log.lh.block[tail]);

    // 用日志副本覆盖原位块的内容。
    // 整个 BSIZE 覆盖，不做部分更新——保证"日志里是什么，原位就是什么"。
    memmove(dbuf->data, lbuf->data, BSIZE);

    // 把覆盖后的块写回磁盘原位。
    // bwrite 是"立即写回"，不走日志（因为这就是日志的"落盘"阶段，
    // 再记一次日志就递归了）。
    bwrite(dbuf);

    if (!recovering)
      bunpin(dbuf);

    // 释放两个 buf 的引用（brelse 会解锁 + refcnt--）。
    // 注意顺序：先释放日志槽 buf，再释放原位 buf，没有强制要求，
    // 但保持"读的顺序"对称（先 lbuf 后 dbuf）便于阅读。
    brelse(lbuf);
    brelse(dbuf);

    // 崩溃注入点：正常提交时，装完前 half 个块后模拟崩溃。
    if (!recovering && tail + 1 == half &&
        crash_should_fire(CRASH_INSTALL_HALF))
      crash_at(CRASH_INSTALL_HALF);
  }
}

static void
recover_from_log(void)
{
  // 从日志区读出日志头（log.lh），填进内存里的 log.lh。
  read_head();

  // n > 0 是"有已提交但未完成的事务"的信号。
  if (log.lh.n > 0) {
    // 非零头表示提交点已越过，因此必须完成整笔事务而非部分回滚。
    //
    // 打印重放块数，便于调试和观察崩溃恢复行为。
    printf("recover_from_log: replaying %d blocks\n", log.lh.n);

    // 把日志区里的块内容拷回它们在磁盘上的真实位置。
    install_trans(1);

    // 重放完成后，把内存里的 log.lh.n 清 0。
    // 这表示"这个事务已经处理完毕，日志区可以复用"。
    log.lh.n = 0;

    // 把清空后的日志头写回磁盘。
    write_head();
  }
}

// initlog：初始化日志层。
void
initlog(int dev, struct superblock *sb)
{
  // 校验日志头结构体能否装进一个块。
  if (sizeof(struct logheader) >= BSIZE)
    panic("initlog header");

  // 校验磁盘上的日志区大小和本内核的参数完全一致。
  if (sb->nlog != LAB6_LOG_BLOCKS + 1)
    panic("initlog size");

  // 初始化日志全局锁。
  initlock(&log.lock, "log");

  // 记录日志区起始块号。
  log.start = sb->logstart;

  // 记录日志区大小（块数，含头块）。
  log.size = sb->nlog;

  // 记录日志所在的设备号。
  // 所有日志 I/O（bread/write_head）都用这个 dev 做 bread 的第一个参数。
  // xv6 单盘，恒为 ROOTDEV = 1。
  log.dev = dev;

  // 检查并恢复上次运行留下的未完成事务。
  recover_from_log();
}

// begin_op：开始一个文件系统事务。
void
begin_op(void)
{
  // 获取日志全局锁。
  // 保护 log.committing、log.outstanding、log.lh.n 这几个字段的读写。
  // 注意这是自旋锁，不是 sleep lock：sleep(&log, &log.lock) 需要它。
  acquire(&log.lock);

  // 死循环：检查能不能进，不能进就 sleep，醒来再检查。
  // 每次 sleep 都会释放 log.lock，被唤醒时重新持有，所以循环体是原子的。
  for (;;) {
    if (log.committing) {
      // 提交期间不能再让新系统调用把块加入当前日志头。
      sleep(&log, &log.lock);

    } else if (log.lh.n + (log.outstanding + 1) * OP_MAX_BLOCKS >
               LOG_PIN_CAP) {
      // 为新操作预留其最坏块数，避免运行到一半才耗尽日志/缓存槽位。
      sleep(&log, &log.lock);

    } else {
      // 能进：预留成功，登记一个在途事务。
      log.outstanding++;

      // 释放日志锁，返回调用者。
      // 从这一刻起，调用者可以安全地开始修改文件系统（ilock/writei/
      // log_write 等），因为预算已经预留，不会中途因日志满而无法提交。
      release(&log.lock);
      return;
    }
  }
}

static void
write_log(void)
{
  // 先把所有被固定的原位缓存块复制到连续日志数据区。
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
  write_log();//日志数据块落盘
  if (crash_should_fire(CRASH_LOG_WRITTEN))
    crash_at(CRASH_LOG_WRITTEN);
  write_head(); // 提交点：从此以后恢复代码必须重放，而不能丢弃事务。
  if (crash_should_fire(CRASH_HEADER_DONE))
    crash_at(CRASH_HEADER_DONE);
  install_trans(0); // 把已提交内容安装到真实文件系统位置并解除固定。
  if (crash_should_fire(CRASH_INSTALL_DONE))
    crash_at(CRASH_INSTALL_DONE);
  log.lh.n = 0;
  write_head(); // 清零磁盘头，表示该事务已经完整安装。
}

void
end_op(void)
{
  int do_commit = 0;

  acquire(&log.lock);  // 获取日志锁

  // 状态非法：正在提交中，或没有进行中的操作
  if (log.committing || log.outstanding < 1)
    panic("end_op");

  // 结束一个文件系统操作，递减事务计数
  log.outstanding--;

  // 最后一个操作负责提交本批次吸收的全部修改
  if (log.outstanding == 0) {
    log.committing = 1;  // 标记提交中，防止其他操作并发进入
    do_commit = 1;
  } else {
    // 还有操作未结束，唤醒等待者
    wakeup(&log);
  }

  release(&log.lock);  // 释放日志锁，避免持锁做慢速提交

  if (do_commit) {
    commit();  // 执行写日志、提交、回写磁盘等原子提交流程

    acquire(&log.lock);
    log.committing = 0;  // 清除提交中标志
    wakeup(&log);        // 唤醒等待提交完成的进程
    release(&log.lock);
  }
}

// 把缓存块 b 登记到当前事务的日志中。
// 这里只登记块号并标脏；真正的日志数据写入在 commit 阶段完成。
void
log_write(struct buf *b)
{
  acquire(&log.lock);  // 获取日志全局锁，保护日志头和登记表

  // 必须处于事务中，否则不允许写日志
  if (log.outstanding < 1)
    panic("log_write outside trans");

  int i;

  // 查找该块是否已在本事务日志中登记过
  for (i = 0; i < log.lh.n; i++)
    if (log.lh.block[i] == (int)b->blockno)
      break;

  // 首次出现才登记；同一块多次修改只记一次
  if (i == log.lh.n) {
    // 日志块数超限则 panic
    if (log.lh.n >= LAB6_LOG_BLOCKS || log.lh.n >= LOG_PIN_CAP)
      panic("too big a transaction");

    // 登记块号并递增计数
    log.lh.block[log.lh.n++] = b->blockno;

    // 固定该块，提交前禁止淘汰，保证日志先于数据落盘
    bpin(b);
  }

  // 标记缓存块已修改
  b->dirty = 1;

  release(&log.lock);  // 释放日志锁
}

void
log_selftest(void)
{
  // 同一事务连续写同一块 5 次，日志头只能新增一个槽位且最终值为 4。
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
