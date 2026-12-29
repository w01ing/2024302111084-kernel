#ifndef BUF_H
#define BUF_H

#include "types.h"
#include "sleeplock.h"
#include "fs.h"

struct buf {
  int valid;                 // data 是否已经从磁盘读入并可供上层使用
  int disk;                  // VirtIO 请求是否仍在设备侧执行
  int dirty;                 // 内存内容已修改、淘汰前必须写回
  uint dev;                  // 当前缓存块所属设备
  uint blockno;              // 当前缓存的磁盘块号
  uint refcnt;               // 使用者与日志固定引用之和；非零时不可淘汰
  struct sleeplock lock;     // 保护 data，并允许持锁等待磁盘中断
  uchar data[BSIZE];         // 一个完整磁盘逻辑块的数据

  // 以下字段由 bcache.lock 保护，用于四种可选替换策略。
  uint64 last_use;           // LRU：最近一次命中或装入的逻辑时钟
  uint64 seq;                // FIFO：首次装入该身份时的序号
  uint64 freq;               // LFU：当前块身份的命中次数
  uint64 stamp;              // LFU 次数相同时的时间顺序
  int ref_bit;               // CLOCK：最近访问位

  // 淘汰/装入期间保留“正在装入的新身份”，防止并发生成同块双副本。
  int evicting;
  uint pending_dev;
  uint pending_blockno;
};

#endif
