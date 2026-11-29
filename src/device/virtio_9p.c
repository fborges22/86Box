/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO 9P transport (the "9P transport" device, ID 9) with a
 *          9P2000.L and 9P2000.u file server: a host folder shared with
 *          the guest, which Linux mounts with
 *
 *              mount -t 9p -o trans=virtio,version=9p2000.L <tag> <dir>
 *
 *          and NetBSD (9P2000.u) with mount_9p -cu /dev/vio9p0 <dir>.
 *
 *          One request queue: each request is a T-message in its readable
 *          part and room for the R-message in its writable part; requests
 *          are served synchronously when the queue is notified.
 *
 *          Files are reached as the user running 86Box (QEMU's
 *          "security_model=none"): ownership changes are accepted and
 *          ignored, the guest sees the host's owners and permissions. No
 *          extended attributes, no locks between guests (TLOCK always
 *          succeeds), no device nodes.
 *
 * Authors: Felipe Andrade Allemand Borges
 *
 *          Copyright 2026 Felipe Andrade Allemand Borges.
 */
#include <86box/virtio.h> /* VIRTIO_HOST_POSIX */
#ifdef VIRTIO_HOST_POSIX
#    ifndef _GNU_SOURCE
#        define _GNU_SOURCE
#    endif
#    include <dirent.h>
#    include <errno.h>
#    include <fcntl.h>
#    include <stdarg.h>
#    include <stdint.h>
#    include <stdio.h>
#    include <stdlib.h>
#    include <string.h>
#    include <sys/stat.h>
#    include <sys/types.h>
#    include <unistd.h>
#    define HAVE_STDARG_H
#    include <86box/86box.h>
#    include <86box/io.h>
#    include <86box/mem.h>
#    include <86box/pci.h>
#    include <86box/device.h>
#    include <86box/plat.h>
#    include <86box/plat_unused.h>
#    include <86box/virtio.h>
#    include <86box/virtio_hostfs.h>

#    define VIRTIO_9P_MOUNT_TAG 0

#    define P9_MSIZE_MAX (512 * 1024)
#    define P9_HDR       7
#    define P9_IOHDR     24 /* room for the header of an Rread */
#    define P9_NOFID     0xffffffffu

/* Message types (9P2000 and 9P2000.L). */
enum {
    P9_TLERROR = 6, P9_RLERROR,
    P9_TSTATFS = 8, P9_RSTATFS,
    P9_TLOPEN = 12, P9_RLOPEN,
    P9_TLCREATE = 14, P9_RLCREATE,
    P9_TSYMLINK = 16, P9_RSYMLINK,
    P9_TMKNOD = 18, P9_RMKNOD,
    P9_TRENAME = 20, P9_RRENAME,
    P9_TREADLINK = 22, P9_RREADLINK,
    P9_TGETATTR = 24, P9_RGETATTR,
    P9_TSETATTR = 26, P9_RSETATTR,
    P9_TXATTRWALK = 30, P9_RXATTRWALK,
    P9_TXATTRCREATE = 32, P9_RXATTRCREATE,
    P9_TREADDIR = 40, P9_RREADDIR,
    P9_TFSYNC = 50, P9_RFSYNC,
    P9_TLOCK = 52, P9_RLOCK,
    P9_TGETLOCK = 54, P9_RGETLOCK,
    P9_TLINK = 70, P9_RLINK,
    P9_TMKDIR = 72, P9_RMKDIR,
    P9_TRENAMEAT = 74, P9_RRENAMEAT,
    P9_TUNLINKAT = 76, P9_RUNLINKAT,
    P9_TVERSION = 100, P9_RVERSION,
    P9_TAUTH = 102, P9_RAUTH,
    P9_TATTACH = 104, P9_RATTACH,
    P9_TERROR = 106, P9_RERROR,
    P9_TFLUSH = 108, P9_RFLUSH,
    P9_TWALK = 110, P9_RWALK,
    P9_TOPEN = 112, P9_ROPEN,
    P9_TCREATE = 114, P9_RCREATE,
    P9_TREAD = 116, P9_RREAD,
    P9_TWRITE = 118, P9_RWRITE,
    P9_TCLUNK = 120, P9_RCLUNK,
    P9_TREMOVE = 122, P9_RREMOVE,
    P9_TSTAT = 124, P9_RSTAT,
    P9_TWSTAT = 126, P9_RWSTAT
};

/* 9P2000.u mode bits. */
#    define P9_DMDIR       0x80000000u
#    define P9_DMSYMLINK   0x02000000u
#    define P9_DMLINK      0x01000000u
#    define P9_DMDEVICE    0x00800000u
#    define P9_DMNAMEDPIPE 0x00200000u
#    define P9_DMSOCKET    0x00100000u
#    define P9_DMSETUID    0x00080000u
#    define P9_DMSETGID    0x00040000u

/* 9P2000.u open modes. */
#    define P9_OTRUNC 0x10

#    define P9_QTDIR     0x80
#    define P9_QTSYMLINK 0x02
#    define P9_QTFILE    0x00

/* Tsetattr valid bits. */
#    define P9_SETATTR_MODE      0x001
#    define P9_SETATTR_UID       0x002
#    define P9_SETATTR_GID       0x004
#    define P9_SETATTR_SIZE      0x008
#    define P9_SETATTR_ATIME     0x010
#    define P9_SETATTR_MTIME     0x020
#    define P9_SETATTR_CTIME     0x040
#    define P9_SETATTR_ATIME_SET 0x080
#    define P9_SETATTR_MTIME_SET 0x100

#    define P9_GETATTR_BASIC 0x7ff

#    define LINUX_AT_REMOVEDIR 0x200

#    define FID_BUCKETS 256

#    ifdef ENABLE_VIRTIO_9P_LOG
int virtio_9p_do_log = ENABLE_VIRTIO_9P_LOG;

