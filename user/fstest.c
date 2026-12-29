#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fcntl.h"
#include "user/user.h"

/*
 * Lab 6 综合回归：覆盖基本读写与 fstat、硬链接/延迟删除、一级间接块、
 * 嵌套目录和非空目录删除保护。任一断言失败即打印具体阶段并退出。
 */

#define BIG (16 * 1024)

static char wbuf[BIG];
static char rbuf[BIG];

static void
fail(const char *what)
{
  printf("fstest FAIL: %s\n", what);
  exit(1);
}

static void
cleanup(void)
{
  unlink("basic");
  unlink("delay-a");
  unlink("delay-b");
  unlink("bigfile");
  unlink("d1/d2/nested");
  unlink("d1/d2");
  unlink("d1");
}

int
main(void)
{
  struct stat st;
  cleanup();

  // 1. 普通文件创建、写入、元数据长度和重新打开读回。
  int fd = open("basic", O_CREATE | O_RDWR | O_TRUNC);
  if (fd < 0 || write(fd, "lab6-basic", 10) != 10 ||
      fstat(fd, &st) < 0 || st.size != 10)
    fail("create/write/fstat");
  close(fd);
  fd = open("basic", O_RDONLY);
  if (fd < 0 || read(fd, rbuf, 10) != 10 ||
      memcmp(rbuf, "lab6-basic", 10) != 0)
    fail("basic reread");
  close(fd);

  // 2. 两个目录硬链接都删除后，已打开 fd 仍持有 inode 到 close。
  fd = open("delay-a", O_CREATE | O_RDWR | O_TRUNC);
  if (fd < 0 || write(fd, "still-open", 10) != 10)
    fail("delayed setup");
  close(fd);
  if (link("delay-a", "delay-b") < 0)
    fail("link");
  fd = open("delay-a", O_RDWR);
  if (fd < 0 || unlink("delay-a") < 0 || unlink("delay-b") < 0)
    fail("unlink open file");
  if (read(fd, rbuf, 10) != 10 || memcmp(rbuf, "still-open", 10) != 0 ||
      write(fd, "!", 1) != 1)
    fail("open inode after unlink");
  close(fd);
  if (open("delay-a", O_RDONLY) >= 0 || open("delay-b", O_RDONLY) >= 0)
    fail("delayed names survived");

  // 3. 16KiB 超过 12 个直接块，强制覆盖一级间接块分配与回收。
  for (int i = 0; i < BIG; i++)
    wbuf[i] = (char)(i * 17 + 3);
  fd = open("bigfile", O_CREATE | O_RDWR | O_TRUNC);
  if (fd < 0 || write(fd, wbuf, BIG) != BIG)
    fail("16K write");
  close(fd);
  fd = open("bigfile", O_RDONLY);
  if (fd < 0 || fstat(fd, &st) < 0 || st.size != BIG ||
      read(fd, rbuf, BIG) != BIG || memcmp(wbuf, rbuf, BIG) != 0)
    fail("16K indirect reread");
  close(fd);
  if (unlink("bigfile") < 0)
    fail("indirect block reclaim");

  // 4. 相对/绝对路径解析、嵌套目录创建以及非空目录删除拒绝。
  if (mkdir("d1") < 0 || chdir("d1") < 0 || mkdir("d2") < 0 ||
      chdir("d2") < 0)
    fail("mkdir/chdir");
  fd = open("nested", O_CREATE | O_RDWR);
  if (fd < 0 || write(fd, "nested", 6) != 6)
    fail("nested create");
  close(fd);
  if (chdir("/") < 0)
    fail("chdir root");
  if (unlink("d1") >= 0)
    fail("non-empty directory unlink accepted");
  if (unlink("d1/d2/nested") < 0 || unlink("d1/d2") < 0 ||
      unlink("d1") < 0)
    fail("nested cleanup");

  unlink("basic");
  printf("fstest PASS: files, links, indirect blocks, directories\n");
  exit(0);
}
