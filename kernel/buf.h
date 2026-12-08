#ifndef BUF_H
#define BUF_H

#include "types.h"
#include "sleeplock.h"
#include "fs.h"

struct buf {
  int valid;
  int disk;
  int dirty;
  uint dev;
  uint blockno;
  uint refcnt;
  struct sleeplock lock;
  uchar data[BSIZE];
  uint64 last_use;
  uint64 seq;
  uint64 freq;
  uint64 stamp;
  int ref_bit;
  int evicting;
  uint pending_dev;
  uint pending_blockno;
};

#endif
