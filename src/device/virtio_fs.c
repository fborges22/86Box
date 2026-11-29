/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO file system device (VirtIO 1.2, section 5.11): a host
 *          folder shared with the guest through FUSE requests, which Linux
 *          (5.4 and later) mounts with
 *
 *              mount -t virtiofs <tag> <dir>
 *
 *          Queue 0 is the high priority queue (FORGET, INTERRUPT), queue 1
 *          the one request queue. Each request is a FUSE request in its
 *          readable part and room for the reply in its writable part;
 *          requests are served synchronously. No DAX window, no
 *          notifications, no extended attributes, no locks (the guest's
 *          kernel keeps them locally).
 *
 *          Files are reached as the user running 86Box: ownership changes
 *          are accepted and ignored, as with the 9P device.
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

/* FUSE opcodes. */
enum {
    FUSE_LOOKUP = 1, FUSE_FORGET, FUSE_GETATTR, FUSE_SETATTR, FUSE_READLINK,
    FUSE_SYMLINK, FUSE_MKNOD = 8, FUSE_MKDIR, FUSE_UNLINK, FUSE_RMDIR,
    FUSE_RENAME, FUSE_LINK, FUSE_OPEN, FUSE_READ, FUSE_WRITE, FUSE_STATFS,
    FUSE_RELEASE, FUSE_FSYNC = 20, FUSE_SETXATTR, FUSE_GETXATTR,
    FUSE_LISTXATTR, FUSE_REMOVEXATTR, FUSE_FLUSH, FUSE_INIT, FUSE_OPENDIR,
    FUSE_READDIR, FUSE_RELEASEDIR, FUSE_FSYNCDIR, FUSE_GETLK, FUSE_SETLK,
    FUSE_SETLKW, FUSE_ACCESS, FUSE_CREATE, FUSE_INTERRUPT, FUSE_BMAP,
    FUSE_DESTROY, FUSE_IOCTL, FUSE_POLL, FUSE_NOTIFY_REPLY, FUSE_BATCH_FORGET,
    FUSE_FALLOCATE, FUSE_READDIRPLUS, FUSE_RENAME2, FUSE_LSEEK,
    FUSE_COPY_FILE_RANGE, FUSE_SETUPMAPPING, FUSE_REMOVEMAPPING, FUSE_SYNCFS
};

#    define FUSE_KERNEL_VERSION       7
#    define FUSE_KERNEL_MINOR_VERSION 31
#    define FUSE_ROOT_ID              1

#    define FUSE_ASYNC_READ (1u << 0)
#    define FUSE_BIG_WRITES (1u << 5)
#    define FUSE_MAX_PAGES  (1u << 22)

#    define FATTR_MODE      (1u << 0)
#    define FATTR_UID       (1u << 1)
#    define FATTR_GID       (1u << 2)
#    define FATTR_SIZE      (1u << 3)
#    define FATTR_ATIME     (1u << 4)
#    define FATTR_MTIME     (1u << 5)
#    define FATTR_FH        (1u << 6)
#    define FATTR_ATIME_NOW (1u << 7)
#    define FATTR_MTIME_NOW (1u << 8)

#    define IN_HDR  40
#    define OUT_HDR 16
#    define ATTR_SZ 88

#    define FS_MAX_PAGES 64
#    define FS_MAX_WRITE (FS_MAX_PAGES * 4096)
#    define FS_BUF       (FS_MAX_WRITE + 4096)

#    define CFG_TAG     0
#    define CFG_TAG_LEN 36
#    define CFG_NUM_RQ  36
#    define CFG_NOTIFY  40
#    define CFG_LEN     44

#    define NODE_BUCKETS 512

/* Validity of the attributes and entries the guest caches, in seconds:
   the host can change the folder behind its back. */
#    define FS_TTL 1

#    ifdef ENABLE_VIRTIO_FS_LOG
int virtio_fs_do_log = ENABLE_VIRTIO_FS_LOG;

static void
virtio_fs_log(const char *fmt, ...)
{
    va_list ap;

    if (virtio_fs_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#    else
#        define virtio_fs_log(fmt, ...)
#    endif

typedef struct fs_node_t {
    uint64_t          nodeid;
    uint64_t          nlookup;
    int               detached; /* its path names another file now, or none */
    char             *path;
    struct fs_node_t *next;
} fs_node_t;

typedef struct fs_handle_t {
    int      fd;  /* -1: free */
    DIR     *dir;
    uint64_t dir_pos;
} fs_handle_t;

typedef struct virtio_fs_t {
    virtio_dev_t   vdev;
    uint8_t        config[CFG_LEN];
    hostfs_t      *fs;
    virtio_elem_t *elem;

    fs_node_t     *nodes[NODE_BUCKETS];
    uint64_t       next_nodeid;

    fs_handle_t   *handles;
    uint32_t       num_handles;

    uint8_t       *in;
    uint32_t       in_len;
    uint8_t       *out;
    uint32_t       out_len; /* reply length so far (after the header) */
    uint32_t       out_max;
} virtio_fs_t;

/* ---------------------------------------------------------------------------
 * Little-endian helpers.
 * ------------------------------------------------------------------------- */

static uint32_t
rd32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t) p[3] << 24);
}

