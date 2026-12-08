#include "types.h"

void *
memset(void *dst, int c, uint n)
{
  uchar *p = dst;
  while (n--)
    *p++ = (uchar)c;
  return dst;
}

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

uint
strlen(const char *s)
{
  uint n = 0;
  while (s[n])
    n++;
  return n;
}
