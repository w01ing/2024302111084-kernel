#ifndef KERNEL_DEFS_H
#define KERNEL_DEFS_H

#include "types.h"
#include "riscv.h"

struct buf;
struct file;
struct inode;
struct proc;
struct sleeplock;
struct spinlock;
struct stat;
struct superblock;

void panic(const char *) __attribute__((noreturn));
void printf(const char *, ...);
void *memset(void *, int, uint);
void *memmove(void *, const void *, uint);
int memcmp(const void *, const void *, uint);
int strncmp(const char *, const char *, uint);
char *strncpy(char *, const char *, int);
uint strlen(const char *);

void initlock(struct spinlock *, const char *);
void acquire(struct spinlock *);
void release(struct spinlock *);
int holding(struct spinlock *);
void initsleeplock(struct sleeplock *, char *);
void acquiresleep(struct sleeplock *);
void releasesleep(struct sleeplock *);
int holdingsleep(struct sleeplock *);

struct proc *myproc(void);
void sleep(void *, struct spinlock *);
void wakeup(void *);
void *kalloc(void);
void kfree(void *);
int copyin(void *, uint64, uint64);
int copyout_pt(pagetable_t, uint64, const void *, uint64);
int copyinstr(char *, uint64, uint64);
int uvm_check_range(pagetable_t, uint64, uint64, uint64);

void virtio_disk_init(void);
void virtio_disk_rw(struct buf *, int);
void virtio_disk_intr(void);
void binit(void);
struct buf *bread(uint, uint);
void bwrite(struct buf *);
void brelse(struct buf *);
void bpin(struct buf *);
void bunpin(struct buf *);
void bio_selftest(void);

void initlog(int, struct superblock *);
void begin_op(void);
void end_op(void);
void log_write(struct buf *);
void log_selftest(void);

void fsinit(int);
void iinit(void);
struct inode *ialloc(uint, short);
void iupdate(struct inode *);
struct inode *idup(struct inode *);
void ilock(struct inode *);
void iunlock(struct inode *);
void iput(struct inode *);
void iunlockput(struct inode *);
void itrunc(struct inode *);
void stati(struct inode *, struct stat *);
int readi(struct inode *, int, uint64, uint, uint);
int writei(struct inode *, int, uint64, uint, uint);
int namecmp(const char *, const char *);
struct inode *dirlookup(struct inode *, char *, uint *);
int dirlink(struct inode *, char *, uint);
struct inode *namei(char *);
struct inode *nameiparent(char *, char *);

void fileinit(void);
struct file *filealloc(void);
struct file *filedup(struct file *);
void fileclose(struct file *);
int filestat(struct file *, uint64);
int fileread(struct file *, uint64, int);
int filewrite(struct file *, uint64, int);

int argint(int);
uint64 argaddr(int);
int argstr(int, char *, int);
int console_read(char *, int);
int console_write_raw(const char *, int);
int crash_should_fire(int);
void crash_at(int) __attribute__((noreturn));

#endif