static uint64_t
rd64(const uint8_t *p)
{
    return rd32(p) | ((uint64_t) rd32(p + 4) << 32);
}

static void
wr32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff;
    p[3] = v >> 24;
}

static void
wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t) v);
    wr32(p + 4, (uint32_t) (v >> 32));
}

/* Room for `n` more bytes of reply payload; NULL if it doesn't fit. */
static uint8_t *
out_take(virtio_fs_t *dev, uint32_t n)
{
    uint8_t *p;

    if ((dev->out_max < OUT_HDR) || (n > (dev->out_max - OUT_HDR - dev->out_len)))
        return NULL;
    p = dev->out + OUT_HDR + dev->out_len;
    memset(p, 0, n);
    dev->out_len += n;

    return p;
}

/* A NUL-terminated name in the request at *pos, checked. */
static const char *
in_name(virtio_fs_t *dev, uint32_t *pos, size_t *len)
{
    const char *s = (const char *) dev->in + *pos;
    size_t      n = 0;

    while (((*pos + n) < dev->in_len) && (s[n] != '\0'))
        n++;
    if ((*pos + n) >= dev->in_len)
        return NULL;
    *pos += (uint32_t) n + 1;
    *len = n;

    return s;
}

/* ---------------------------------------------------------------------------
 * Nodes and handles.
 * ------------------------------------------------------------------------- */

static fs_node_t *
node_get(virtio_fs_t *dev, uint64_t nodeid)
{
    for (fs_node_t *n = dev->nodes[nodeid % NODE_BUCKETS]; n; n = n->next) {
        if (n->nodeid == nodeid)
            return n;
    }

    return NULL;
}

static fs_node_t *
node_by_path(virtio_fs_t *dev, const char *path)
{
    for (int b = 0; b < NODE_BUCKETS; b++) {
        for (fs_node_t *n = dev->nodes[b]; n; n = n->next) {
            if (!n->detached && !strcmp(n->path, path))
                return n;
        }
    }

    return NULL;
}

/* The file at `path` (and anything under it) is gone or replaced: its
   nodes no longer stand for that path, so that a node ID never reaches a
   different file. Their open handles keep working. */
static void
node_detach(virtio_fs_t *dev, const char *path)
{
    size_t len = strlen(path);

    for (int b = 0; b < NODE_BUCKETS; b++) {
        for (fs_node_t *n = dev->nodes[b]; n; n = n->next) {
            if ((n->nodeid != FUSE_ROOT_ID) && !strncmp(n->path, path, len) &&
                ((n->path[len] == '\0') || (n->path[len] == '/')))
                n->detached = 1;
        }
    }
}

/* The node for `path` (taken over), its lookup count raised. */
static fs_node_t *
node_ref(virtio_fs_t *dev, char *path)
{
    fs_node_t *n = node_by_path(dev, path);

    if (n != NULL) {
        free(path);
        n->nlookup++;
        return n;
    }

    n          = calloc(1, sizeof(fs_node_t));
    n->nodeid  = dev->next_nodeid++;
    n->nlookup = 1;
    n->path    = path;
    n->next    = dev->nodes[n->nodeid % NODE_BUCKETS];
    dev->nodes[n->nodeid % NODE_BUCKETS] = n;

    return n;
}

static void
node_forget(virtio_fs_t *dev, uint64_t nodeid, uint64_t count)
{
    fs_node_t **pp;

    if (nodeid == FUSE_ROOT_ID)
        return;

    pp = &dev->nodes[nodeid % NODE_BUCKETS];
    for (fs_node_t *n = *pp; n; pp = &n->next, n = n->next) {
        if (n->nodeid != nodeid)
            continue;
        n->nlookup = (count >= n->nlookup) ? 0 : (n->nlookup - count);
        if (n->nlookup == 0) {
            *pp = n->next;
            free(n->path);
            free(n);
        }
        return;
    }
}

