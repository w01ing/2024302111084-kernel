#include "types.h"

/* Lab 6 文件系统、ELF 加载器和 VirtIO 驱动共用的最小内核字符串例程。 */

// 用字节值 c 填充连续 n 字节。
void *
memset(void *dst, int c, uint n)
{
  uchar *p = dst;
  while (n--)
    *p++ = (uchar)c;
  return dst;
}

// 支持源、目标区间重叠的内存复制；重叠且目标靠后时必须反向复制。
void *
memmove(void *dst, const void *src, uint n)
{
  const char *s = src;
  char *d = dst;
  if (s < d && d < s + n) {
    s += n;
    d += n;
    while (n--)
      *--d = *--s;
  } else {
    while (n--)
      *d++ = *s++;
  }
  return dst;
}

// 按无符号字节比较两个定长内存区，首次不同时返回差值。
int
memcmp(const void *a, const void *b, uint n)
{
  const uchar *p = a, *q = b;
  while (n--) {
    if (*p != *q)
      return *p - *q;
    p++;
    q++;
  }
  return 0;
}

// 最多比较 n 字节，并在任一字符串 NUL 结尾处停止。
int
strncmp(const char *p, const char *q, uint n)
{
  while (n > 0 && *p && *p == *q) {
    n--;
    p++;
    q++;
  }
  return n == 0 ? 0 : (uchar)*p - (uchar)*q;
}

// 最多复制 n 字节；源串提前结束时用 NUL 填满剩余目标区间。
char *
strncpy(char *dst, const char *src, int n)
{
  char *start = dst;
  while (n > 0 && (*dst++ = *src++) != 0)
    n--;
  while (n-- > 0)
    *dst++ = 0;
  return start;
}

// 返回不包含末尾 NUL 的字符串长度。
uint
strlen(const char *s)
{
  uint n = 0;
  while (s[n])
    n++;
  return n;
}
