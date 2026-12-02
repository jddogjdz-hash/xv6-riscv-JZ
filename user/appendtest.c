// appendtest: O_APPEND writes larger than one filewrite chunk (3072
// bytes) must land as ONE contiguous piece (PA5 extra credit E2).
// usage: appendtest            run all tests
//        appendtest <name>     run tests whose name starts with <name>

#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fcntl.h"
#include "user/user.h"

#define BIG   8192  // large record: more than two filewrite chunks
#define SMALL 16    // small record
#define NBIG  6     // large records per process
#define NSMALL 200  // small records

static int failures;
static char *curtest;

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      printf("  FAIL %s: line %d: %s\n", curtest, __LINE__, #cond);    \
      failures++;                                                      \
      return;                                                          \
    }                                                                  \
  } while (0)

static char rec[BIG];

// Child: append n records of size sz filled with c (last byte '\n').
static void
appender(char c, int sz, int n)
{
  int fd = open("apt_f", O_WRONLY | O_APPEND);
  if (fd < 0)
    exit(1);
  memset(rec, c, sz);
  rec[sz - 1] = '\n';
  for (int i = 0; i < n; i++)
    if (write(fd, rec, sz) != sz)
      exit(1);
  close(fd);
  exit(0);
}

static char *
readfile(int *len)
{
  struct stat st;
  if (stat("apt_f", &st) < 0)
    return 0;
  char *buf = malloc(st.size + 1);
  int fd = open("apt_f", O_RDONLY);
  int n = 0, r;
  while (n < st.size && (r = read(fd, buf + n, st.size - n)) > 0)
    n += r;
  close(fd);
  *len = n;
  return buf;
}

// Walk the file record by record. A record starts with its fill
// character; its size is known from that character (sizes[c]). Every
// byte of the record must be that character, ending in '\n'. Returns
// the number of records seen of each kind in counts[], or -1 at the
// first torn / split record (and prints where).
static int
parse(char *buf, int len, char *chars, int *sizes, int *counts, int nkinds)
{
  int p = 0;
  while (p < len) {
    int k;
    for (k = 0; k < nkinds; k++)
      if (buf[p] == chars[k])
        break;
    if (k == nkinds) {
      printf("  unexpected byte '%c' at offset %d\n", buf[p], p);
      return -1;
    }
    int sz = sizes[k];
    if (p + sz > len) {
      printf("  record '%c' at %d runs past end of file\n", chars[k], p);
      return -1;
    }
    for (int j = 0; j < sz - 1; j++) {
      if (buf[p + j] != chars[k]) {
        printf("  record '%c' at offset %d is split: byte %d is '%c'\n",
               chars[k], p, j, buf[p + j]);
        return -1;
      }
    }
    if (buf[p + sz - 1] != '\n') {
      printf("  record '%c' at offset %d has no newline\n", chars[k], p);
      return -1;
    }
    counts[k]++;
    p += sz;
  }
  return 0;
}

static void
fresh(void)
{
  unlink("apt_f");
  int fd = open("apt_f", O_CREATE | O_TRUNC | O_WRONLY);
  close(fd);
}

// Two processes each append NBIG records of BIG bytes at once.
static void
big_big(void)
{
  fresh();
  for (int c = 0; c < 2; c++)
    if (fork() == 0)
      appender('A' + c, BIG, NBIG);
  int s1, s2;
  wait(&s1);
  wait(&s2);
  CHECK(s1 == 0 && s2 == 0);
  int len;
  char *buf = readfile(&len);
  CHECK(buf != 0);
  CHECK(len == 2 * NBIG * BIG);
  char chars[2] = {'A', 'B'};
  int sizes[2] = {BIG, BIG}, counts[2] = {0, 0};
  int r = parse(buf, len, chars, sizes, counts, 2);
  free(buf);
  CHECK(r == 0);
  CHECK(counts[0] == NBIG && counts[1] == NBIG);
  unlink("apt_f");
}

// One process appends large records while another appends small ones.
static void
big_small(void)
{
  fresh();
  if (fork() == 0)
    appender('L', BIG, NBIG);
  if (fork() == 0)
    appender('s', SMALL, NSMALL);
  int s1, s2;
  wait(&s1);
  wait(&s2);
  CHECK(s1 == 0 && s2 == 0);
  int len;
  char *buf = readfile(&len);
  CHECK(buf != 0);
  CHECK(len == NBIG * BIG + NSMALL * SMALL);
  char chars[2] = {'L', 's'};
  int sizes[2] = {BIG, SMALL}, counts[2] = {0, 0};
  int r = parse(buf, len, chars, sizes, counts, 2);
  free(buf);
  CHECK(r == 0);
  CHECK(counts[0] == NBIG && counts[1] == NSMALL);
  unlink("apt_f");
}

// Large appends racing an ordinary (non-O_APPEND) writer and a reader
// on the same file. Must finish (no deadlock); appended size must add up.
static void
big_plain(void)
{
  fresh();
  // 64-byte header so the ordinary writer (offset 0, 64 bytes) never
  // extends the file
  int hfd = open("apt_f", O_WRONLY);
  char h[64];
  memset(h, 'P', sizeof(h));
  write(hfd, h, sizeof(h));
  close(hfd);
  for (int c = 0; c < 2; c++)
    if (fork() == 0)
      appender('Q' + c, BIG, NBIG);
  if (fork() == 0) {
    int fd = open("apt_f", O_WRONLY); // ordinary writer, rewrites offset 0
    char x[64];
    memset(x, 'P', sizeof(x));
    for (int i = 0; i < 300; i++) {
      write(fd, x, sizeof(x));
      close(fd);
      fd = open("apt_f", O_WRONLY);
    }
    close(fd);
    exit(0);
  }
  if (fork() == 0) {
    char x[512];
    for (int i = 0; i < 100; i++) {
      int fd = open("apt_f", O_RDONLY);
      while (read(fd, x, sizeof(x)) > 0)
        ;
      close(fd);
    }
    exit(0);
  }
  int s, bad = 0;
  for (int i = 0; i < 4; i++) {
    wait(&s);
    if (s != 0)
      bad = 1;
  }
  CHECK(!bad);
  struct stat st;
  CHECK(stat("apt_f", &st) == 0 && st.size == 64 + 2 * NBIG * BIG);
  unlink("apt_f");
}

struct test {
  void (*f)(void);
  char *name;
} tests[] = {
  {big_big, "big_big"},
  {big_small, "big_small"},
  {big_plain, "big_plain"},
  {0, 0},
};

static int
hasprefix(char *s, char *prefix)
{
  while (*prefix)
    if (*s++ != *prefix++)
      return 0;
  return 1;
}

int
main(int argc, char *argv[])
{
  char *prefix = argc > 1 ? argv[1] : "";
  int ran = 0;
  for (struct test *t = tests; t->name; t++) {
    if (!hasprefix(t->name, prefix))
      continue;
    int before = failures;
    curtest = t->name;
    printf("test %s: ", t->name);
    t->f();
    if (failures == before)
      printf("OK\n");
    ran++;
  }
  if (ran == 0)
    printf("appendtest: no test matches %s\n", prefix);
  else if (failures == 0)
    printf("appendtest: ALL %d TESTS PASSED\n", ran);
  else
    printf("appendtest: %d FAILURE(S)\n", failures);
  exit(failures != 0);
}