static void
node_renamed(virtio_fs_t *dev, const char *from, const char *to)
{
    size_t flen = strlen(from);
    size_t tlen = strlen(to);

    for (int b = 0; b < NODE_BUCKETS; b++) {
        for (fs_node_t *n = dev->nodes[b]; n; n = n->next) {
            if ((n->nodeid == FUSE_ROOT_ID) || strncmp(n->path, from, flen) ||
                ((n->path[flen] != '\0') && (n->path[flen] != '/')))
                continue;

            char *np = malloc(tlen + strlen(n->path + flen) + 1);

            memcpy(np, to, tlen);
            strcpy(np + tlen, n->path + flen);
            free(n->path);
            n->path = np;
        }
    }
}

static uint64_t
handle_new(virtio_fs_t *dev, int fd, DIR *dir)
{
    uint32_t i;

    for (i = 0; i < dev->num_handles; i++) {
        if ((dev->handles[i].fd < 0) && (dev->handles[i].dir == NULL))
            break;
    }
    if (i == dev->num_handles) {
        uint32_t n = dev->num_handles ? (dev->num_handles * 2) : 64;

        dev->handles = realloc(dev->handles, n * sizeof(fs_handle_t));
        for (uint32_t j = dev->num_handles; j < n; j++) {
            dev->handles[j].fd  = -1;
            dev->handles[j].dir = NULL;
        }
        dev->num_handles = n;
    }

    dev->handles[i].fd      = fd;
    dev->handles[i].dir     = dir;
    dev->handles[i].dir_pos = 0;

    return (uint64_t) i + 1;
}

static fs_handle_t *
handle_get(virtio_fs_t *dev, uint64_t fh)
{
    if ((fh == 0) || (fh > dev->num_handles))
        return NULL;
    if ((dev->handles[fh - 1].fd < 0) && (dev->handles[fh - 1].dir == NULL))
        return NULL;

    return &dev->handles[fh - 1];
}

static void
handle_free(virtio_fs_t *dev, uint64_t fh)
{
    fs_handle_t *h = handle_get(dev, fh);

    if (h == NULL)
        return;
    if (h->dir != NULL)
        closedir(h->dir);
    else if (h->fd >= 0)
        close(h->fd);
    h->fd  = -1;
    h->dir = NULL;
}

static void
fs_free_all(virtio_fs_t *dev)
{
    for (uint32_t i = 0; i < dev->num_handles; i++)
        handle_free(dev, (uint64_t) i + 1);
    for (int b = 0; b < NODE_BUCKETS; b++) {
        while (dev->nodes[b] != NULL) {
            fs_node_t *n = dev->nodes[b];

            dev->nodes[b] = n->next;
            free(n->path);
            free(n);
        }
    }

    /* The root is always there. */
    dev->next_nodeid = FUSE_ROOT_ID;
    node_ref(dev, strdup(""));
}

/* ---------------------------------------------------------------------------
 * Replies.
 * ------------------------------------------------------------------------- */

static void
put_attr(uint8_t *a, const struct stat *st)
{
    wr64(a + 0, (uint64_t) st->st_ino);
    wr64(a + 8, (uint64_t) st->st_size);
    wr64(a + 16, (uint64_t) st->st_blocks);
#    if defined(__APPLE__)
    wr64(a + 24, (uint64_t) st->st_atimespec.tv_sec);
    wr64(a + 32, (uint64_t) st->st_mtimespec.tv_sec);
    wr64(a + 40, (uint64_t) st->st_ctimespec.tv_sec);
    wr32(a + 48, (uint32_t) st->st_atimespec.tv_nsec);
    wr32(a + 52, (uint32_t) st->st_mtimespec.tv_nsec);
    wr32(a + 56, (uint32_t) st->st_ctimespec.tv_nsec);
#    else
    wr64(a + 24, (uint64_t) st->st_atim.tv_sec);
    wr64(a + 32, (uint64_t) st->st_mtim.tv_sec);
    wr64(a + 40, (uint64_t) st->st_ctim.tv_sec);
    wr32(a + 48, (uint32_t) st->st_atim.tv_nsec);
    wr32(a + 52, (uint32_t) st->st_mtim.tv_nsec);
    wr32(a + 56, (uint32_t) st->st_ctim.tv_nsec);
#    endif
    wr32(a + 60, hostfs_linux_mode(st->st_mode));
    wr32(a + 64, (uint32_t) st->st_nlink);
    wr32(a + 68, (uint32_t) st->st_uid);
    wr32(a + 72, (uint32_t) st->st_gid);
    wr32(a + 76, (uint32_t) st->st_rdev);
    wr32(a + 80, (uint32_t) st->st_blksize);
    wr32(a + 84, 0);
}