static void
virtio_9p_log(const char *fmt, ...)
{
    va_list ap;

    if (virtio_9p_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#    else
#        define virtio_9p_log(fmt, ...)
#    endif

typedef struct p9_fid_t {
    uint32_t         fid;
    char            *path;
    int              fd;      /* open file, or -1 */
    DIR             *dir;     /* open directory, or NULL */
    uint64_t         dir_pos; /* entries handed out from `dir` */
    uint64_t         dir_off; /* 9P2000.u: bytes of directory read so far */
    struct p9_fid_t *next;
} p9_fid_t;

typedef struct virtio_9p_t {
    virtio_dev_t   vdev;
    uint8_t       *config;
    uint32_t       config_len;
    hostfs_t      *fs;
    virtio_elem_t *elem;
    uint32_t       msize;
    int            dotu; /* the session speaks 9P2000.u, not 9P2000.L */
    p9_fid_t      *fids[FID_BUCKETS];

    /* The request and the reply being built. */
    uint8_t       *in;
    uint32_t       in_len;
    uint32_t       in_pos;
    int            in_bad;
    uint8_t       *out;
    uint32_t       out_pos;
    uint32_t       out_max;
} virtio_9p_t;

/* ---------------------------------------------------------------------------
 * Message parsing and building.
 * ------------------------------------------------------------------------- */

static uint8_t
g8(virtio_9p_t *dev)
{
    if ((dev->in_pos + 1) > dev->in_len) {
        dev->in_bad = 1;
        return 0;
    }
    return dev->in[dev->in_pos++];
}

static uint16_t
g16(virtio_9p_t *dev)
{
    uint16_t v = g8(dev);

    return v | (g8(dev) << 8);
}

static uint32_t
g32(virtio_9p_t *dev)
{
    uint32_t v = g16(dev);

    return v | ((uint32_t) g16(dev) << 16);
}

static uint64_t
g64(virtio_9p_t *dev)
{
    uint64_t v = g32(dev);

    return v | ((uint64_t) g32(dev) << 32);
}

/* A string: points into the request (not terminated), *len its length. */
static const char *
gstr(virtio_9p_t *dev, uint16_t *len)
{
    const char *s;

    *len = g16(dev);
    if ((dev->in_pos + *len) > dev->in_len) {
        dev->in_bad = 1;
        *len        = 0;
        return "";
    }
    s = (const char *) &dev->in[dev->in_pos];
    dev->in_pos += *len;

    return s;
}

static void
p8(virtio_9p_t *dev, uint8_t v)
{
    if (dev->out_pos < dev->out_max)
        dev->out[dev->out_pos] = v;
    dev->out_pos++;
}

static void
p16(virtio_9p_t *dev, uint16_t v)
{
    p8(dev, v & 0xff);
    p8(dev, v >> 8);
}

static void
p32(virtio_9p_t *dev, uint32_t v)
{
    p16(dev, v & 0xffff);
    p16(dev, v >> 16);
}

static void
p64(virtio_9p_t *dev, uint64_t v)
{
    p32(dev, (uint32_t) v);
    p32(dev, (uint32_t) (v >> 32));
}

static void
pstr(virtio_9p_t *dev, const char *s, size_t len)
{
    p16(dev, (uint16_t) len);
    for (size_t i = 0; i < len; i++)
        p8(dev, (uint8_t) s[i]);
}

static void
pqid(virtio_9p_t *dev, const struct stat *st)
{
    uint8_t type = S_ISDIR(st->st_mode) ? P9_QTDIR : (S_ISLNK(st->st_mode) ? P9_QTSYMLINK : P9_QTFILE);

    p8(dev, type);
    p32(dev, (uint32_t) st->st_mtime); /* version */
    p64(dev, (uint64_t) st->st_ino ^ ((uint64_t) st->st_dev << 48));
}

/* ---------------------------------------------------------------------------
 * Fids.
 * ------------------------------------------------------------------------- */

static p9_fid_t *
fid_get(virtio_9p_t *dev, uint32_t fid)
{
    for (p9_fid_t *f = dev->fids[fid % FID_BUCKETS]; f; f = f->next) {
        if (f->fid == fid)
            return f;
    }

    return NULL;
}

static void
fid_close_file(p9_fid_t *f)
{
    if (f->dir != NULL) {
        closedir(f->dir); /* closes f->fd too */
        f->dir = NULL;
        f->fd  = -1;
    }
    if (f->fd >= 0) {
        close(f->fd);
        f->fd = -1;
    }
    f->dir_pos = 0;
}

static void
fid_free(virtio_9p_t *dev, uint32_t fid)
{
    p9_fid_t **pp = &dev->fids[fid % FID_BUCKETS];

    for (p9_fid_t *f = *pp; f; pp = &f->next, f = f->next) {
        if (f->fid == fid) {
            *pp = f->next;
            fid_close_file(f);
            free(f->path);
            free(f);
            return;
        }
    }
}

/* A new fid naming `path` (taken over). NULL if the fid is in use. */
static p9_fid_t *
fid_new(virtio_9p_t *dev, uint32_t fid, char *path)
{
    p9_fid_t *f;

    if (fid_get(dev, fid) != NULL) {
        free(path);
        return NULL;
    }

    f       = calloc(1, sizeof(p9_fid_t));
    f->fid  = fid;
    f->path = path;
    f->fd   = -1;
    f->next = dev->fids[fid % FID_BUCKETS];
    dev->fids[fid % FID_BUCKETS] = f;

    return f;
}

static void
fid_free_all(virtio_9p_t *dev)
{
    for (int b = 0; b < FID_BUCKETS; b++) {
        while (dev->fids[b] != NULL)
            fid_free(dev, dev->fids[b]->fid);
    }
}

/* After a rename, the fids at or under `from` name the same files at `to`. */
static void
fid_renamed(virtio_9p_t *dev, const char *from, const char *to)
{
    size_t flen = strlen(from);
    size_t tlen = strlen(to);

    for (int b = 0; b < FID_BUCKETS; b++) {
        for (p9_fid_t *f = dev->fids[b]; f; f = f->next) {
            if (strncmp(f->path, from, flen) || ((f->path[flen] != '\0') && (f->path[flen] != '/')))
                continue;

            char *np = malloc(tlen + strlen(f->path + flen) + 1);

            memcpy(np, to, tlen);
            strcpy(np + tlen, f->path + flen);
            free(f->path);
            f->path = np;
        }
    }
}

/* ---------------------------------------------------------------------------
 * Requests.
 * ------------------------------------------------------------------------- */

/* Start the reply: size (filled in at the end), type, tag. */
static void
reply_begin(virtio_9p_t *dev, uint8_t type, uint16_t tag)
{
    dev->out_pos = 0;
    p32(dev, 0);
    p8(dev, type);
    p16(dev, tag);
}

static void
reply_error(virtio_9p_t *dev, uint16_t tag, int err)
{
    if (dev->dotu) {
        /* 9P2000.u: a message and the (Linux) errno. */
        char msg[32];

        switch (err) {
            case 2: snprintf(msg, sizeof(msg), "file not found"); break;
            case 13: snprintf(msg, sizeof(msg), "permission denied"); break;
            case 17: snprintf(msg, sizeof(msg), "file exists"); break;
            case 20: snprintf(msg, sizeof(msg), "not a directory"); break;
            case 21: snprintf(msg, sizeof(msg), "is a directory"); break;
            case 30: snprintf(msg, sizeof(msg), "read-only file system"); break;
            case 39: snprintf(msg, sizeof(msg), "directory not empty"); break;
            default: snprintf(msg, sizeof(msg), "error %d", err); break;
        }
        reply_begin(dev, P9_RERROR, tag);
        pstr(dev, msg, strlen(msg));
        p32(dev, (uint32_t) err);
        return;
    }

    reply_begin(dev, P9_RLERROR, tag);
    p32(dev, (uint32_t) err);
}

/* A child name of a fid's directory, checked; NULL (and *err) if bad. */
static char *
child_path(virtio_9p_t *dev, const p9_fid_t *dir, const char *name, uint16_t len, int *err)
{
    (void) dev;

    if (!hostfs_name_ok(name, len)) {
        *err = 22; /* EINVAL */
        return NULL;
    }

    return hostfs_join(dir->path, name, len);
}

static void
put_getattr(virtio_9p_t *dev, const struct stat *st)
{
    p64(dev, P9_GETATTR_BASIC);
    pqid(dev, st);
    p32(dev, hostfs_linux_mode(st->st_mode));
    p32(dev, (uint32_t) st->st_uid);
    p32(dev, (uint32_t) st->st_gid);
    p64(dev, (uint64_t) st->st_nlink);
    p64(dev, (uint64_t) st->st_rdev);
    p64(dev, (uint64_t) st->st_size);
    p64(dev, (uint64_t) st->st_blksize);
    p64(dev, (uint64_t) st->st_blocks);
#    if defined(__APPLE__)
    p64(dev, (uint64_t) st->st_atimespec.tv_sec);
    p64(dev, (uint64_t) st->st_atimespec.tv_nsec);
    p64(dev, (uint64_t) st->st_mtimespec.tv_sec);
    p64(dev, (uint64_t) st->st_mtimespec.tv_nsec);
    p64(dev, (uint64_t) st->st_ctimespec.tv_sec);
    p64(dev, (uint64_t) st->st_ctimespec.tv_nsec);
#    else
    p64(dev, (uint64_t) st->st_atim.tv_sec);
    p64(dev, (uint64_t) st->st_atim.tv_nsec);
    p64(dev, (uint64_t) st->st_mtim.tv_sec);
    p64(dev, (uint64_t) st->st_mtim.tv_nsec);
    p64(dev, (uint64_t) st->st_ctim.tv_sec);
    p64(dev, (uint64_t) st->st_ctim.tv_nsec);
#    endif
    p64(dev, 0); /* btime */
    p64(dev, 0);
    p64(dev, 0); /* gen */
    p64(dev, 0); /* data_version */
}

static int
do_walk(virtio_9p_t *dev, uint16_t tag)
{
    uint32_t  fid    = g32(dev);
    uint32_t  newfid = g32(dev);
    uint16_t  nwname = g16(dev);
    p9_fid_t *f      = fid_get(dev, fid);
    char     *path;
    uint16_t  nwqid  = 0;
    int       err    = 0;

    if (f == NULL)
        return 9; /* EBADF */
    if (nwname > 16)
        return 22;
    if ((newfid != fid) && (fid_get(dev, newfid) != NULL))
        return 9;

    path = strdup(f->path);

    reply_begin(dev, P9_RWALK, tag);
    p16(dev, 0); /* nwqid, filled in below */

    for (uint16_t i = 0; i < nwname; i++) {
        uint16_t    len;
        const char *name = gstr(dev, &len);
        char       *np;
        struct stat st;

        if (dev->in_bad) {
            err = 22;
            break;
        }

        if ((len == 2) && (name[0] == '.') && (name[1] == '.'))
            np = hostfs_parent(path); /* the root's parent is the root */
        else if (!hostfs_name_ok(name, len)) {
            err = 2; /* ENOENT */
            break;
        } else
            np = hostfs_join(path, name, len);

        err = -hostfs_lstat(dev->fs, np, &st);
        if (err) {
            free(np);
            break;
        }
        /* Only directories can be walked through. */
        if ((i + 1) < nwname && !S_ISDIR(st.st_mode)) {
            free(np);
            err = 20; /* ENOTDIR */
            break;
        }

        free(path);
        path = np;
        pqid(dev, &st);
        nwqid++;
    }

    if ((nwqid == 0) && (nwname > 0)) {
        free(path);
        return err ? err : 2;
    }

    /* A partial walk returns the qids so far and makes no fid. */
    if (nwqid == nwname) {
        if (newfid == fid) {
            free(f->path);
            f->path = path;
        } else
            fid_new(dev, newfid, path);
    } else
        free(path);

    dev->out[P9_HDR]     = nwqid & 0xff;
    dev->out[P9_HDR + 1] = nwqid >> 8;

    return 0;
}

static int
do_lopen(virtio_9p_t *dev, uint16_t tag)
{
    uint32_t    fid   = g32(dev);
    uint32_t    flags = g32(dev);
    p9_fid_t   *f     = fid_get(dev, fid);
    struct stat st;
    int         fd;
    int         err;

    if (f == NULL)
        return 9;
    if ((f->fd >= 0) || (f->dir != NULL))
        return 22;

    err = -hostfs_lstat(dev->fs, f->path, &st);
    if (err)
        return err;

    flags &= ~(LINUX_O_CREAT | LINUX_O_EXCL);
    if (S_ISDIR(st.st_mode))
        flags = LINUX_O_DIRECTORY;

    fd = hostfs_openf(dev->fs, f->path, flags, 0);
    if (fd < 0)
        return -fd;

    if (S_ISDIR(st.st_mode)) {
        f->dir = fdopendir(fd);
        if (f->dir == NULL) {
            close(fd);
            return hostfs_linux_errno(errno);
        }
    }
    f->fd = fd;

    reply_begin(dev, P9_RLOPEN, tag);
    pqid(dev, &st);
    p32(dev, dev->msize - P9_IOHDR);

    return 0;
}

static int
do_lcreate(virtio_9p_t *dev, uint16_t tag)
{
    uint32_t    fid   = g32(dev);
    uint16_t    len;
    const char *name  = gstr(dev, &len);
    uint32_t    flags = g32(dev);
    uint32_t    mode  = g32(dev);
    p9_fid_t   *f     = fid_get(dev, fid);
    char       *path;
    struct stat st;
    int         fd;
    int         err = 0;

    (void) g32(dev); /* gid */
    if ((f == NULL) || dev->in_bad)
        return 9;
    if ((f->fd >= 0) || (f->dir != NULL))
        return 22;
    path = child_path(dev, f, name, len, &err);
    if (path == NULL)
        return err;

    fd = hostfs_openf(dev->fs, path, flags | LINUX_O_CREAT, mode);
    if (fd < 0) {
        free(path);
        return -fd;
    }
    fstat(fd, &st);

    /* The fid now stands for the new, open file. */
    free(f->path);
    f->path = path;
    f->fd   = fd;

    reply_begin(dev, P9_RLCREATE, tag);
    pqid(dev, &st);
    p32(dev, dev->msize - P9_IOHDR);

    return 0;
}

static int
do_read(virtio_9p_t *dev, uint16_t tag)
{
    uint32_t  fid    = g32(dev);
    uint64_t  offset = g64(dev);
    uint32_t  count  = g32(dev);
    p9_fid_t *f      = fid_get(dev, fid);
    ssize_t   n;

    if ((f == NULL) || (f->fd < 0) || (f->dir != NULL))
        return 9;

    if (count > (dev->out_max - P9_HDR - 4))
        count = dev->out_max - P9_HDR - 4;

    reply_begin(dev, P9_RREAD, tag);
    n = pread(f->fd, dev->out + P9_HDR + 4, count, (off_t) offset);
    if (n < 0)
        return hostfs_linux_errno(errno);
    p32(dev, (uint32_t) n);
    dev->out_pos += (uint32_t) n;

    return 0;
}

static int
do_write(virtio_9p_t *dev, uint16_t tag)
{
    uint32_t  fid    = g32(dev);
    uint64_t  offset = g64(dev);
    uint32_t  count  = g32(dev);
    p9_fid_t *f      = fid_get(dev, fid);
    ssize_t   n;

    if ((f == NULL) || (f->fd < 0) || (f->dir != NULL))
        return 9;
    if ((dev->in_pos > dev->in_len) || (count > (dev->in_len - dev->in_pos)))
        return 22;

    n = pwrite(f->fd, dev->in + dev->in_pos, count, (off_t) offset);
    if (n < 0)
        return hostfs_linux_errno(errno);

    reply_begin(dev, P9_RWRITE, tag);
    p32(dev, (uint32_t) n);

    return 0;
}

static int
do_readdir(virtio_9p_t *dev, uint16_t tag)
{
    uint32_t       fid    = g32(dev);
    uint64_t       offset = g64(dev);
    uint32_t       count  = g32(dev);
    p9_fid_t      *f      = fid_get(dev, fid);
    uint32_t       start;
    uint32_t       end;
    struct dirent *de;

    if ((f == NULL) || (f->dir == NULL))
        return 9;

    /* Offsets are entry counts: start over when the guest seeks back. */
    if (offset != f->dir_pos) {
        rewinddir(f->dir);
        f->dir_pos = 0;
        while ((f->dir_pos < offset) && (readdir(f->dir) != NULL))
            f->dir_pos++;
    }

    if (count > (dev->out_max - P9_HDR - 4))
        count = dev->out_max - P9_HDR - 4;

    reply_begin(dev, P9_RREADDIR, tag);
    p32(dev, 0);
    start = dev->out_pos;
    end   = start + count;

    for (;;) {
        long        pos = telldir(f->dir);
        struct stat st;
        size_t      nlen;
        char       *path;

        errno = 0;
        de    = readdir(f->dir);
        if (de == NULL)
            break;

        nlen = strlen(de->d_name);
        if ((dev->out_pos + 13 + 8 + 1 + 2 + nlen) > end) {
            seekdir(f->dir, pos); /* doesn't fit: next time */
            break;
        }

        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            path = strdup(!strcmp(de->d_name, ".") ? f->path : "");
        else
            path = hostfs_join(f->path, de->d_name, nlen);
        if (hostfs_lstat(dev->fs, path, &st) != 0) {
            memset(&st, 0, sizeof(st));
            st.st_ino  = de->d_ino;
            st.st_mode = S_IFREG;
        }
        free(path);

        f->dir_pos++;
        pqid(dev, &st);
        p64(dev, f->dir_pos);
        p8(dev, hostfs_linux_dtype(st.st_mode));
        pstr(dev, de->d_name, nlen);
    }

    {
        uint32_t n = dev->out_pos - start;

        dev->out[P9_HDR]     = n & 0xff;
        dev->out[P9_HDR + 1] = (n >> 8) & 0xff;
        dev->out[P9_HDR + 2] = (n >> 16) & 0xff;
        dev->out[P9_HDR + 3] = n >> 24;
    }

    return 0;
}

static int
do_setattr(virtio_9p_t *dev, uint16_t tag)
{
    uint32_t  fid   = g32(dev);
    uint32_t  valid = g32(dev);
    uint32_t  mode  = g32(dev);
    uint32_t  uid   = g32(dev);
    uint32_t  gid   = g32(dev);
    uint64_t  size  = g64(dev);
    uint64_t  asec  = g64(dev);
    uint64_t  ansec = g64(dev);
    uint64_t  msec  = g64(dev);
    uint64_t  mnsec = g64(dev);
    p9_fid_t *f     = fid_get(dev, fid);
    int       err;

    (void) uid;
    (void) gid;
    if (f == NULL)
        return 9;

    if (valid & P9_SETATTR_MODE) {
        err = -hostfs_chmod(dev->fs, f->path, mode);
        if (err)
            return err;
    }
    if (valid & P9_SETATTR_SIZE) {
        if ((f->fd >= 0) && (f->dir == NULL))
            err = ftruncate(f->fd, (off_t) size) ? hostfs_linux_errno(errno) : 0;
        else
            err = -hostfs_truncate(dev->fs, f->path, size);
        if (err)
            return err;
    }
    if (valid & (P9_SETATTR_ATIME | P9_SETATTR_MTIME)) {
        long an = HOSTFS_UTIME_OMIT;
        long mn = HOSTFS_UTIME_OMIT;

        if (valid & P9_SETATTR_ATIME)
            an = (valid & P9_SETATTR_ATIME_SET) ? (long) ansec : HOSTFS_UTIME_NOW;
        if (valid & P9_SETATTR_MTIME)
            mn = (valid & P9_SETATTR_MTIME_SET) ? (long) mnsec : HOSTFS_UTIME_NOW;
        err = -hostfs_utimens(dev->fs, f->path, (int64_t) asec, an, (int64_t) msec, mn);
        if (err)
            return err;
    }
    /* UID/GID: files belong to the user running 86Box; accepted. */

    reply_begin(dev, P9_RSETATTR, tag);

    return 0;
}

static int
do_statfs(virtio_9p_t *dev, uint16_t tag)
{
    hostfs_statfs_t s;
    int             err;

    if (fid_get(dev, g32(dev)) == NULL)
        return 9;

    err = -hostfs_statfs(dev->fs, &s);
    if (err)
        return err;

    reply_begin(dev, P9_RSTATFS, tag);
    p32(dev, 0x01021997); /* V9FS_MAGIC */
    p32(dev, s.bsize);
    p64(dev, s.blocks);
    p64(dev, s.bfree);
    p64(dev, s.bavail);
    p64(dev, s.files);
    p64(dev, s.ffree);
    p64(dev, s.fsid);
    p32(dev, s.namelen);

    return 0;
}

static int
reply_qid_of(virtio_9p_t *dev, uint8_t type, uint16_t tag, const char *path)
{
    struct stat st;
    int         err = -hostfs_lstat(dev->fs, path, &st);

    if (err)
        return err;

    reply_begin(dev, type, tag);
    pqid(dev, &st);

    return 0;
}

/* ---------------------------------------------------------------------------
 * 9P2000.u (the dialect NetBSD's mount_9p speaks).
 * ------------------------------------------------------------------------- */

static uint32_t
u_mode(const struct stat *st)
{
    uint32_t m = st->st_mode & 0777;

    if (S_ISDIR(st->st_mode))
        m |= P9_DMDIR;
    else if (S_ISLNK(st->st_mode))
        m |= P9_DMSYMLINK;
    else if (S_ISFIFO(st->st_mode))
        m |= P9_DMNAMEDPIPE;
    else if (S_ISSOCK(st->st_mode))
        m |= P9_DMSOCKET;
    else if (S_ISCHR(st->st_mode) || S_ISBLK(st->st_mode))
        m |= P9_DMDEVICE;
    if (st->st_mode & S_ISUID)
        m |= P9_DMSETUID;
    if (st->st_mode & S_ISGID)
        m |= P9_DMSETGID;

    return m;
}

/* A 9P2000.u stat structure for `path` (its last component as the name). */
static void
put_ustat(virtio_9p_t *dev, const char *path, const struct stat *st)
{
    const char *slash = strrchr(path, '/');
    const char *name  = path[0] ? (slash ? (slash + 1) : path) : "/";
    char        ext[4096];
    char        uid[16];
    char        gid[16];
    int         elen  = 0;
    uint32_t    start;

    if (S_ISLNK(st->st_mode)) {
        elen = hostfs_readlink(dev->fs, path, ext, sizeof(ext));
        if (elen < 0)
            elen = 0;
    }
    snprintf(uid, sizeof(uid), "%u", (unsigned) st->st_uid);
    snprintf(gid, sizeof(gid), "%u", (unsigned) st->st_gid);

    start = dev->out_pos;
    p16(dev, 0); /* size, below */
    p16(dev, 0); /* type */
    p32(dev, 0); /* dev */
    pqid(dev, st);
    p32(dev, u_mode(st));
    p32(dev, (uint32_t) st->st_atime);
    p32(dev, (uint32_t) st->st_mtime);
    p64(dev, S_ISDIR(st->st_mode) ? 0 : (uint64_t) st->st_size);
    pstr(dev, name, strlen(name));
    pstr(dev, uid, strlen(uid));
    pstr(dev, gid, strlen(gid));
    pstr(dev, "", 0); /* muid */
    pstr(dev, ext, (size_t) elen);
    p32(dev, (uint32_t) st->st_uid);
    p32(dev, (uint32_t) st->st_gid);
    p32(dev, (uint32_t) st->st_uid); /* n_muid */

    if (start + 2 <= dev->out_max) {
        uint16_t n = (uint16_t) (dev->out_pos - start - 2);

        dev->out[start]     = n & 0xff;
        dev->out[start + 1] = n >> 8;
    }
}

static int
u_open_file(virtio_9p_t *dev, p9_fid_t *f, uint8_t mode)
{
    struct stat st;
    uint32_t    lflags;
    int         fd;
    int         err = -hostfs_lstat(dev->fs, f->path, &st);

    if (err)
        return err;

    if (S_ISDIR(st.st_mode))
        lflags = LINUX_O_DIRECTORY;
    else {
        lflags = ((mode & 3) == 3) ? 0 : (mode & 3);
        if (mode & P9_OTRUNC)
            lflags |= LINUX_O_TRUNC;
    }

    fd = hostfs_openf(dev->fs, f->path, lflags, 0);
    if (fd < 0)
        return -fd;
    if (S_ISDIR(st.st_mode)) {
        f->dir = fdopendir(fd);
        if (f->dir == NULL) {
            close(fd);
            return hostfs_linux_errno(errno);
        }
        f->dir_off = 0;
    }
    f->fd = fd;

    return 0;
}

static int
do_uopen(virtio_9p_t *dev, uint16_t tag)
{
    p9_fid_t   *f    = fid_get(dev, g32(dev));
    uint8_t     mode = g8(dev);
    struct stat st;
    int         err;

    if (f == NULL)
        return 9;
    if ((f->fd >= 0) || (f->dir != NULL))
        return 22;
    if ((err = u_open_file(dev, f, mode)))
        return err;

    fstat(f->fd, &st);
    reply_begin(dev, P9_ROPEN, tag);
    pqid(dev, &st);
    p32(dev, dev->msize - P9_IOHDR);

    return 0;
}

static int
do_ucreate(virtio_9p_t *dev, uint16_t tag)
{
    p9_fid_t   *f = fid_get(dev, g32(dev));
    uint16_t    nlen;
    const char *name = gstr(dev, &nlen);
    uint32_t    perm = g32(dev);
    uint8_t     mode = g8(dev);
    uint16_t    elen;
    const char *ext  = gstr(dev, &elen);
    char       *path;
    char        e[4096];
    struct stat st;
    int         err = 0;

    if ((f == NULL) || dev->in_bad)
        return 9;
    if ((f->fd >= 0) || (f->dir != NULL))
        return 22;
    if ((path = child_path(dev, f, name, nlen, &err)) == NULL)
        return err;
    if (elen >= sizeof(e))
        elen = sizeof(e) - 1;
    memcpy(e, ext, elen);
    e[elen] = '\0';

    if (perm & P9_DMDIR)
        err = -hostfs_mkdir(dev->fs, path, perm & 0777);
    else if (perm & P9_DMSYMLINK)
        err = -hostfs_symlink(dev->fs, e, path);
    else if (perm & P9_DMLINK) {
        p9_fid_t *t = fid_get(dev, (uint32_t) strtoul(e, NULL, 10));

        err = t ? -hostfs_link(dev->fs, t->path, path) : 9;
    } else if (perm & P9_DMNAMEDPIPE)
        err = -hostfs_mknod(dev->fs, path, LINUX_S_IFIFO | (perm & 0777), 0);
    else if (perm & (P9_DMDEVICE | P9_DMSOCKET))
        err = 1; /* EPERM */
    else {
        int fd = hostfs_openf(dev->fs, path, (((mode & 3) == 3) ? 0 : (mode & 3)) | LINUX_O_CREAT | LINUX_O_EXCL, perm & 0777);

        if (fd < 0)
            err = -fd;
        else {
            free(f->path);
            f->path = path;
            f->fd   = fd;
            fstat(fd, &st);
            reply_begin(dev, P9_RCREATE, tag);
            pqid(dev, &st);
            p32(dev, dev->msize - P9_IOHDR);
            return 0;
        }
    }

    if (err) {
        free(path);
        return err;
    }

    /* The fid now stands for the new file, open (links aren't opened). */
    free(f->path);
    f->path = path;
    if ((err = -hostfs_lstat(dev->fs, path, &st)))
        return err;
    if (S_ISDIR(st.st_mode) && (err = u_open_file(dev, f, 0)))
        return err;

    reply_begin(dev, P9_RCREATE, tag);
    pqid(dev, &st);
    p32(dev, dev->msize - P9_IOHDR);

    return 0;
}

/* A directory read in 9P2000.u: stat structures, never split. */
static int
do_uread_dir(virtio_9p_t *dev, uint16_t tag, p9_fid_t *f, uint64_t offset, uint32_t count)
{
    uint32_t start;
    uint32_t end;

    if (offset == 0) {
        rewinddir(f->dir);
        f->dir_off = 0;
    }

    if (count > (dev->out_max - P9_HDR - 4))
        count = dev->out_max - P9_HDR - 4;

    reply_begin(dev, P9_RREAD, tag);
    p32(dev, 0);
    start = dev->out_pos;
    end   = start + count;

    for (;;) {
        long           tpos = telldir(f->dir);
        struct dirent *de   = readdir(f->dir);
        struct stat    st;
        char          *path;
        uint32_t       before;

        if (de == NULL)
            break;
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            continue;

        path = hostfs_join(f->path, de->d_name, strlen(de->d_name));
        if (hostfs_lstat(dev->fs, path, &st) != 0) {
            free(path);
            continue;
        }
        before = dev->out_pos;
        put_ustat(dev, path, &st);
        free(path);
        if (dev->out_pos > end) {
            dev->out_pos = before; /* doesn't fit: next time */
            seekdir(f->dir, tpos);
            break;
        }
    }

    {
        uint32_t n = dev->out_pos - start;

        dev->out[P9_HDR]     = n & 0xff;
        dev->out[P9_HDR + 1] = (n >> 8) & 0xff;
        dev->out[P9_HDR + 2] = (n >> 16) & 0xff;
        dev->out[P9_HDR + 3] = n >> 24;
        f->dir_off += n;
    }

    return 0;
}

static int
do_wstat(virtio_9p_t *dev, uint16_t tag)
{
    p9_fid_t   *f = fid_get(dev, g32(dev));
    uint32_t    mode;
    uint32_t    mtime;
    uint64_t    length;
    uint16_t    nlen;
    const char *name;
    uint16_t    l;
    int         err;

    (void) g16(dev); /* stat[n] size */
    (void) g16(dev); /* size */
    (void) g16(dev); /* type */
    (void) g32(dev); /* dev */
    dev->in_pos += 13; /* qid */
    mode   = g32(dev);
    (void) g32(dev); /* atime */
    mtime  = g32(dev);
    length = g64(dev);
    name   = gstr(dev, &nlen);
    (void) gstr(dev, &l); /* uid, gid, muid: ownership isn't ours to change */
    (void) gstr(dev, &l);
    (void) gstr(dev, &l);

    if ((f == NULL) || dev->in_bad)
        return 9;

    if (mode != 0xffffffffu) {
        uint32_t m = mode & 0777;

        if (mode & P9_DMSETUID)
            m |= 04000;
        if (mode & P9_DMSETGID)
            m |= 02000;
        if ((err = -hostfs_chmod(dev->fs, f->path, m)))
            return err;
    }
    if (length != ~0ull) {
        if ((f->fd >= 0) && (f->dir == NULL))
            err = ftruncate(f->fd, (off_t) length) ? hostfs_linux_errno(errno) : 0;
        else
            err = -hostfs_truncate(dev->fs, f->path, length);
        if (err)
            return err;
    }
    if (mtime != 0xffffffffu) {
        if ((err = -hostfs_utimens(dev->fs, f->path, 0, HOSTFS_UTIME_OMIT, mtime, 0)))
            return err;
    }
    if (nlen) {
        /* A rename, within the same directory. */
        char *parent = hostfs_parent(f->path);
        char *to;

        if (!hostfs_name_ok(name, nlen)) {
            free(parent);
            return 22;
        }
        to  = hostfs_join(parent, name, nlen);
        err = strcmp(to, f->path) ? -hostfs_rename(dev->fs, f->path, to) : 0;
        if (!err) {
            char *from = strdup(f->path);

            fid_renamed(dev, from, to);
            free(from);
        }
        free(parent);
        free(to);
        if (err)
            return err;
    }

    reply_begin(dev, P9_RWSTAT, tag);

    return 0;
}

static void
virtio_9p_request(virtio_9p_t *dev)
{
    uint32_t size;
    uint8_t  type;
    uint16_t tag;
    int      err = 0;

    dev->in_pos = 0;
    dev->in_bad = 0;
    size        = g32(dev);
    type        = g8(dev);
    tag         = g16(dev);

    if (dev->in_bad || (size < P9_HDR)) {
        reply_error(dev, 0xffff, 22);
        return;
    }
    if (size < dev->in_len)
        dev->in_len = size;

    virtio_9p_log("9P: T%u tag %u\n", type, tag);

    switch (type) {
        case P9_TVERSION: {
            uint32_t    msize = g32(dev);
            uint16_t    len;
            const char *ver   = gstr(dev, &len);

            if (msize > P9_MSIZE_MAX)
                msize = P9_MSIZE_MAX;
            if (msize < 4096)
                msize = 4096;
            dev->msize = msize;
            fid_free_all(dev);

            dev->dotu = 0;
            reply_begin(dev, P9_RVERSION, tag);
            p32(dev, msize);
            if ((len == 8) && !memcmp(ver, "9P2000.L", 8))
                pstr(dev, "9P2000.L", 8);
            else if ((len == 8) && !memcmp(ver, "9P2000.u", 8)) {
                dev->dotu = 1;
                pstr(dev, "9P2000.u", 8);
            } else
                pstr(dev, "unknown", 7);
            break;
        }

        case P9_TAUTH:
            err = 95; /* EOPNOTSUPP: no authentication needed */
            break;

        case P9_TATTACH: {
            uint32_t fid = g32(dev);

            if (dev->fs == NULL)
                err = 2; /* ENOENT: no shared folder */
            else if (fid_new(dev, fid, strdup("")) == NULL)
                err = 9;
            else if ((err = reply_qid_of(dev, P9_RATTACH, tag, "")))
                fid_free(dev, fid);
            break;
        }

        case P9_TFLUSH:
            /* Requests complete at once: nothing is ever pending. */
            reply_begin(dev, P9_RFLUSH, tag);
            break;

        case P9_TWALK:
            err = do_walk(dev, tag);
            break;

        case P9_TCLUNK: {
            uint32_t fid = g32(dev);

            if (fid_get(dev, fid) == NULL)
                err = 9;
            else {
                fid_free(dev, fid);
                reply_begin(dev, P9_RCLUNK, tag);
            }
            break;
        }

        case P9_TREMOVE: {
            uint32_t    fid = g32(dev);
            p9_fid_t   *f   = fid_get(dev, fid);
            struct stat st;

            if (f == NULL)
                err = 9;
            else {
                err = -hostfs_lstat(dev->fs, f->path, &st);
                if (!err)
                    err = -hostfs_unlink(dev->fs, f->path, S_ISDIR(st.st_mode));
                /* The fid is clunked even when the remove fails. */
                fid_free(dev, fid);
                if (!err)
                    reply_begin(dev, P9_RREMOVE, tag);
            }
            break;
        }

        case P9_TLOPEN:
            err = do_lopen(dev, tag);
            break;

        case P9_TLCREATE:
            err = do_lcreate(dev, tag);
            break;

        case P9_TREAD:
            if (dev->dotu) {
                /* Directories are read as stat structures. */
                uint32_t  save = dev->in_pos;
                p9_fid_t *f    = fid_get(dev, g32(dev));
                uint64_t  off  = g64(dev);
                uint32_t  cnt  = g32(dev);

                if ((f != NULL) && (f->dir != NULL)) {
                    err = do_uread_dir(dev, tag, f, off, cnt);
                    break;
                }
                dev->in_pos = save;
            }
            err = do_read(dev, tag);
            break;

        case P9_TOPEN:
            err = do_uopen(dev, tag);
            break;

        case P9_TCREATE:
            err = do_ucreate(dev, tag);
            break;

        case P9_TSTAT: {
            p9_fid_t   *f = fid_get(dev, g32(dev));
            struct stat st;
            uint32_t    at;

            if (f == NULL) {
                err = 9;
                break;
            }
            if ((err = -hostfs_lstat(dev->fs, f->path, &st)))
                break;
            reply_begin(dev, P9_RSTAT, tag);
            at = dev->out_pos;
            p16(dev, 0);
            put_ustat(dev, f->path, &st);
            if ((at + 2) <= dev->out_max) {
                uint16_t n = (uint16_t) (dev->out_pos - at - 2);

                dev->out[at]     = n & 0xff;
                dev->out[at + 1] = n >> 8;
            }
            break;
        }

        case P9_TWSTAT:
            err = do_wstat(dev, tag);
            break;

        case P9_TWRITE:
            err = do_write(dev, tag);
            break;

        case P9_TREADDIR:
            err = do_readdir(dev, tag);
            break;

        case P9_TGETATTR: {
            p9_fid_t   *f = fid_get(dev, g32(dev));
            struct stat st;

            if (f == NULL) {
                err = 9;
                break;
            }
            if (f->fd >= 0)
                err = fstat(f->fd, &st) ? hostfs_linux_errno(errno) : 0;
            else
                err = -hostfs_lstat(dev->fs, f->path, &st);
            if (!err) {
                reply_begin(dev, P9_RGETATTR, tag);
                put_getattr(dev, &st);
            }
            break;
        }

        case P9_TSETATTR:
            err = do_setattr(dev, tag);
            break;

        case P9_TSTATFS:
            err = do_statfs(dev, tag);
            break;

        case P9_TSYMLINK: {
            p9_fid_t   *f = fid_get(dev, g32(dev));
            uint16_t    nlen;
            const char *name = gstr(dev, &nlen);
            uint16_t    tlen;
            const char *tgt  = gstr(dev, &tlen);
            char       *path;
            char       *target;

            if ((f == NULL) || dev->in_bad) {
                err = 9;
                break;
            }
            if ((path = child_path(dev, f, name, nlen, &err)) == NULL)
                break;
            target = malloc(tlen + 1);
            memcpy(target, tgt, tlen);
            target[tlen] = '\0';
            err = -hostfs_symlink(dev->fs, target, path);
            if (!err)
                err = reply_qid_of(dev, P9_RSYMLINK, tag, path);
            free(target);
            free(path);
            break;
        }

        case P9_TMKNOD: {
            p9_fid_t   *f = fid_get(dev, g32(dev));
            uint16_t    nlen;
            const char *name  = gstr(dev, &nlen);
            uint32_t    mode  = g32(dev);
            uint32_t    major = g32(dev);
            uint32_t    minor = g32(dev);
            char       *path;

            if ((f == NULL) || dev->in_bad) {
                err = 9;
                break;
            }
            if ((path = child_path(dev, f, name, nlen, &err)) == NULL)
                break;
            err = -hostfs_mknod(dev->fs, path, mode, ((uint64_t) major << 32) | minor);
            if (!err)
                err = reply_qid_of(dev, P9_RMKNOD, tag, path);
            free(path);
            break;
        }

        case P9_TMKDIR: {
            p9_fid_t   *f = fid_get(dev, g32(dev));
            uint16_t    nlen;
            const char *name = gstr(dev, &nlen);
            uint32_t    mode = g32(dev);
            char       *path;

            if ((f == NULL) || dev->in_bad) {
                err = 9;
                break;
            }
            if ((path = child_path(dev, f, name, nlen, &err)) == NULL)
                break;
            err = -hostfs_mkdir(dev->fs, path, mode);
            if (!err)
                err = reply_qid_of(dev, P9_RMKDIR, tag, path);
            free(path);
            break;
        }

        case P9_TREADLINK: {
            p9_fid_t *f = fid_get(dev, g32(dev));
            char      buf[4096];
            int       n;

            if (f == NULL) {
                err = 9;
                break;
            }
            n = hostfs_readlink(dev->fs, f->path, buf, sizeof(buf));
            if (n < 0)
                err = -n;
            else {
                reply_begin(dev, P9_RREADLINK, tag);
                pstr(dev, buf, (size_t) n);
            }
            break;
        }

        case P9_TLINK: {
            p9_fid_t   *d = fid_get(dev, g32(dev));
            p9_fid_t   *f = fid_get(dev, g32(dev));
            uint16_t    nlen;
            const char *name = gstr(dev, &nlen);
            char       *path;

            if ((d == NULL) || (f == NULL) || dev->in_bad) {
                err = 9;
                break;
            }
            if ((path = child_path(dev, d, name, nlen, &err)) == NULL)
                break;
            err = -hostfs_link(dev->fs, f->path, path);
            if (!err)
                reply_begin(dev, P9_RLINK, tag);
            free(path);
            break;
        }

        case P9_TRENAME: {
            p9_fid_t   *f = fid_get(dev, g32(dev));
            p9_fid_t   *d = fid_get(dev, g32(dev));
            uint16_t    nlen;
            const char *name = gstr(dev, &nlen);
            char       *path;

            if ((d == NULL) || (f == NULL) || dev->in_bad) {
                err = 9;
                break;
            }
            if ((path = child_path(dev, d, name, nlen, &err)) == NULL)
                break;
            err = -hostfs_rename(dev->fs, f->path, path);
            if (!err) {
                char *from = strdup(f->path);

                fid_renamed(dev, from, path);
                free(from);
                reply_begin(dev, P9_RRENAME, tag);
            }
            free(path);
            break;
        }

        case P9_TRENAMEAT: {
            p9_fid_t   *od = fid_get(dev, g32(dev));
            uint16_t    olen;
            const char *oname = gstr(dev, &olen);
            p9_fid_t   *nd    = fid_get(dev, g32(dev));
            uint16_t    nlen;
            const char *nname = gstr(dev, &nlen);
            char       *from;
            char       *to;

            if ((od == NULL) || (nd == NULL) || dev->in_bad) {
                err = 9;
                break;
            }
            if ((from = child_path(dev, od, oname, olen, &err)) == NULL)
                break;
            if ((to = child_path(dev, nd, nname, nlen, &err)) == NULL) {
                free(from);
                break;
            }
            err = -hostfs_rename(dev->fs, from, to);
            if (!err) {
                fid_renamed(dev, from, to);
                reply_begin(dev, P9_RRENAMEAT, tag);
            }
            free(from);
            free(to);
            break;
        }

        case P9_TUNLINKAT: {
            p9_fid_t   *d = fid_get(dev, g32(dev));
            uint16_t    nlen;
            const char *name  = gstr(dev, &nlen);
            uint32_t    flags = g32(dev);
            char       *path;

            if ((d == NULL) || dev->in_bad) {
                err = 9;
                break;
            }
            if ((path = child_path(dev, d, name, nlen, &err)) == NULL)
                break;
            err = -hostfs_unlink(dev->fs, path, !!(flags & LINUX_AT_REMOVEDIR));
            if (!err)
                reply_begin(dev, P9_RUNLINKAT, tag);
            free(path);
            break;
        }

        case P9_TFSYNC: {
            p9_fid_t *f = fid_get(dev, g32(dev));

            if (f == NULL)
                err = 9;
            else {
                if ((f->fd >= 0) && (f->dir == NULL))
                    fsync(f->fd);
                reply_begin(dev, P9_RFSYNC, tag);
            }
            break;
        }

        case P9_TLOCK:
            if (fid_get(dev, g32(dev)) == NULL)
                err = 9;
            else {
                reply_begin(dev, P9_RLOCK, tag);
                p8(dev, 0); /* P9_LOCK_SUCCESS */
            }
            break;

        case P9_TGETLOCK: {
            uint32_t    fid    = g32(dev);
            uint8_t     ltype  = g8(dev);
            uint64_t    start  = g64(dev);
            uint64_t    length = g64(dev);
            uint32_t    procid = g32(dev);
            uint16_t    clen;
            const char *cid    = gstr(dev, &clen);

            (void) ltype;
            if (fid_get(dev, fid) == NULL)
                err = 9;
            else {
                reply_begin(dev, P9_RGETLOCK, tag);
                p8(dev, 2); /* P9_LOCK_TYPE_UNLCK: nobody else holds it */
                p64(dev, start);
                p64(dev, length);
                p32(dev, procid);
                pstr(dev, cid, clen);
            }
            break;
        }

        case P9_TXATTRWALK:
        case P9_TXATTRCREATE:
            err = 95; /* EOPNOTSUPP */
            break;

        default:
            virtio_9p_log("9P: unsupported T%u\n", type);
            err = 95;
            break;
    }

    if (!err && dev->in_bad)
        err = 22;
    if (err)
        reply_error(dev, tag, err);
}

static void
virtio_9p_queue_notify(virtio_dev_t *vdev, UNUSED(int q))
{
    virtio_9p_t *dev  = (virtio_9p_t *) vdev->priv;
    int          done = 0;

    while (virtio_queue_pop(vdev, 0, dev->elem)) {
        uint32_t len = dev->elem->out_len;
        uint32_t written;

        if (len > (P9_MSIZE_MAX + P9_IOHDR))
            len = P9_MSIZE_MAX + P9_IOHDR;
        dev->in_len  = virtio_elem_read(dev->elem, 0, dev->in, len);
        dev->out_max = dev->elem->in_len;
        if (dev->out_max > (P9_MSIZE_MAX + P9_IOHDR))
            dev->out_max = P9_MSIZE_MAX + P9_IOHDR;

        /* No room for even an error reply: hand it back unanswered. */
        if (dev->out_max < (P9_HDR + 4)) {
            virtio_queue_push(vdev, 0, dev->elem, 0);
            done++;
            continue;
        }

        virtio_9p_request(dev);

        if (dev->out_pos > dev->out_max) {
            /* The reply doesn't fit what the driver gave: an error does. */
            uint16_t tag = dev->in[5] | (dev->in[6] << 8);

            reply_error(dev, tag, 90); /* EMSGSIZE */
        }
        dev->out[0] = dev->out_pos & 0xff;
        dev->out[1] = (dev->out_pos >> 8) & 0xff;
        dev->out[2] = (dev->out_pos >> 16) & 0xff;
        dev->out[3] = dev->out_pos >> 24;

        written = virtio_elem_write(dev->elem, 0, dev->out, dev->out_pos);
        virtio_queue_push(vdev, 0, dev->elem, written);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, 0);
}

static void
virtio_9p_reset(virtio_dev_t *vdev)
{
    fid_free_all((virtio_9p_t *) vdev->priv);
}

static const virtio_ops_t virtio_9p_ops = {
    .queue_notify = virtio_9p_queue_notify,
    .reset        = virtio_9p_reset
};

static void *
virtio_9p_init(const device_t *info)
{
    virtio_9p_t *dev  = calloc(1, sizeof(virtio_9p_t));
    const char  *root = device_get_config_string("path");
    const char  *tag  = device_get_config_string("tag");
    size_t       tlen;

    if ((tag == NULL) || (tag[0] == '\0'))
        tag = "host";
    tlen = strlen(tag);
    if (tlen > 64)
        tlen = 64;

    dev->elem  = calloc(1, sizeof(virtio_elem_t));
    dev->in    = malloc(P9_MSIZE_MAX + P9_IOHDR);
    dev->out   = malloc(P9_MSIZE_MAX + P9_IOHDR);
    dev->msize = 8192;

    if ((root != NULL) && (root[0] != '\0')) {
        dev->fs = hostfs_open(root, device_get_config_int("read_only"));
        if (dev->fs == NULL)
            warning("VirtIO 9P: could not open the shared folder \"%s\"\n", root);
    }
    /* Without a folder, attaches fail (ENOENT). */

    dev->config_len = 2 + (uint32_t) tlen;
    dev->config     = calloc(1, dev->config_len);
    dev->config[0]  = tlen & 0xff;
    dev->config[1]  = tlen >> 8;
    memcpy(dev->config + 2, tag, tlen);

    dev->vdev.name          = info->name;
    dev->vdev.type          = VIRTIO_ID_9P;
    dev->vdev.legacy        = 1;
    dev->vdev.class_code    = 0x000200; /* as QEMU's virtio-9p-pci */
    dev->vdev.host_features = VIRTIO_BIT(VIRTIO_9P_MOUNT_TAG);
    dev->vdev.config        = dev->config;
    dev->vdev.config_len    = dev->config_len;
    dev->vdev.ops           = &virtio_9p_ops;
    dev->vdev.priv          = dev;

    virtio_add_queue(&dev->vdev, 0, 128);
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    return dev;
}

static void
virtio_9p_close(void *priv)
{
    virtio_9p_t *dev = (virtio_9p_t *) priv;

    fid_free_all(dev);
    virtio_pci_close(&dev->vdev);
    hostfs_close(dev->fs);
    free(dev->config);
    free(dev->in);
    free(dev->out);
    free(dev->elem);
    free(dev);
}

static void
virtio_9p_pci_reset(void *priv)
{
    virtio_pci_reset(&((virtio_9p_t *) priv)->vdev);
}

// clang-format off
static const device_config_t virtio_9p_config[] = {
    {
        .name           = "path",
        .description    = "Shared folder",
        .type           = CONFIG_STRING,
        .default_string = "",
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "tag",
        .description    = "Mount tag",
        .type           = CONFIG_STRING,
        .default_string = "host",
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "read_only",
        .description    = "Read-only",
        .type           = CONFIG_BINARY,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};
// clang-format on

const device_t virtio_9p_device = {
    .name          = "VirtIO 9P Shared Folder",
    .internal_name = "virtio_9p",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = virtio_9p_init,
    .close         = virtio_9p_close,
    .reset         = virtio_9p_pci_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = virtio_9p_config
};

#endif /* VIRTIO_HOST_POSIX */
