/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          A host folder shared with the guest (see virtio_hostfs.h).
 *
 * Authors: Felipe Andrade Allemand Borges
 *
 *          Copyright 2026 Felipe Andrade Allemand Borges.
 */
#ifndef _WIN32
#    ifndef _GNU_SOURCE
#        define _GNU_SOURCE
#    endif
#    include <errno.h>
#    include <fcntl.h>
#    include <stdint.h>
#    include <stdio.h>
#    include <stdlib.h>
#    include <string.h>
#    include <sys/stat.h>
#    include <sys/statvfs.h>
#    include <sys/time.h>
#    include <sys/types.h>
#    include <unistd.h>
#    include <86box/virtio_hostfs.h>

#    ifndef O_CLOEXEC
#        define O_CLOEXEC 0
#    endif
#    ifndef O_DIRECTORY
#        define O_DIRECTORY 0
#    endif

int
hostfs_linux_errno(int e)
{
    /* Linux and the BSDs share the low numbers (up to 34); the rest
       differ on macOS and the BSDs. */
    switch (e) {
        case EPERM: return 1;
        case ENOENT: return 2;
        case EIO: return 5;
        case ENXIO: return 6;
        case E2BIG: return 7;
        case EBADF: return 9;
        case EAGAIN: return 11;
        case ENOMEM: return 12;
        case EACCES: return 13;
        case EFAULT: return 14;
        case EBUSY: return 16;
        case EEXIST: return 17;
        case EXDEV: return 18;
        case ENODEV: return 19;
        case ENOTDIR: return 20;
        case EISDIR: return 21;
        case EINVAL: return 22;
        case ENFILE: return 23;
        case EMFILE: return 24;
        case ETXTBSY: return 26;
        case EFBIG: return 27;
        case ENOSPC: return 28;
        case ESPIPE: return 29;
        case EROFS: return 30;
        case EMLINK: return 31;
        case ERANGE: return 34;
        case EDEADLK: return 35;
        case ENAMETOOLONG: return 36;
        case ENOLCK: return 37;
        case ENOSYS: return 38;
        case ENOTEMPTY: return 39;
        case ELOOP: return 40;
#    ifdef ENODATA
        case ENODATA: return 61;
#    endif
#    if defined(ENOATTR) && (!defined(ENODATA) || (ENOATTR != ENODATA))
        case ENOATTR: return 61;
#    endif
        case EOVERFLOW: return 75;
        case ENOTSUP: return 95;
#    if defined(EOPNOTSUPP) && (EOPNOTSUPP != ENOTSUP)
        case EOPNOTSUPP: return 95;
#    endif
#    ifdef EDQUOT
        case EDQUOT: return 122;
#    endif
        default: return 5; /* EIO */
    }
}

uint32_t
hostfs_linux_mode(mode_t m)
{
    uint32_t t;

    switch (m & S_IFMT) {
        case S_IFDIR: t = LINUX_S_IFDIR; break;
        case S_IFLNK: t = LINUX_S_IFLNK; break;
        case S_IFCHR: t = LINUX_S_IFCHR; break;
        case S_IFBLK: t = LINUX_S_IFBLK; break;
        case S_IFIFO: t = LINUX_S_IFIFO; break;
        case S_IFSOCK: t = LINUX_S_IFSOCK; break;
        default: t = LINUX_S_IFREG; break;
    }

    return t | (m & 07777);
}

uint8_t
hostfs_linux_dtype(mode_t m)
{
    return (uint8_t) ((hostfs_linux_mode(m) & LINUX_S_IFMT) >> 12);
}

static int
neg_errno(void)
{
    return -hostfs_linux_errno(errno);
}

hostfs_t *
hostfs_open(const char *root, int read_only)
{
    hostfs_t   *fs;
    int         fd;
    struct stat st;

    fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    if ((fstat(fd, &st) != 0) || !S_ISDIR(st.st_mode)) {
        close(fd);
        errno = ENOTDIR;
        return NULL;
    }

    fs            = calloc(1, sizeof(hostfs_t));
    fs->rootfd    = fd;
    fs->read_only = read_only;

    return fs;
}

void
hostfs_close(hostfs_t *fs)
{
    if (fs == NULL)
        return;

    close(fs->rootfd);
    free(fs);
}

int
hostfs_name_ok(const char *name, size_t len)
{
    if ((len == 0) || (len > 255))
        return 0;
    if ((len == 1) && (name[0] == '.'))
        return 0;
    if ((len == 2) && (name[0] == '.') && (name[1] == '.'))
        return 0;
    for (size_t i = 0; i < len; i++) {
        if ((name[i] == '/') || (name[i] == '\0'))
            return 0;
    }

    return 1;
}

char *
hostfs_join(const char *parent, const char *name, size_t len)
{
    size_t plen = strlen(parent);
    char  *p    = malloc(plen + 1 + len + 1);

    if (plen) {
        memcpy(p, parent, plen);
        p[plen++] = '/';
    }
    memcpy(p + plen, name, len);
    p[plen + len] = '\0';

    return p;
}