/* fuse_entry_out for `path` (taken over): looks the node up. */
static int
reply_entry(virtio_fs_t *dev, char *path)
{
    struct stat st;
    int         err = hostfs_lstat(dev->fs, path, &st);
    uint8_t    *e;
    fs_node_t  *n;

    if (err) {
        free(path);
        return err;
    }
    if ((e = out_take(dev, 40 + ATTR_SZ)) == NULL) {
        free(path);
        return -22;
    }

    n = node_ref(dev, path);
    wr64(e + 0, n->nodeid);
    wr64(e + 8, 0);      /* generation */
    wr64(e + 16, FS_TTL); /* entry_valid */
    wr64(e + 24, FS_TTL); /* attr_valid */
    put_attr(e + 40, &st);

    return 0;
}

static int
reply_attr(virtio_fs_t *dev, const struct stat *st)
{
    uint8_t *a = out_take(dev, 16 + ATTR_SZ);

    if (a == NULL)
        return -22;
    wr64(a, FS_TTL);
    put_attr(a + 16, st);

    return 0;
}

static int
reply_open(virtio_fs_t *dev, uint64_t fh)
{
    uint8_t *o = out_take(dev, 16);

    if (o == NULL)
        return -22;
    wr64(o, fh);

    return 0;
}

/* ---------------------------------------------------------------------------
 * Requests. Each returns 0 or a negative Linux errno; a positive value
 * means "no reply" (FORGET).
 * ------------------------------------------------------------------------- */

#    define NEED(n)                      \
        do {                             \
            if ((pos + (n)) > dev->in_len) \
                return -22;              \
        } while (0)

static int
fs_child(virtio_fs_t *dev, const fs_node_t *parent, uint32_t *pos, char **path)
{
    size_t      len;
    const char *name = in_name(dev, pos, &len);

    if ((name == NULL) || !hostfs_name_ok(name, len))
        return -22;
    *path = hostfs_join(parent->path, name, len);

    return 0;
}

static int
fs_open(virtio_fs_t *dev, const fs_node_t *n, uint32_t flags, int dir)
{
    int fd;
    DIR *d = NULL;

    if (dir)
        flags = LINUX_O_DIRECTORY;
    flags &= ~(LINUX_O_CREAT | LINUX_O_EXCL);

    fd = hostfs_openf(dev->fs, n->path, flags, 0);
    if (fd < 0)
        return fd;
    if (dir && ((d = fdopendir(fd)) == NULL)) {
        int e = -hostfs_linux_errno(errno);

        close(fd);
        return e;
    }

    return reply_open(dev, handle_new(dev, fd, d));
}

static int
fs_readdir(virtio_fs_t *dev, fs_node_t *n, uint32_t pos)
{
    uint64_t     fh;
    uint64_t     offset;
    uint32_t     size;
    fs_handle_t *h;

    NEED(24);
    fh     = rd64(dev->in + pos);
    offset = rd64(dev->in + pos + 8);
    size   = rd32(dev->in + pos + 16);
    h      = handle_get(dev, fh);
    if ((h == NULL) || (h->dir == NULL))
        return -9;

    if (offset != h->dir_pos) {
        rewinddir(h->dir);
        h->dir_pos = 0;
        while ((h->dir_pos < offset) && (readdir(h->dir) != NULL))
            h->dir_pos++;
    }

    for (;;) {
        long           tpos = telldir(h->dir);
        struct dirent *de   = readdir(h->dir);
        size_t         nlen;
        uint32_t       reclen;
        uint8_t       *d;
        struct stat    st;
        char          *path;

        if (de == NULL)
            break;

        nlen   = strlen(de->d_name);
        reclen = (uint32_t) ((24 + nlen + 7) & ~7u);
        if (((dev->out_len + reclen) > size) || ((d = out_take(dev, reclen)) == NULL)) {
            seekdir(h->dir, tpos);
            break;
        }

        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
            path = strdup(!strcmp(de->d_name, ".") ? n->path : "");
        else
            path = hostfs_join(n->path, de->d_name, nlen);
        if (hostfs_lstat(dev->fs, path, &st) != 0) {
            memset(&st, 0, sizeof(st));
            st.st_ino  = de->d_ino;
            st.st_mode = S_IFREG;
        }
        free(path);

        h->dir_pos++;
        wr64(d + 0, (uint64_t) st.st_ino);
        wr64(d + 8, h->dir_pos);
        wr32(d + 16, (uint32_t) nlen);
        wr32(d + 20, hostfs_linux_dtype(st.st_mode));
        memcpy(d + 24, de->d_name, nlen);
    }

    return 0;
}

