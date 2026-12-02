// mv: rename a file or directory.
//
//   mv old new     rename old to new (files or directories). If new is
//                  an existing directory, old is moved into it as
//                  new/<last component of old>, like Unix mv.
//
// Uses the rename() system call, so each move is one atomic
// operation: after a crash you see either the old name or the new
// one, never both and never neither.

#include "kernel/types.h"
#include "kernel/stat.h"
#include "kernel/fs.h"
#include "user/user.h"

// Last path component of path, ignoring trailing slashes.
static char *
basename(char *path, char *buf)
{
  int n = strlen(path);
  while (n > 1 && path[n - 1] == '/')
    n--;
  int s = n;
  while (s > 0 && path[s - 1] != '/')
    s--;
  if (n - s >= DIRSIZ)
    n = s + DIRSIZ;
  memmove(buf, path + s, n - s);
  buf[n - s] = 0;
  return buf;
}

int
main(int argc, char *argv[])
{
  struct stat sto, stn;
  char *old, *new, target[512], base[DIRSIZ + 1];

  if (argc != 3) {
    fprintf(2, "usage: mv old new\n");
    exit(1);
  }
  old = argv[1];
  new = argv[2];

  if (stat(old, &sto) < 0) {
    fprintf(2, "mv: %s: no such file or directory\n", old);
    exit(1);
  }

  // mv x dir  ->  mv x dir/x   (unless dir already IS x)
  if (stat(new, &stn) == 0 && stn.type == T_DIR && stn.ino != sto.ino) {
    basename(old, base);
    if (strlen(new) + 1 + strlen(base) + 1 > sizeof(target)) {
      fprintf(2, "mv: path too long\n");
      exit(1);
    }
    strcpy(target, new);
    int n = strlen(target);
    if (n > 0 && target[n - 1] != '/')
      target[n++] = '/';
    strcpy(target + n, base);
    new = target;
  }

  if (rename(old, new) < 0) {
    fprintf(2, "mv: cannot move %s to %s\n", old, new);
    exit(1);
  }
  exit(0);
}