char *
hostfs_parent(const char *path)
{
    const char *slash = strrchr(path, '/');
    size_t      len   = slash ? (size_t) (slash - path) : 0;
    char       *p     = malloc(len + 1);

    memcpy(p, path, len);
    p[len] = '\0';

    return p;
}

/* Open the directory holding the last component of `path`, walking from
   the root without following links, and point *last at that component
   ("." for the root itself). The returned descriptor is the caller's. */
static int
resolve(hostfs_t *fs, const char *path, const char **last)
{
    int         dfd = dup(fs->rootfd);
    const char *p   = path;
    char        comp[256];

    if (dfd < 0)
        return neg_errno();

    if (path[0] == '\0') {
        *last = ".";
        return dfd;
    }

    for (;;) {
        const char *slash = strchr(p, '/');
        size_t      len;
        int         nfd;

        if (slash == NULL) {
            *last = p;
            return dfd;
        }

        len = (size_t) (slash - p);
        if (!hostfs_name_ok(p, len)) {
            close(dfd);
            return -22; /* EINVAL */
        }
        memcpy(comp, p, len);
        comp[len] = '\0';

        nfd = openat(dfd, comp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(dfd);
        if (nfd < 0)
            return neg_errno();
        dfd = nfd;
        p   = slash + 1;
    }
}

#    define RESOLVE(fs, path, dfd, last)          \
        do {                                      \
            dfd = resolve(fs, path, &last);       \
            if (dfd < 0)                          \
                return dfd;                       \
        } while (0)

#    define WRITABLE(fs)          \
        do {                      \
            if ((fs)->read_only)  \
                return -30;       \
        } while (0)

int
hostfs_lstat(hostfs_t *fs, const char *path, struct stat *st)
{
    const char *last;
    int         dfd;
    int         ret;

    RESOLVE(fs, path, dfd, last);
    ret = fstatat(dfd, last, st, AT_SYMLINK_NOFOLLOW) ? neg_errno() : 0;
    close(dfd);

    return ret;
}

static int
host_open_flags(uint32_t l)
{
    int f = 0;

    switch (l & LINUX_O_ACCMODE) {
        case 0: f = O_RDONLY; break;
        case 1: f = O_WRONLY; break;
        default: f = O_RDWR; break;
    }
    if (l & LINUX_O_CREAT)
        f |= O_CREAT;
    if (l & LINUX_O_EXCL)
        f |= O_EXCL;
    if (l & LINUX_O_TRUNC)
        f |= O_TRUNC;
    if (l & LINUX_O_APPEND)
        f |= O_APPEND;
    if (l & LINUX_O_DIRECTORY)
        f |= O_DIRECTORY;
#    ifdef O_DSYNC
    if (l & LINUX_O_DSYNC)
        f |= O_DSYNC;
#    endif
    if ((l & LINUX_O_SYNC) == LINUX_O_SYNC)
        f |= O_SYNC;

    /* Never follow a link (the guest resolves them), never block on a
       FIFO, never give the guest a controlling terminal. */
    return f | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC;
}

int
hostfs_openf(hostfs_t *fs, const char *path, uint32_t lflags, uint32_t mode)
{
    const char *last;
    int         dfd;
    int         fd;

    if (fs->read_only && (((lflags & LINUX_O_ACCMODE) != 0) || (lflags & (LINUX_O_CREAT | LINUX_O_TRUNC))))
        return -30; /* EROFS */

    RESOLVE(fs, path, dfd, last);
    fd = openat(dfd, last, host_open_flags(lflags), (mode_t) (mode & 07777));
    if (fd < 0)
        fd = neg_errno();
    close(dfd);

    if (fd >= 0) {
        /* O_NONBLOCK was only for the open itself. */
        int fl = fcntl(fd, F_GETFL);

        if (fl >= 0)
            fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    }

    return fd;
}

int
hostfs_mkdir(hostfs_t *fs, const char *path, uint32_t mode)
{
    const char *last;
    int         dfd;
    int         ret;

    WRITABLE(fs);
    RESOLVE(fs, path, dfd, last);
    ret = mkdirat(dfd, last, (mode_t) (mode & 07777)) ? neg_errno() : 0;
    close(dfd);

    return ret;
}

int
hostfs_mknod(hostfs_t *fs, const char *path, uint32_t lmode, uint64_t rdev)
{
    const char *last;
    int         dfd;
    int         ret;

    WRITABLE(fs);
    (void) rdev;

    switch (lmode & LINUX_S_IFMT) {
        case LINUX_S_IFREG:
            RESOLVE(fs, path, dfd, last);
            ret = openat(dfd, last, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, (mode_t) (lmode & 07777));
            ret = (ret < 0) ? neg_errno() : (close(ret), 0);
            close(dfd);
            return ret;
        case LINUX_S_IFIFO:
            RESOLVE(fs, path, dfd, last);
            ret = mkfifoat(dfd, last, (mode_t) (lmode & 07777)) ? neg_errno() : 0;
            close(dfd);
            return ret;
        default:
            /* No device nodes or sockets on the host's behalf. */
            return -1; /* EPERM */
    }
}

int
hostfs_unlink(hostfs_t *fs, const char *path, int dir)
{
    const char *last;
    int         dfd;
    int         ret;

    WRITABLE(fs);
    if (path[0] == '\0')
        return -16; /* EBUSY: not the shared folder itself */
    RESOLVE(fs, path, dfd, last);
    ret = unlinkat(dfd, last, dir ? AT_REMOVEDIR : 0) ? neg_errno() : 0;
    close(dfd);

    return ret;
}

int
hostfs_rename(hostfs_t *fs, const char *from, const char *to)
{
    const char *l1;
    const char *l2;
    int         d1;
    int         d2;
    int         ret;

    WRITABLE(fs);
    if ((from[0] == '\0') || (to[0] == '\0'))
        return -16;
    RESOLVE(fs, from, d1, l1);
    d2 = resolve(fs, to, &l2);
    if (d2 < 0) {
        close(d1);
        return d2;
    }
    ret = renameat(d1, l1, d2, l2) ? neg_errno() : 0;
    close(d1);
    close(d2);

    return ret;
}

int
hostfs_symlink(hostfs_t *fs, const char *target, const char *path)
{
    const char *last;
    int         dfd;
    int         ret;

    WRITABLE(fs);
    RESOLVE(fs, path, dfd, last);
    ret = symlinkat(target, dfd, last) ? neg_errno() : 0;
    close(dfd);

    return ret;
}

int
hostfs_readlink(hostfs_t *fs, const char *path, char *buf, size_t len)
{
    const char *last;
    int         dfd;
    ssize_t     n;

    RESOLVE(fs, path, dfd, last);
    n = readlinkat(dfd, last, buf, len);
    close(dfd);

    return (n < 0) ? neg_errno() : (int) n;
}

int
hostfs_link(hostfs_t *fs, const char *from, const char *to)
{
    const char *l1;
    const char *l2;
    int         d1;
    int         d2;
    int         ret;

    WRITABLE(fs);
    RESOLVE(fs, from, d1, l1);
    d2 = resolve(fs, to, &l2);
    if (d2 < 0) {
        close(d1);
        return d2;
    }
    ret = linkat(d1, l1, d2, l2, 0) ? neg_errno() : 0;
    close(d1);
    close(d2);

    return ret;
}

int
hostfs_truncate(hostfs_t *fs, const char *path, uint64_t size)
{
    int fd;
    int ret;

    WRITABLE(fs);
    fd = hostfs_openf(fs, path, 1 /* O_WRONLY */, 0);
    if (fd < 0)
        return fd;
    ret = ftruncate(fd, (off_t) size) ? neg_errno() : 0;
    close(fd);

    return ret;
}

int
hostfs_chmod(hostfs_t *fs, const char *path, uint32_t mode)
{
    const char *last;
    int         dfd;
    int         ret;
    struct stat st;

    WRITABLE(fs);
    RESOLVE(fs, path, dfd, last);
    /* fchmodat() would follow a link: links have no mode of their own. */
    if (fstatat(dfd, last, &st, AT_SYMLINK_NOFOLLOW))
        ret = neg_errno();
    else if (S_ISLNK(st.st_mode))
        ret = 0;
    else
        ret = fchmodat(dfd, last, (mode_t) (mode & 07777), 0) ? neg_errno() : 0;
    close(dfd);

    return ret;
}

int
hostfs_utimens(hostfs_t *fs, const char *path, int64_t asec, long ansec, int64_t msec, long mnsec)
{
    const char     *last;
    int             dfd;
    int             ret;
    struct timespec ts[2];

    WRITABLE(fs);
    ts[0].tv_sec  = (time_t) asec;
    ts[0].tv_nsec = (ansec == HOSTFS_UTIME_NOW) ? UTIME_NOW : ((ansec == HOSTFS_UTIME_OMIT) ? UTIME_OMIT : ansec);
    ts[1].tv_sec  = (time_t) msec;
    ts[1].tv_nsec = (mnsec == HOSTFS_UTIME_NOW) ? UTIME_NOW : ((mnsec == HOSTFS_UTIME_OMIT) ? UTIME_OMIT : mnsec);

    RESOLVE(fs, path, dfd, last);
    ret = utimensat(dfd, last, ts, AT_SYMLINK_NOFOLLOW) ? neg_errno() : 0;
    close(dfd);

    return ret;
}

int
hostfs_statfs(hostfs_t *fs, hostfs_statfs_t *out)
{
    struct statvfs sv;

    if (fstatvfs(fs->rootfd, &sv))
        return neg_errno();

    out->bsize   = (uint32_t) (sv.f_frsize ? sv.f_frsize : sv.f_bsize);
    out->blocks  = sv.f_blocks;
    out->bfree   = sv.f_bfree;
    out->bavail  = sv.f_bavail;
    out->files   = sv.f_files;
    out->ffree   = sv.f_ffree;
    out->fsid    = sv.f_fsid;
    out->namelen = (uint32_t) sv.f_namemax;

    return 0;
}

#endif /* !_WIN32 */