static int
fs_setattr(virtio_fs_t *dev, fs_node_t *n, uint32_t pos)
{
    uint32_t     valid;
    fs_handle_t *h = NULL;
    struct stat  st;
    int          err;

    NEED(88);
    valid = rd32(dev->in + pos);
    if (valid & FATTR_FH)
        h = handle_get(dev, rd64(dev->in + pos + 8));

    if (valid & FATTR_MODE) {
        if ((err = hostfs_chmod(dev->fs, n->path, rd32(dev->in + pos + 68))))
            return err;
    }
    if (valid & FATTR_SIZE) {
        uint64_t size = rd64(dev->in + pos + 16);

        if ((h != NULL) && (h->fd >= 0) && (h->dir == NULL))
            err = ftruncate(h->fd, (off_t) size) ? -hostfs_linux_errno(errno) : 0;
        else
            err = hostfs_truncate(dev->fs, n->path, size);
        if (err)
            return err;
    }
    if (valid & (FATTR_ATIME | FATTR_MTIME | FATTR_ATIME_NOW | FATTR_MTIME_NOW)) {
        long an = HOSTFS_UTIME_OMIT;
        long mn = HOSTFS_UTIME_OMIT;

        if (valid & FATTR_ATIME_NOW)
            an = HOSTFS_UTIME_NOW;
        else if (valid & FATTR_ATIME)
            an = (long) rd32(dev->in + pos + 56);
        if (valid & FATTR_MTIME_NOW)
            mn = HOSTFS_UTIME_NOW;
        else if (valid & FATTR_MTIME)
            mn = (long) rd32(dev->in + pos + 60);
        err = hostfs_utimens(dev->fs, n->path, (int64_t) rd64(dev->in + pos + 32), an,
                             (int64_t) rd64(dev->in + pos + 40), mn);
        if (err)
            return err;
    }
    /* UID/GID: the files belong to the user running 86Box; accepted. */

    if ((err = hostfs_lstat(dev->fs, n->path, &st)))
        return err;

    return reply_attr(dev, &st);
}

static int
fs_rename(virtio_fs_t *dev, fs_node_t *n, uint32_t pos, int with_flags)
{
    fs_node_t *nd;
    char      *from;
    char      *to;
    int        err;

    NEED(with_flags ? 16 : 8);
    nd = node_get(dev, rd64(dev->in + pos));
    if (with_flags && rd32(dev->in + pos + 8))
        return -22; /* RENAME_NOREPLACE / EXCHANGE / WHITEOUT */
    pos += with_flags ? 16 : 8;
    if (nd == NULL)
        return -2;

    if ((err = fs_child(dev, n, &pos, &from)))
        return err;
    if ((err = fs_child(dev, nd, &pos, &to))) {
        free(from);
        return err;
    }

    err = hostfs_rename(dev->fs, from, to);
    if (!err) {
        node_detach(dev, to); /* whatever it replaced */
        node_renamed(dev, from, to);
    }
    free(from);
    free(to);

    return err;
}

