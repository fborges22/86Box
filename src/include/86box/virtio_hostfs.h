/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          A host folder shared with the guest, for the VirtIO 9P and
 *          VirtIO-FS devices (POSIX hosts).
 *
 *          Files are named by their path relative to the shared folder
 *          ("" is the folder itself), always made of components checked
 *          by hostfs_name_ok(). Every operation resolves the path one
 *          component at a time with openat(O_NOFOLLOW), so neither ".."
 *          nor a symbolic link (whatever it points to) leads out of the
 *          folder: links are only ever read, never followed, and the guest
 *          resolves them itself.
 *
 * Authors: Felipe Andrade Allemand Borges
 *
 *          Copyright 2026 Felipe Andrade Allemand Borges.
 */
#ifndef EMU_VIRTIO_HOSTFS_H
#define EMU_VIRTIO_HOSTFS_H

#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>

typedef struct hostfs_t {
    int rootfd;
    int read_only;
} hostfs_t;

/* Linux open(2) flags, as the guest sends them (i386 values). */
#define LINUX_O_ACCMODE   00000003
#define LINUX_O_CREAT     00000100
#define LINUX_O_EXCL      00000200
#define LINUX_O_NOCTTY    00000400
#define LINUX_O_TRUNC     00001000
#define LINUX_O_APPEND    00002000
#define LINUX_O_NONBLOCK  00004000
#define LINUX_O_DSYNC     00010000
#define LINUX_O_DIRECT    00040000
#define LINUX_O_LARGEFILE 00100000
#define LINUX_O_DIRECTORY 00200000
#define LINUX_O_NOFOLLOW  00400000
#define LINUX_O_NOATIME   01000000
#define LINUX_O_CLOEXEC   02000000
#define LINUX_O_SYNC      04010000

/* Linux file types in st_mode, and directory entry types. */
#define LINUX_S_IFMT   0170000
#define LINUX_S_IFSOCK 0140000
#define LINUX_S_IFLNK  0120000
#define LINUX_S_IFREG  0100000
#define LINUX_S_IFBLK  0060000
#define LINUX_S_IFDIR  0040000
#define LINUX_S_IFCHR  0020000
#define LINUX_S_IFIFO  0010000

/* Open the folder; NULL (errno set) if it can't be. */
extern hostfs_t *hostfs_open(const char *root, int read_only);
extern void      hostfs_close(hostfs_t *fs);

/* A directory entry name the guest may use: not empty, ".", "..", and
   without '/'. */
extern int   hostfs_name_ok(const char *name, size_t len);
/* parent + "/" + name (or name when parent is ""); malloc'd. */
extern char *hostfs_join(const char *parent, const char *name, size_t len);
/* The parent of a path ("" for a top-level name and for ""); malloc'd. */
extern char *hostfs_parent(const char *path);

/* These return 0 or a negative Linux errno. */
extern int hostfs_lstat(hostfs_t *fs, const char *path, struct stat *st);
/* Open a file or directory; flags are Linux open flags. Returns a host
   descriptor (>= 0). With LINUX_O_CREAT, mode applies. */
extern int hostfs_openf(hostfs_t *fs, const char *path, uint32_t lflags, uint32_t mode);
extern int hostfs_mkdir(hostfs_t *fs, const char *path, uint32_t mode);
extern int hostfs_mknod(hostfs_t *fs, const char *path, uint32_t lmode, uint64_t rdev);
extern int hostfs_unlink(hostfs_t *fs, const char *path, int dir);
extern int hostfs_rename(hostfs_t *fs, const char *from, const char *to);
extern int hostfs_symlink(hostfs_t *fs, const char *target, const char *path);
extern int hostfs_readlink(hostfs_t *fs, const char *path, char *buf, size_t len);
extern int hostfs_link(hostfs_t *fs, const char *from, const char *to);
extern int hostfs_truncate(hostfs_t *fs, const char *path, uint64_t size);
extern int hostfs_chmod(hostfs_t *fs, const char *path, uint32_t mode);
/* Times: sec/nsec, or nsec = HOSTFS_UTIME_NOW / HOSTFS_UTIME_OMIT. */
#define HOSTFS_UTIME_NOW  ((1l << 30) - 1l)
#define HOSTFS_UTIME_OMIT ((1l << 30) - 2l)
extern int hostfs_utimens(hostfs_t *fs, const char *path, int64_t asec, long ansec, int64_t msec, long mnsec);
typedef struct hostfs_statfs_t {
    uint32_t bsize;
    uint64_t blocks, bfree, bavail, files, ffree, fsid;
    uint32_t namelen;
} hostfs_statfs_t;
extern int hostfs_statfs(hostfs_t *fs, hostfs_statfs_t *out);

/* A host errno as a positive Linux errno. */
extern int hostfs_linux_errno(int e);
/* A host st_mode as a Linux one, and the Linux dirent type (DT_*) of it. */
extern uint32_t hostfs_linux_mode(mode_t m);
extern uint8_t  hostfs_linux_dtype(mode_t m);

#endif /*EMU_VIRTIO_HOSTFS_H*/
