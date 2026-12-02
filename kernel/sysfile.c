//
// File-system system calls.
// Mostly argument checking, since we don't trust
// user code, and calls into file.c and fs.c.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if (fd < 0 || fd >= NOFILE || (f = myproc()->ofile[fd]) == 0)
    return -1;
  if (pfd)
    *pfd = fd;
  if (pf)
    *pf = f;
  return 0;
}

// Allocate a file descriptor for the given file.
// Takes over file reference from caller on success.
static int
fdalloc(struct file *f)
{
  int fd;
  struct proc *p = myproc();

  for (fd = 0; fd < NOFILE; fd++) {
    if (p->ofile[fd] == 0) {
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if (argfd(0, 0, &f) < 0)
    return -1;
  if ((fd = fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if (argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if (argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st; // user pointer to struct stat

  argaddr(1, &st);
  if (argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ], new[MAXPATH], old[MAXPATH];
  struct inode *dp, *ip;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((ip = namei(old)) == 0) {
    end_op();
    return -1;
  }

  ilock(ip);
  if (ip->type == T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->nlink >= NLINK_MAX) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if ((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  // dp may have been unlinked while we resolved it; linking into an
  // orphaned directory leaks ip (itrunc discards the record without
  // dropping ip->nlink).  create() has the same guard.
  if (dp->nlink == 0) {
    iunlockput(dp);
    goto bad;
  }
  if (dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0) {
    iunlockput(dp);
    goto bad;
  }
  iunlockput(dp);
  iput(ip);

  end_op();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

// Is the directory dp empty except for "." and ".." ?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for (off = 2 * sizeof(de); off < dp->size; off += sizeof(de)) {
    if (readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if (de.inum != 0)
      return 0;
  }
  return 1;
}

uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  char name[DIRSIZ], path[MAXPATH];
  uint off;

  if (argstr(0, path, MAXPATH) < 0)
    return -1;

  begin_op();
  if ((dp = nameiparent(path, name)) == 0) {
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if (namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if ((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if (ip->nlink < 1)
    panic("unlink: nlink < 1");
  if (ip->type == T_DIR && !isdirempty(ip)) {
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if (ip->type == T_DIR) {
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_op();

  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

static struct inode *
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if ((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if (dp->nlink == 0) {
    iunlockput(dp);
    return 0;
  }

  // a new directory's ".." would push dp->nlink past its maximum
  if (type == T_DIR && dp->nlink >= NLINK_MAX) {
    iunlockput(dp);
    return 0;
  }

  if ((ip = dirlookup(dp, name, 0)) != 0) {
    iunlockput(dp);
    ilock(ip);
    if (type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if ((ip = ialloc(dp->dev, type)) == 0) {
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if (type == T_DIR) { // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if (dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if (dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if (type == T_DIR) {
    // now that success is guaranteed:
    dp->nlink++; // for ".."
    iupdate(dp);
  }

  iunlockput(dp);

  return ip;

fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_open(void)
{
  char path[MAXPATH];
  int fd, omode;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if ((n = argstr(0, path, MAXPATH)) < 0)
    return -1;

  begin_op();

  if (omode & O_CREATE) {
    ip = create(path, T_FILE, 0, 0);
    if (ip == 0) {
      end_op();
      return -1;
    }
  } else {
    if ((ip = namei(path)) == 0) {
      end_op();
      return -1;
    }
    ilock(ip);
    if (ip->type == T_DIR && omode != O_RDONLY) {
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if (ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)) {
    iunlockput(ip);
    end_op();
    return -1;
  }

  if ((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0) {
    if (f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if (ip->type == T_DEVICE) {
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);
  f->append = (omode & O_APPEND) != 0;

  if ((omode & O_TRUNC) && ip->type == T_FILE) {
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

uint64
sys_mkdir(void)
{
  char path[MAXPATH];
  struct inode *ip;

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = create(path, T_DIR, 0, 0)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char path[MAXPATH];
  int major, minor;

  begin_op();
  argint(1, &major);
  argint(2, &minor);
  if ((argstr(0, path, MAXPATH)) < 0 ||
      (ip = create(path, T_DEVICE, major, minor)) == 0) {
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_chdir(void)
{
  char path[MAXPATH];
  struct inode *ip;
  struct proc *p = myproc();

  begin_op();
  if (argstr(0, path, MAXPATH) < 0 || (ip = namei(path)) == 0) {
    end_op();
    return -1;
  }
  ilock(ip);
  if (ip->type != T_DIR) {
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  iput(p->cwd);
  end_op();
  p->cwd = ip;
  return 0;
}

uint64
sys_exec(void)
{
  char path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);
  if (argstr(0, path, MAXPATH) < 0) {
    return -1;
  }
  memset(argv, 0, sizeof(argv));
  for (i = 0;; i++) {
    if (i >= NELEM(argv)) {
      goto bad;
    }
    if (fetchaddr(uargv + sizeof(uint64) * i, (uint64 *)&uarg) < 0) {
      goto bad;
    }
    if (uarg == 0) {
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if (argv[i] == 0)
      goto bad;
    if (fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = kexec(path, argv);

  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

bad:
  for (i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);
  return -1;
}

uint64
sys_pipe(void)
{
  uint64 fdarray; // user pointer to array of two integers
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);
  if (pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if ((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0) {
    if (fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if (copyout(p->pagetable, p->sz, fdarray, (char *)&fd0, sizeof(fd0)) < 0 ||
      copyout(p->pagetable, p->sz, fdarray + sizeof(fd0), (char *)&fd1,
              sizeof(fd1)) < 0) {
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}


// ---------------------------------------------------------------- rename
//
// rename(old, new) moves the directory entry old to new in ONE log
// transaction, so after a crash the disk shows either the old name or
// the new one, never both and never neither.
//
// Lock-ordering rule (the PA5 report has the full argument):
//
//   1. renamelock, a global sleeplock, is taken first, BEFORE
//      begin_op(), and held for the whole rename. So at most one
//      rename runs at a time, and the shape of the directory tree
//      (which directory is inside which) can only be changed by the
//      rename that holds it. mkdir and unlink only add or remove
//      leaves, so they never change who is an ancestor of whom.
//   2. Inode locks are taken ancestor before descendant, the order
//      namex (one lock at a time), create and unlink (parent, then
//      child) already use. Concretely:
//        - the two parent directories: if one is an ancestor of the
//          other, the ancestor first; otherwise old's parent first
//          (only the one rename holding renamelock can ever hold two
//          unrelated directories, so any fixed order between them
//          is safe);
//        - then the source inode, then the target inode.
//      Before any of these locks is taken, the checks guarantee that
//      the source is not new's parent or one of its ancestors (that
//      would make a cycle) and that the target is not old's parent
//      or one of its ancestors (rename("d/e/f", "d")), so we never
//      lock an ancestor of an inode we already hold.
//
// Lookups are done first holding one lock at a time (to learn the
// inodes, their types and how they are related), then repeated under
// all the locks. If an entry changed in between (a concurrent unlink
// or create), everything is released and the rename starts over.
// Nothing is written until every check has passed, so every failure
// path leaves the file system unchanged.

static struct sleeplock renamelock;

void
renameinit(void)
{
  initsleeplock(&renamelock, "rename");
}

// Return 1 if directory anc is dp itself or one of dp's ancestors,
// 0 if it is not, and -1 if the walk reached a directory that has
// been removed. Holds one inode lock at a time, like namex, and the
// caller holds no inode locks. The caller holds renamelock, so no
// ".." entry can change during the walk, and every live directory's
// parent stays live (a directory with a subdirectory is not empty,
// so it cannot be unlinked).
static int
isancestor(struct inode *anc, struct inode *dp)
{
  struct inode *ip, *next;
  int r = 0;

  ip = idup(dp);
  for (;;) {
    if (ip == anc) {
      r = 1;
      break;
    }
    if (ip->inum == ROOTINO)
      break;
    ilock(ip);
    if (ip->type != T_DIR || ip->nlink == 0) {
      iunlock(ip);
      r = -1;
      break;
    }
    next = dirlookup(ip, "..", 0);
    iunlock(ip);
    if (next == 0) {
      r = -1;
      break;
    }
    iput(ip);
    ip = next;
  }
  iput(ip);
  return r;
}

// Look up name in directory dp, holding only dp's lock.
static struct inode *
lookup1(struct inode *dp, char *name)
{
  struct inode *ip = 0;

  ilock(dp);
  if (dp->type == T_DIR && dp->nlink > 0)
    ip = dirlookup(dp, name, 0);
  iunlock(dp);
  return ip;
}

// Type of ip, holding only ip's lock. The type of an inode cannot
// change while we hold a reference to it.
static short
itype1(struct inode *ip)
{
  short t;

  ilock(ip);
  t = ip->type;
  iunlock(ip);
  return t;
}

// Write one directory entry (name -> inum) at offset off of dp.
static int
setdirent(struct inode *dp, uint off, char *name, uint inum)
{
  struct dirent de;

  memset(&de, 0, sizeof(de));
  if (name)
    strncpy(de.name, name, DIRSIZ);
  de.inum = inum;
  if (writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    return -1;
  return 0;
}

uint64
sys_rename(void)
{
  char old[MAXPATH], new[MAXPATH], oname[DIRSIZ], nname[DIRSIZ];
  struct inode *odp = 0, *ndp = 0, *ip = 0, *tp = 0, *x;
  struct inode *first = 0, *second = 0;
  uint ooff, noff, dotdot = 0;
  short itype, ttype;
  int r = -1, a, isdir, moving;

  if (argstr(0, old, MAXPATH) < 0 || argstr(1, new, MAXPATH) < 0)
    return -1;

  acquiresleep(&renamelock); // before begin_op: never wait for it inside a transaction
  begin_op();                // ONE transaction for the whole rename

  if ((odp = nameiparent(old, oname)) == 0 || (ndp = nameiparent(new, nname)) == 0)
    goto out;                // a parent does not exist (or path was "/")
  if (namecmp(oname, ".") == 0 || namecmp(oname, "..") == 0 ||
      namecmp(nname, ".") == 0 || namecmp(nname, "..") == 0)
    goto out;
  if (odp->dev != ndp->dev)
    goto out;

retry:
  // ---- Phase 1: look up and check, holding one lock at a time ----
  if ((ip = lookup1(odp, oname)) == 0)
    goto out;                // old does not exist
  tp = lookup1(ndp, nname);  // may be 0: new does not exist
  if (tp == ip) {            // the same name, or two hard links
    r = 0;                   // success, and nothing changes
    goto out;
  }
  itype = itype1(ip);
  isdir = (itype == T_DIR);
  if (tp) {
    ttype = itype1(tp);
    if (isdir != (ttype == T_DIR))
      goto out;              // file onto directory or directory onto file
  }
  if (isdir) {
    // new must not be inside old's own subtree: that would cut a
    // cycle off from the tree. Covers rename("a", "a/b/c") and
    // rename("a", "a/b") (ndp == ip).
    if (isancestor(ip, ndp) != 0)
      goto out;
    // A target directory that is old's parent or above it is not
    // empty, and must never be locked after odp.
    if (tp && isancestor(tp, odp) != 0)
      goto out;
  }
  // (A file target is never anyone's ancestor. A file source onto a
  // directory, e.g. rename("d/e/f", "d"), already failed above on
  // types, before we tried to lock anything.)

  // ---- Phase 2: lock ancestor first, then repeat the lookups ----
  first = odp;
  second = ndp;
  if (odp != ndp) {
    if ((a = isancestor(ndp, odp)) < 0)
      goto out;
    if (a) {                 // new's parent is above old's parent
      first = ndp;
      second = odp;
    }
  }
  ilock(first);
  if (second != first)
    ilock(second);

  if (odp->nlink == 0 || ndp->nlink == 0)
    goto unlock_parents;     // a parent directory was removed meanwhile
  x = dirlookup(odp, oname, &ooff);
  if (x != ip) {             // old's entry changed since phase 1
    if (x == 0)
      goto unlock_parents;   // old was removed: rename fails
    iput(x);
    goto changed;
  }
  iput(x);
  x = dirlookup(ndp, nname, &noff);
  if (x)
    iput(x);
  if (x != tp)               // new appeared, vanished or was replaced
    goto changed;

  ilock(ip);                 // children after both parents
  if (tp)
    ilock(tp);

  // ---- last checks that need the children locked ----
  moving = isdir && odp != ndp;
  if (isdir && tp && !isdirempty(tp))
    goto unlock_all;         // directory onto non-empty directory
#ifdef NLINK_MAX
  if (moving && !tp && ndp->nlink >= NLINK_MAX)
    goto unlock_all;         // ip's ".." would overflow ndp->nlink
#endif
  if (moving) {
    if ((x = dirlookup(ip, "..", &dotdot)) == 0)
      goto unlock_all;
    iput(x);
  }

  // ---- modify: every check has passed ----
  // Add before remove: the only step that can fail (dirlink running
  // out of disk blocks) comes before anything else has changed.
  if (tp == 0) {
    if (dirlink(ndp, nname, ip->inum) < 0)
      goto unlock_all;
  } else {
    // overwrite the target's entry in place: new never disappears
    if (setdirent(ndp, noff, nname, ip->inum) < 0)
      panic("rename: overwrite");
  }
  if (setdirent(odp, ooff, 0, 0) < 0)
    panic("rename: remove");

  if (tp) {
    // The replaced inode loses one link. An empty directory's only
    // link is its name (xv6 does not count "."), so a replaced
    // directory drops to 0, and ndp loses the link from its "..".
    tp->nlink--;
    if (isdir)
      ndp->nlink--;
    iupdate(tp);
  }
  if (moving) {
    // ip's ".." now names its new parent
    if (setdirent(ip, dotdot, "..", ndp->inum) < 0)
      panic("rename: dotdot");
    odp->nlink--;
    ndp->nlink++;
  }
  iupdate(odp);
  if (ndp != odp)
    iupdate(ndp);
  // ip->nlink does not change: one name removed, one name added.
  r = 0;

unlock_all:
  if (tp)
    iunlock(tp);
  iunlock(ip);
unlock_parents:
  if (second != first)
    iunlock(second);
  iunlock(first);
out:
  // If tp lost its last link and has no open descriptors, iput frees
  // it here, inside the same transaction.
  if (tp)
    iput(tp);
  if (ip)
    iput(ip);
  if (odp)
    iput(odp);
  if (ndp)
    iput(ndp);
  end_op();
  releasesleep(&renamelock);
  return r;

changed:
  // Someone changed an entry between phase 1 and phase 2. Nothing
  // has been written; drop everything and start over.
  if (second != first)
    iunlock(second);
  iunlock(first);
  iput(ip);
  ip = 0;
  if (tp)
    iput(tp);
  tp = 0;
  goto retry;
}