static int
fs_request(virtio_fs_t *dev, uint32_t opcode, fs_node_t *n)
{
    uint32_t pos = IN_HDR;
    char    *path;
    int      err;

    switch (opcode) {
        case FUSE_INIT: {
            uint32_t major;
            uint32_t flags;
            uint8_t *o;

            NEED(16);
            major = rd32(dev->in + pos);
            flags = rd32(dev->in + pos + 12);
            if (major < FUSE_KERNEL_VERSION)
                return -71; /* EPROTO */
            if ((o = out_take(dev, 64)) == NULL)
                return -22;
            wr32(o + 0, FUSE_KERNEL_VERSION);
            wr32(o + 4, FUSE_KERNEL_MINOR_VERSION);
            wr32(o + 8, rd32(dev->in + pos + 8)); /* max_readahead */
            wr32(o + 12, flags & (FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_MAX_PAGES));
            o[16] = 16;                           /* max_background */
            o[18] = 12;                           /* congestion_threshold */
            wr32(o + 20, FS_MAX_WRITE);
            wr32(o + 24, 1);                      /* time_gran: 1 ns */
            o[28] = FS_MAX_PAGES & 0xff;
            o[29] = FS_MAX_PAGES >> 8;
            return 0;
        }

        case FUSE_DESTROY:
            fs_free_all(dev);
            return 0;

        case FUSE_LOOKUP:
            if ((err = fs_child(dev, n, &pos, &path)))
                return err;
            return reply_entry(dev, path);

        case FUSE_FORGET:
            NEED(8);
            node_forget(dev, n->nodeid, rd64(dev->in + pos));
            return 1;

        case FUSE_BATCH_FORGET: {
            uint32_t count;

            NEED(8);
            count = rd32(dev->in + pos);
            pos += 8;
            for (uint32_t i = 0; (i < count) && ((pos + 16) <= dev->in_len); i++, pos += 16)
                node_forget(dev, rd64(dev->in + pos), rd64(dev->in + pos + 8));
            return 1;
        }

        case FUSE_GETATTR: {
            struct stat  st;
            fs_handle_t *h = NULL;

            /* FUSE_GETATTR_FH: the open file's own attributes. */
            if (((pos + 16) <= dev->in_len) && (rd32(dev->in + pos) & 1))
                h = handle_get(dev, rd64(dev->in + pos + 8));
            if ((h != NULL) && (h->dir == NULL)) {
                if (fstat(h->fd, &st))
                    return -hostfs_linux_errno(errno);
            } else if (n->detached)
                return -116; /* ESTALE */
            else if ((err = hostfs_lstat(dev->fs, n->path, &st)))
                return err;
            return reply_attr(dev, &st);
        }

        case FUSE_SETATTR:
            return fs_setattr(dev, n, pos);

        case FUSE_READLINK: {
            char     buf[4096];
            int      len = hostfs_readlink(dev->fs, n->path, buf, sizeof(buf));
            uint8_t *o;

            if (len < 0)
                return len;
            if ((o = out_take(dev, (uint32_t) len)) == NULL)
                return -22;
            memcpy(o, buf, (size_t) len);
            return 0;
        }

        case FUSE_SYMLINK: {
            size_t      tlen;
            const char *target;

            if ((err = fs_child(dev, n, &pos, &path)))
                return err;
            if ((target = in_name(dev, &pos, &tlen)) == NULL) {
                free(path);
                return -22;
            }
            if ((err = hostfs_symlink(dev->fs, target, path))) {
                free(path);
                return err;
            }
            return reply_entry(dev, path);
        }

        case FUSE_MKNOD:
        case FUSE_MKDIR: {
            uint32_t mode;
            uint32_t umask;

            NEED(opcode == FUSE_MKNOD ? 16 : 8);
            mode  = rd32(dev->in + pos);
            umask = rd32(dev->in + pos + ((opcode == FUSE_MKNOD) ? 8 : 4));
            pos += (opcode == FUSE_MKNOD) ? 16 : 8;
            if ((err = fs_child(dev, n, &pos, &path)))
                return err;
            if (opcode == FUSE_MKDIR)
                err = hostfs_mkdir(dev->fs, path, mode & ~umask);
            else
                err = hostfs_mknod(dev->fs, path, (mode & LINUX_S_IFMT) | ((mode & 07777) & ~umask), 0);
            if (err) {
                free(path);
                return err;
            }
            return reply_entry(dev, path);
        }

        case FUSE_UNLINK:
        case FUSE_RMDIR:
            if ((err = fs_child(dev, n, &pos, &path)))
                return err;
            err = hostfs_unlink(dev->fs, path, opcode == FUSE_RMDIR);
            if (!err)
                node_detach(dev, path);
            free(path);
            return err;

        case FUSE_RENAME:
            return fs_rename(dev, n, pos, 0);

        case FUSE_RENAME2:
            return fs_rename(dev, n, pos, 1);

        case FUSE_LINK: {
            fs_node_t *old;

            NEED(8);
            old = node_get(dev, rd64(dev->in + pos));
            pos += 8;
            if (old == NULL)
                return -2;
            if ((err = fs_child(dev, n, &pos, &path)))
                return err;
            if ((err = hostfs_link(dev->fs, old->path, path))) {
                free(path);
                return err;
            }
            return reply_entry(dev, path);
        }

        case FUSE_OPEN:
        case FUSE_OPENDIR:
            NEED(8);
            return fs_open(dev, n, rd32(dev->in + pos), opcode == FUSE_OPENDIR);

        case FUSE_CREATE: {
            uint32_t flags;
            uint32_t mode;
            uint32_t umask;
            int      fd;

            NEED(16);
            flags = rd32(dev->in + pos);
            mode  = rd32(dev->in + pos + 4);
            umask = rd32(dev->in + pos + 8);
            pos += 16;
            if ((err = fs_child(dev, n, &pos, &path)))
                return err;
            fd = hostfs_openf(dev->fs, path, flags | LINUX_O_CREAT, (mode & 07777) & ~umask);
            if (fd < 0) {
                free(path);
                return fd;
            }
            if ((err = reply_entry(dev, path))) {
                close(fd);
                return err;
            }
            return reply_open(dev, handle_new(dev, fd, NULL));
        }

        case FUSE_READ: {
            fs_handle_t *h;
            uint32_t     size;
            uint8_t     *o;
            ssize_t      got;

            NEED(24);
            h    = handle_get(dev, rd64(dev->in + pos));
            size = rd32(dev->in + pos + 16);
            if ((h == NULL) || (h->dir != NULL))
                return -9;
            if (size > (dev->out_max - OUT_HDR))
                size = dev->out_max - OUT_HDR;
            if ((o = out_take(dev, size)) == NULL)
                return -22;
            got = pread(h->fd, o, size, (off_t) rd64(dev->in + pos + 8));
            if (got < 0)
                return -hostfs_linux_errno(errno);
            dev->out_len -= size - (uint32_t) got;
            return 0;
        }

        case FUSE_WRITE: {
            fs_handle_t *h;
            uint32_t     size;
            uint8_t     *o;
            ssize_t      put;

            NEED(40);
            h    = handle_get(dev, rd64(dev->in + pos));
            size = rd32(dev->in + pos + 16);
            if ((h == NULL) || (h->dir != NULL))
                return -9;
            if (size > (dev->in_len - pos - 40)) /* NEED(40) holds */
                return -22;
            put = pwrite(h->fd, dev->in + pos + 40, size, (off_t) rd64(dev->in + pos + 8));
            if (put < 0)
                return -hostfs_linux_errno(errno);
            if ((o = out_take(dev, 8)) == NULL)
                return -22;
            wr32(o, (uint32_t) put);
            return 0;
        }

        case FUSE_STATFS: {
            hostfs_statfs_t s;
            uint8_t        *o;

            if ((err = hostfs_statfs(dev->fs, &s)))
                return err;
            if ((o = out_take(dev, 80)) == NULL)
                return -22;
            wr64(o + 0, s.blocks);
            wr64(o + 8, s.bfree);
            wr64(o + 16, s.bavail);
            wr64(o + 24, s.files);
            wr64(o + 32, s.ffree);
            wr32(o + 40, s.bsize);
            wr32(o + 44, s.namelen);
            wr32(o + 48, s.bsize); /* frsize */
            return 0;
        }

        case FUSE_RELEASE:
        case FUSE_RELEASEDIR:
            NEED(8);
            handle_free(dev, rd64(dev->in + pos));
            return 0;

        case FUSE_FLUSH:
            return 0;

        case FUSE_FSYNC:
        case FUSE_FSYNCDIR: {
            fs_handle_t *h;

            NEED(8);
            h = handle_get(dev, rd64(dev->in + pos));
            if (h == NULL)
                return -9;
            if (h->dir == NULL)
                fsync(h->fd);
            return 0;
        }

        case FUSE_SYNCFS:
            return 0;

        case FUSE_READDIR:
            return fs_readdir(dev, n, pos);

        case FUSE_INTERRUPT:
            return 1; /* requests complete at once: nothing to interrupt */

        default:
            /* XATTR, locks, ACCESS, IOCTL, POLL, FALLOCATE, LSEEK...: the
               kernel then does without. */
            virtio_fs_log("VirtIO-FS: unsupported opcode %u\n", opcode);
            return -38; /* ENOSYS */
    }
}

static void
virtio_fs_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_fs_t *dev  = (virtio_fs_t *) vdev->priv;
    int          done = 0;

    while (virtio_queue_pop(vdev, q, dev->elem)) {
        uint32_t   len = dev->elem->out_len;
        uint32_t   written = 0;
        uint32_t   opcode;
        uint64_t   unique;
        fs_node_t *n;
        int        ret;

        if (len > FS_BUF)
            len = FS_BUF;
        dev->in_len  = virtio_elem_read(dev->elem, 0, dev->in, len);
        dev->out_max = dev->elem->in_len;
        if (dev->out_max > FS_BUF)
            dev->out_max = FS_BUF;
        dev->out_len = 0;

        /* A request without its header, or without room for a reply
           header, is handed back unanswered. */
        if ((dev->in_len < IN_HDR) || (dev->out_max < OUT_HDR)) {
            virtio_queue_push(vdev, q, dev->elem, 0);
            done++;
            continue;
        }

        opcode = rd32(dev->in + 4);
        unique = rd64(dev->in + 8);
        if (rd32(dev->in) < dev->in_len)
            dev->in_len = rd32(dev->in);

        n = node_get(dev, rd64(dev->in + 16));
        if (dev->fs == NULL)
            ret = -2; /* ENOENT: no shared folder */
        else if ((n == NULL) && (opcode != FUSE_INIT) && (opcode != FUSE_DESTROY) &&
                 (opcode != FUSE_BATCH_FORGET) && (opcode != FUSE_INTERRUPT))
            ret = (opcode == FUSE_FORGET) ? 1 : -2;
        else if ((n != NULL) && n->detached &&
                 (opcode != FUSE_FORGET) && (opcode != FUSE_GETATTR) && (opcode != FUSE_READ) &&
                 (opcode != FUSE_WRITE) && (opcode != FUSE_RELEASE) && (opcode != FUSE_RELEASEDIR) &&
                 (opcode != FUSE_FLUSH) && (opcode != FUSE_FSYNC) && (opcode != FUSE_FSYNCDIR) &&
                 (opcode != FUSE_READDIR))
            ret = -116; /* ESTALE: the path names another file now */
        else
            ret = fs_request(dev, opcode, n);

        virtio_fs_log("VirtIO-FS: op %u node %llu -> %d\n", opcode, (unsigned long long) rd64(dev->in + 16), ret);

        if ((ret <= 0) && (dev->out_max >= OUT_HDR)) {
            if (ret < 0)
                dev->out_len = 0;
            wr32(dev->out, OUT_HDR + dev->out_len);
            wr32(dev->out + 4, (uint32_t) ret);
            wr64(dev->out + 8, unique);
            written = virtio_elem_write(dev->elem, 0, dev->out, OUT_HDR + dev->out_len);
        }

        virtio_queue_push(vdev, q, dev->elem, written);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, q);
}

static void
virtio_fs_reset(virtio_dev_t *vdev)
{
    fs_free_all((virtio_fs_t *) vdev->priv);
}

static const virtio_ops_t virtio_fs_ops = {
    .queue_notify = virtio_fs_queue_notify,
    .reset        = virtio_fs_reset
};

static void *
virtio_fs_init(const device_t *info)
{
    virtio_fs_t *dev  = calloc(1, sizeof(virtio_fs_t));
    const char  *root = device_get_config_string("path");
    const char  *tag  = device_get_config_string("tag");

    if ((tag == NULL) || (tag[0] == '\0'))
        tag = "host";

    dev->elem = calloc(1, sizeof(virtio_elem_t));
    dev->in   = malloc(FS_BUF);
    dev->out  = malloc(FS_BUF);

    if ((root != NULL) && (root[0] != '\0')) {
        dev->fs = hostfs_open(root, device_get_config_int("read_only"));
        if (dev->fs == NULL)
            warning("VirtIO-FS: could not open the shared folder \"%s\"\n", root);
    }

    fs_free_all(dev);

    strncpy((char *) dev->config + CFG_TAG, tag, CFG_TAG_LEN);
    dev->vdev.config = dev->config;
    virtio_config_set32(&dev->vdev, CFG_NUM_RQ, 1);

    dev->vdev.name       = info->name;
    dev->vdev.type       = VIRTIO_ID_FS;
    dev->vdev.legacy     = 0;
    dev->vdev.class_code = 0x018000; /* other mass storage controller */
    dev->vdev.config_len = CFG_LEN;
    dev->vdev.ops        = &virtio_fs_ops;
    dev->vdev.priv       = dev;

    virtio_add_queue(&dev->vdev, 0, 128); /* hiprio */
    virtio_add_queue(&dev->vdev, 1, 128); /* requests */
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    return dev;
}

static void
virtio_fs_close(void *priv)
{
    virtio_fs_t *dev = (virtio_fs_t *) priv;

    fs_free_all(dev);
    node_forget(dev, FUSE_ROOT_ID, 0);
    for (int b = 0; b < NODE_BUCKETS; b++) {
        while (dev->nodes[b] != NULL) {
            fs_node_t *n = dev->nodes[b];

            dev->nodes[b] = n->next;
            free(n->path);
            free(n);
        }
    }
    virtio_pci_close(&dev->vdev);
    hostfs_close(dev->fs);
    free(dev->handles);
    free(dev->in);
    free(dev->out);
    free(dev->elem);
    free(dev);
}

static void
virtio_fs_pci_reset(void *priv)
{
    virtio_pci_reset(&((virtio_fs_t *) priv)->vdev);
}

// clang-format off
static const device_config_t virtio_fs_config[] = {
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

const device_t virtio_fs_device = {
    .name          = "VirtIO-FS Shared Folder",
    .internal_name = "virtio_fs",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = virtio_fs_init,
    .close         = virtio_fs_close,
    .reset         = virtio_fs_pci_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = virtio_fs_config
};

#endif /* VIRTIO_HOST_POSIX */
