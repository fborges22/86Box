/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO socket device (VirtIO 1.2, section 5.10), stream sockets,
 *          bridged to UNIX domain sockets on the host as Firecracker does:
 *
 *          - A guest connecting to the host (CID 2) on port P is connected
 *            to the host socket "<path>_P", which a host program listens
 *            on.
 *          - A host program connecting to the socket "<path>", which 86Box
 *            listens on, writes "CONNECT <P>\n" to reach the guest's port
 *            P; 86Box answers "OK <local port>\n" once the guest accepted,
 *            and closes the connection if it refused.
 *
 *          Queue 0 receives (device to driver), queue 1 transmits, queue 2
 *          is the event queue (no events are sent). The host sockets are
 *          polled every millisecond of emulated time. Flow control is the
 *          specification's credit scheme: each connection buffers at most
 *          VSOCK_BUF bytes the host program hasn't taken yet.
 *
 * Authors: Felipe Andrade Allemand Borges
 *
 *          Copyright 2026 Felipe Andrade Allemand Borges.
 */
#include <86box/virtio.h> /* VIRTIO_HOST_POSIX */
#ifdef VIRTIO_HOST_POSIX
#    include <errno.h>
#    include <fcntl.h>
#    include <stdarg.h>
#    include <stdint.h>
#    include <stdio.h>
#    include <stdlib.h>
#    include <string.h>
#    include <sys/socket.h>
#    include <sys/types.h>
#    include <sys/un.h>
#    include <unistd.h>
#    define HAVE_STDARG_H
#    include <86box/86box.h>
#    include <86box/io.h>
#    include <86box/mem.h>
#    include <86box/pci.h>
#    include <86box/timer.h>
#    include <86box/device.h>
#    include <86box/plat.h>
#    include <86box/plat_unused.h>
#    include <86box/virtio.h>

#    ifndef MSG_NOSIGNAL
#        define MSG_NOSIGNAL 0
#    endif

#    define VSOCK_HOST_CID 2

#    define VSOCK_TYPE_STREAM 1

enum {
    VSOCK_OP_REQUEST = 1,
    VSOCK_OP_RESPONSE,
    VSOCK_OP_RST,
    VSOCK_OP_SHUTDOWN,
    VSOCK_OP_RW,
    VSOCK_OP_CREDIT_UPDATE,
    VSOCK_OP_CREDIT_REQUEST
};

#    define VSOCK_SHUTDOWN_RCV  1
#    define VSOCK_SHUTDOWN_SEND 2

#    define HDR_LEN    44
#    define VSOCK_BUF  (64 * 1024) /* per connection, guest to host */
#    define VSOCK_MAXC 64
#    define VSOCK_CTRL 256         /* control packets waiting for buffers */
#    define POLL_US    1000.0

#    define Q_RX 0
#    define Q_TX 1
#    define Q_EV 2

enum {
    C_FREE = 0,
    C_HANDSHAKE, /* host program connected, "CONNECT <port>" not read yet */
    C_CONNECTING, /* REQUEST sent to the guest */
    C_OPEN
};

#    ifdef ENABLE_VIRTIO_VSOCK_LOG
int virtio_vsock_do_log = ENABLE_VIRTIO_VSOCK_LOG;

static void
virtio_vsock_log(const char *fmt, ...)
{
    va_list ap;

    if (virtio_vsock_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#    else
#        define virtio_vsock_log(fmt, ...)
#    endif

typedef struct vsock_conn_t {
    int      state;
    int      fd;
    uint32_t local_port; /* the host's side */
    uint32_t peer_port;  /* the guest's side */

    /* Guest to host: bytes received but not yet written to the socket. */
    uint8_t *buf;
    uint32_t buf_len;
    uint32_t fwd_cnt;      /* bytes written to the socket */
    uint32_t fwd_reported; /* fwd_cnt the guest last heard of */
    int      peer_shut_send; /* the guest won't send any more */
    int      peer_shut_rcv;  /* the guest won't receive any more */
    int      shut_wr_done;   /* the host program was told (SHUT_WR) */

    /* Host to guest. */
    uint32_t tx_cnt;          /* bytes sent to the guest */
    uint32_t peer_buf_alloc;  /* the guest's buffer */
    uint32_t peer_fwd_cnt;    /* bytes the guest has consumed */
    int      host_eof;

    char     line[32]; /* handshake */
    int      line_len;
} vsock_conn_t;

typedef struct vsock_pkt_t {
    uint32_t src_port;
    uint32_t dst_port;
    uint16_t op;
    uint32_t flags;
    uint32_t buf_alloc;
    uint32_t fwd_cnt;
} vsock_pkt_t;

typedef struct virtio_vsock_t {
    virtio_dev_t   vdev;
    uint8_t        config[8];
    uint64_t       guest_cid;
    virtio_elem_t *elem;
    char           path[108];
    int            listen_fd;
    uint32_t       next_port;
    vsock_conn_t   conns[VSOCK_MAXC];
    vsock_pkt_t    ctrl[VSOCK_CTRL];
    int            ctrl_head;
    int            ctrl_count;
    pc_timer_t     timer;
    uint8_t        data[VSOCK_BUF];
} virtio_vsock_t;

static void
wr16(uint8_t *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = v >> 8;
}

static void
wr32(uint8_t *p, uint32_t v)
{
    wr16(p, v & 0xffff);
    wr16(p + 2, v >> 16);
}

static void
wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t) v);
    wr32(p + 4, (uint32_t) (v >> 32));
}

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

static int
set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);

    fcntl(fd, F_SETFD, FD_CLOEXEC);
#    ifdef SO_NOSIGPIPE
    {
        /* No MSG_NOSIGNAL on macOS: a write to a closed peer must not
           raise SIGPIPE. */
        int one = 1;

        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#    endif
    return (fl < 0) ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

/* ---------------------------------------------------------------------------
 * Connections.
 * ------------------------------------------------------------------------- */

static vsock_conn_t *
conn_find(virtio_vsock_t *dev, uint32_t local_port, uint32_t peer_port)
{
    for (int i = 0; i < VSOCK_MAXC; i++) {
        vsock_conn_t *c = &dev->conns[i];

        if ((c->state > C_HANDSHAKE) && (c->local_port == local_port) && (c->peer_port == peer_port))
            return c;
    }

    return NULL;
}

static vsock_conn_t *
conn_alloc(virtio_vsock_t *dev)
{
    for (int i = 0; i < VSOCK_MAXC; i++) {
        vsock_conn_t *c = &dev->conns[i];

        if (c->state == C_FREE) {
            memset(c, 0, sizeof(vsock_conn_t));
            c->fd  = -1;
            c->buf = malloc(VSOCK_BUF);
            return c;
        }
    }

    return NULL;
}

static void
conn_free(vsock_conn_t *c)
{
    if (c->fd >= 0)
        close(c->fd);
    free(c->buf);
    memset(c, 0, sizeof(vsock_conn_t));
    c->fd = -1;
}

static uint32_t
conn_peer_credit(const vsock_conn_t *c)
{
    uint32_t in_flight = c->tx_cnt - c->peer_fwd_cnt;

    return (in_flight >= c->peer_buf_alloc) ? 0 : (c->peer_buf_alloc - in_flight);
}

/* ---------------------------------------------------------------------------
 * Packets to the guest.
 * ------------------------------------------------------------------------- */

static void ctrl_queue(virtio_vsock_t *dev, vsock_conn_t *c, uint32_t local, uint32_t peer, uint16_t op, uint32_t flags);

/* The connection is over: RST to the guest, and forget it. */
static void
conn_reset(virtio_vsock_t *dev, vsock_conn_t *c)
{
    ctrl_queue(dev, c, c->local_port, c->peer_port, VSOCK_OP_RST, 0);
    conn_free(c);
}

static void
ctrl_queue(virtio_vsock_t *dev, vsock_conn_t *c, uint32_t local, uint32_t peer, uint16_t op, uint32_t flags)
{
    vsock_pkt_t *p;

    if (dev->ctrl_count >= VSOCK_CTRL) {
        virtio_vsock_log("VirtIO vsock: control queue full, op %u dropped\n", op);
        return;
    }

    p            = &dev->ctrl[(dev->ctrl_head + dev->ctrl_count++) % VSOCK_CTRL];
    p->src_port  = local;
    p->dst_port  = peer;
    p->op        = op;
    p->flags     = flags;
    p->buf_alloc = VSOCK_BUF;
    p->fwd_cnt   = c ? c->fwd_cnt : 0;
    if (c)
        c->fwd_reported = c->fwd_cnt;
}

/* Fill the receive buffer in dev->elem (popped by the caller) with one
   packet and give it to the driver. */
static void
rx_fill(virtio_vsock_t *dev, const vsock_pkt_t *p, const uint8_t *payload, uint32_t len)
{
    uint8_t hdr[HDR_LEN] = { 0 };

    wr64(hdr + 0, VSOCK_HOST_CID);
    wr64(hdr + 8, dev->guest_cid);
    wr32(hdr + 16, p->src_port);
    wr32(hdr + 20, p->dst_port);
    wr32(hdr + 24, len);
    wr16(hdr + 28, VSOCK_TYPE_STREAM);
    wr16(hdr + 30, p->op);
    wr32(hdr + 32, p->flags);
    wr32(hdr + 36, p->buf_alloc);
    wr32(hdr + 40, p->fwd_cnt);

    {
        uint32_t written = virtio_elem_write(dev->elem, 0, hdr, HDR_LEN);

        if (len)
            written += virtio_elem_write(dev->elem, HDR_LEN, payload, len);
        virtio_queue_push(&dev->vdev, Q_RX, dev->elem, written);
    }
}

/* Data from a host socket into the next receive buffer: no more than the
   buffer holds and the guest has room for. 1 if a packet went, 0 if not
   (no buffer, no credit, nothing to read). */
static int
rx_data(virtio_vsock_t *dev, vsock_conn_t *c)
{
    uint32_t    room = conn_peer_credit(c);
    ssize_t     n;
    vsock_pkt_t p;

    if (room == 0)
        return 0;
    if (!virtio_queue_pop(&dev->vdev, Q_RX, dev->elem))
        return 0;
    if (dev->elem->in_len <= HDR_LEN) {
        virtio_queue_unpop(&dev->vdev, Q_RX);
        return 0;
    }
    if (room > (dev->elem->in_len - HDR_LEN))
        room = dev->elem->in_len - HDR_LEN;
    if (room > sizeof(dev->data))
        room = sizeof(dev->data);

    n = recv(c->fd, dev->data, room, 0);
    if (n <= 0) {
        virtio_queue_unpop(&dev->vdev, Q_RX);
        if (n == 0) {
            /* The host program won't send any more (it may still
               receive): tell the guest; done when both sides are. */
            c->host_eof = 1;
            ctrl_queue(dev, c, c->local_port, c->peer_port, VSOCK_OP_SHUTDOWN, VSOCK_SHUTDOWN_SEND);
            if ((c->peer_shut_send || c->peer_shut_rcv) && !c->buf_len)
                conn_reset(dev, c);
        } else if ((errno != EAGAIN) && (errno != EWOULDBLOCK))
            conn_reset(dev, c);
        return 0;
    }

    p.src_port      = c->local_port;
    p.dst_port      = c->peer_port;
    p.op            = VSOCK_OP_RW;
    p.flags         = 0;
    p.buf_alloc     = VSOCK_BUF;
    p.fwd_cnt       = c->fwd_cnt;
    c->fwd_reported = c->fwd_cnt;
    rx_fill(dev, &p, dev->data, (uint32_t) n);
    c->tx_cnt += (uint32_t) n;

    return 1;
}

/* The control packets waiting, as far as there are buffers. */
static int
rx_ctrl(virtio_vsock_t *dev)
{
    int sent = 0;

    while (dev->ctrl_count && virtio_queue_pop(&dev->vdev, Q_RX, dev->elem)) {
        if (dev->elem->in_len < HDR_LEN) {
            /* Too small for a header: give it back empty. */
            virtio_queue_push(&dev->vdev, Q_RX, dev->elem, 0);
            sent++;
            continue;
        }
        rx_fill(dev, &dev->ctrl[dev->ctrl_head], NULL, 0);
        dev->ctrl_head = (dev->ctrl_head + 1) % VSOCK_CTRL;
        dev->ctrl_count--;
        sent++;
    }

    return sent;
}

/* Control packets first, then data from the host sockets. */
static void
rx_pump(virtio_vsock_t *dev)
{
    int sent;

    if (!virtio_queue_ready(&dev->vdev, Q_RX))
        return;

    sent = rx_ctrl(dev);

    for (int i = 0; (i < VSOCK_MAXC) && !dev->ctrl_count; i++) {
        vsock_conn_t *c = &dev->conns[i];

        while ((c->state == C_OPEN) && !c->host_eof && rx_data(dev, c))
            sent++;
    }

    /* Anything queued while sending data (a SHUTDOWN at the end). */
    sent += rx_ctrl(dev);

    if (sent)
        virtio_queue_notify(&dev->vdev, Q_RX);
}

/* ---------------------------------------------------------------------------
 * Packets from the guest.
 * ------------------------------------------------------------------------- */

/* Write what the guest sent to the host socket. 0 if the connection is
   over (and freed). */
static int
conn_flush(virtio_vsock_t *dev, vsock_conn_t *c)
{
    while (c->buf_len) {
        ssize_t n = send(c->fd, c->buf, c->buf_len, MSG_NOSIGNAL);

        if (n <= 0) {
            if ((n < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK)))
                return 1;
            conn_reset(dev, c);
            return 0;
        }
        memmove(c->buf, c->buf + n, c->buf_len - (uint32_t) n);
        c->buf_len -= (uint32_t) n;
        c->fwd_cnt += (uint32_t) n;
    }

    if (c->peer_shut_send && !c->shut_wr_done) {
        shutdown(c->fd, SHUT_WR);
        c->shut_wr_done = 1;
    }

    /* Over when the guest closed (both ways) or both sides stopped
       sending. */
    if ((c->peer_shut_send && c->peer_shut_rcv) || (c->peer_shut_send && c->host_eof)) {
        conn_reset(dev, c);
        return 0;
    }

    /* Let the guest know of the room it has again. */
    if ((c->state == C_OPEN) && ((c->fwd_cnt - c->fwd_reported) >= (VSOCK_BUF / 4)))
        ctrl_queue(dev, c, c->local_port, c->peer_port, VSOCK_OP_CREDIT_UPDATE, 0);

    return 1;
}

static void
guest_connect(virtio_vsock_t *dev, uint32_t host_port, uint32_t guest_port, uint32_t buf_alloc, uint32_t fwd_cnt)
{
    vsock_conn_t      *c = conn_alloc(dev);
    struct sockaddr_un sa;
    int                fd;

    if (c == NULL) {
        ctrl_queue(dev, NULL, host_port, guest_port, VSOCK_OP_RST, 0);
        return;
    }

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (!dev->path[0] ||
        (snprintf(sa.sun_path, sizeof(sa.sun_path), "%.90s_%u", dev->path, host_port) >= (int) sizeof(sa.sun_path)))
        sa.sun_path[0] = '\0';
    /* Non-blocking: a listener that stopped accepting (full backlog) must
       not stall the emulation; AF_UNIX connects complete at once or fail
       (EAGAIN), and either failure is a refusal. */
    if (fd >= 0)
        set_nonblock(fd);
    if ((fd < 0) || !sa.sun_path[0] || connect(fd, (struct sockaddr *) &sa, sizeof(sa))) {
        virtio_vsock_log("VirtIO vsock: %s: %s\n", sa.sun_path, strerror(errno));
        if (fd >= 0)
            close(fd);
        conn_free(c);
        ctrl_queue(dev, NULL, host_port, guest_port, VSOCK_OP_RST, 0);
        return;
    }

    c->fd             = fd;
    c->state          = C_OPEN;
    c->local_port     = host_port;
    c->peer_port      = guest_port;
    c->peer_buf_alloc = buf_alloc;
    c->peer_fwd_cnt   = fwd_cnt;
    ctrl_queue(dev, c, host_port, guest_port, VSOCK_OP_RESPONSE, 0);
}

static void
tx_packet(virtio_vsock_t *dev, const uint8_t *hdr)
{
    uint64_t      dst_cid   = rd64(hdr + 8);
    uint32_t      src_port  = rd32(hdr + 16);
    uint32_t      dst_port  = rd32(hdr + 20);
    uint32_t      len       = rd32(hdr + 24);
    uint16_t      type      = hdr[28] | (hdr[29] << 8);
    uint16_t      op        = hdr[30] | (hdr[31] << 8);
    uint32_t      flags     = rd32(hdr + 32);
    uint32_t      buf_alloc = rd32(hdr + 36);
    uint32_t      fwd_cnt   = rd32(hdr + 40);
    vsock_conn_t *c;

    virtio_vsock_log("VirtIO vsock: op %u %u -> %u len %u\n", op, src_port, dst_port, len);
    if ((type != VSOCK_TYPE_STREAM) || (dst_cid != VSOCK_HOST_CID)) {
        if (op != VSOCK_OP_RST)
            ctrl_queue(dev, NULL, dst_port, src_port, VSOCK_OP_RST, 0);
        return;
    }

    c = conn_find(dev, dst_port, src_port);
    if (c != NULL) {
        c->peer_buf_alloc = buf_alloc;
        c->peer_fwd_cnt   = fwd_cnt;
    }

    switch (op) {
        case VSOCK_OP_REQUEST:
            if (c != NULL)
                ctrl_queue(dev, NULL, dst_port, src_port, VSOCK_OP_RST, 0);
            else
                guest_connect(dev, dst_port, src_port, buf_alloc, fwd_cnt);
            break;

        case VSOCK_OP_RESPONSE:
            if ((c != NULL) && (c->state == C_CONNECTING)) {
                char ok[32];
                int  n = snprintf(ok, sizeof(ok), "OK %u\n", c->local_port);

                c->state = C_OPEN;
                if (send(c->fd, ok, n, MSG_NOSIGNAL) != n)
                    conn_reset(dev, c);
            } else if (c == NULL)
                ctrl_queue(dev, NULL, dst_port, src_port, VSOCK_OP_RST, 0);
            break;

        case VSOCK_OP_RST:
            if (c != NULL)
                conn_free(c);
            break;

        case VSOCK_OP_SHUTDOWN:
            if (c == NULL)
                break;
            if (flags & VSOCK_SHUTDOWN_SEND)
                c->peer_shut_send = 1;
            if (flags & VSOCK_SHUTDOWN_RCV)
                c->peer_shut_rcv = 1;
            if (c->peer_shut_rcv && !c->peer_shut_send && c->host_eof)
                c->peer_shut_send = 1; /* nothing more can go either way */
            conn_flush(dev, c); /* finishes the connection when it's over */
            break;

        case VSOCK_OP_RW:
            if ((c == NULL) || (c->state < C_OPEN)) {
                ctrl_queue(dev, NULL, dst_port, src_port, VSOCK_OP_RST, 0);
                break;
            }
            /* The guest keeps to our credit; anything beyond is dropped. */
            if (len > (VSOCK_BUF - c->buf_len))
                len = VSOCK_BUF - c->buf_len;
            len = virtio_elem_read(dev->elem, HDR_LEN, c->buf + c->buf_len, len);
            c->buf_len += len;
            conn_flush(dev, c);
            break;

        case VSOCK_OP_CREDIT_REQUEST:
            if (c != NULL)
                ctrl_queue(dev, c, c->local_port, c->peer_port, VSOCK_OP_CREDIT_UPDATE, 0);
            break;

        case VSOCK_OP_CREDIT_UPDATE:
        default:
            break;
    }
}

static void
virtio_vsock_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_vsock_t *dev  = (virtio_vsock_t *) vdev->priv;
    int             done = 0;

    if (q == Q_TX) {
        while (virtio_queue_pop(vdev, Q_TX, dev->elem)) {
            uint8_t hdr[HDR_LEN];

            if (virtio_elem_read(dev->elem, 0, hdr, HDR_LEN) == HDR_LEN)
                tx_packet(dev, hdr);
            virtio_queue_push(vdev, Q_TX, dev->elem, 0);
            done++;
        }
        if (done)
            virtio_queue_notify(vdev, Q_TX);
    }

    /* New receive buffers, or replies to send: deliver what's waiting. */
    rx_pump(dev);
}

/* ---------------------------------------------------------------------------
 * Host side.
 * ------------------------------------------------------------------------- */

static void
host_accept(virtio_vsock_t *dev)
{
    for (;;) {
        int           fd = accept(dev->listen_fd, NULL, NULL);
        vsock_conn_t *c;

        if (fd < 0)
            return;
        set_nonblock(fd);

        c = conn_alloc(dev);
        if (c == NULL) {
            close(fd);
            continue;
        }
        c->fd    = fd;
        c->state = C_HANDSHAKE;
    }
}

/* "CONNECT <port>\n" from a host program. */
static void
host_handshake(virtio_vsock_t *dev, vsock_conn_t *c)
{
    for (;;) {
        char    ch;
        ssize_t n = recv(c->fd, &ch, 1, 0);

        if ((n < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK)))
            return;
        if ((n <= 0) || (c->line_len >= (int) (sizeof(c->line) - 1))) {
            conn_free(c);
            return;
        }
        if (ch != '\n') {
            c->line[c->line_len++] = ch;
            continue;
        }

        c->line[c->line_len] = '\0';
        {
            unsigned port;

            if ((sscanf(c->line, "CONNECT %u", &port) != 1) ||
                !(dev->vdev.status & VIRTIO_STATUS_DRIVER_OK)) {
                conn_free(c);
                return;
            }

            c->peer_port      = port;
            c->local_port     = dev->next_port++;
            if (dev->next_port < 1024)
                dev->next_port = 1024;
            c->peer_buf_alloc = 0;
            c->state          = C_CONNECTING;
            ctrl_queue(dev, c, c->local_port, c->peer_port, VSOCK_OP_REQUEST, 0);
        }
        return;
    }
}

static void
vsock_timer(void *priv)
{
    virtio_vsock_t *dev = (virtio_vsock_t *) priv;

    if (dev->listen_fd >= 0)
        host_accept(dev);

    for (int i = 0; i < VSOCK_MAXC; i++) {
        vsock_conn_t *c = &dev->conns[i];

        if (c->state == C_HANDSHAKE)
            host_handshake(dev, c);
        else if ((c->state == C_OPEN) && c->buf_len)
            conn_flush(dev, c);
    }

    rx_pump(dev);

    timer_on_auto(&dev->timer, POLL_US);
}

static void
virtio_vsock_reset(virtio_dev_t *vdev)
{
    virtio_vsock_t *dev = (virtio_vsock_t *) vdev->priv;

    /* The guest's sockets are gone with its driver. */
    for (int i = 0; i < VSOCK_MAXC; i++) {
        if (dev->conns[i].state != C_FREE)
            conn_free(&dev->conns[i]);
    }
    dev->ctrl_count = 0;
}

static const virtio_ops_t virtio_vsock_ops = {
    .queue_notify = virtio_vsock_queue_notify,
    .reset        = virtio_vsock_reset
};

static void *
virtio_vsock_init(const device_t *info)
{
    virtio_vsock_t    *dev  = calloc(1, sizeof(virtio_vsock_t));
    const char        *path = device_get_config_string("path");
    struct sockaddr_un sa;

    dev->elem      = calloc(1, sizeof(virtio_elem_t));
    dev->guest_cid = (uint64_t) device_get_config_int("cid");
    dev->listen_fd = -1;
    dev->next_port = 1024;
    for (int i = 0; i < VSOCK_MAXC; i++)
        dev->conns[i].fd = -1;

    if ((path != NULL) && (path[0] != '\0')) {
        snprintf(dev->path, sizeof(dev->path), "%s", path);

        /* The socket host programs connect to; a stale one is replaced. */
        memset(&sa, 0, sizeof(sa));
        sa.sun_family = AF_UNIX;
        snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", dev->path);
        unlink(sa.sun_path);
        dev->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if ((dev->listen_fd < 0) || bind(dev->listen_fd, (struct sockaddr *) &sa, sizeof(sa)) ||
            listen(dev->listen_fd, 8) || set_nonblock(dev->listen_fd)) {
            warning("VirtIO socket: could not listen on \"%s\": %s\n", dev->path, strerror(errno));
            if (dev->listen_fd >= 0)
                close(dev->listen_fd);
            dev->listen_fd = -1;
        }
    }

    dev->vdev.name       = info->name;
    dev->vdev.type       = VIRTIO_ID_VSOCK;
    dev->vdev.legacy     = 0;
    dev->vdev.class_code = 0x078000; /* other communications controller */
    dev->vdev.config     = dev->config;
    dev->vdev.config_len = sizeof(dev->config);
    dev->vdev.ops        = &virtio_vsock_ops;
    dev->vdev.priv       = dev;
    virtio_config_set64(&dev->vdev, 0, dev->guest_cid);

    virtio_add_queue(&dev->vdev, Q_RX, 128);
    virtio_add_queue(&dev->vdev, Q_TX, 128);
    virtio_add_queue(&dev->vdev, Q_EV, 16);
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    timer_add(&dev->timer, vsock_timer, dev, 0);
    timer_on_auto(&dev->timer, POLL_US);

    return dev;
}

static void
virtio_vsock_close(void *priv)
{
    virtio_vsock_t *dev = (virtio_vsock_t *) priv;

    timer_stop(&dev->timer);
    for (int i = 0; i < VSOCK_MAXC; i++) {
        if (dev->conns[i].state != C_FREE)
            conn_free(&dev->conns[i]);
    }
    if (dev->listen_fd >= 0) {
        close(dev->listen_fd);
        unlink(dev->path);
    }
    virtio_pci_close(&dev->vdev);
    free(dev->elem);
    free(dev);
}

static void
virtio_vsock_pci_reset(void *priv)
{
    virtio_pci_reset(&((virtio_vsock_t *) priv)->vdev);
}

// clang-format off
static const device_config_t virtio_vsock_config[] = {
    {
        .name           = "path",
        .description    = "Host socket path",
        .type           = CONFIG_STRING,
        .default_string = "",
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "cid",
        .description    = "Guest CID",
        .type           = CONFIG_SPINNER,
        .default_string = NULL,
        .default_int    = 3,
        .file_filter    = NULL,
        .spinner        = { .min = 3, .max = 65535, .step = 1 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};
// clang-format on

const device_t virtio_vsock_device = {
    .name          = "VirtIO Socket",
    .internal_name = "virtio_vsock",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = virtio_vsock_init,
    .close         = virtio_vsock_close,
    .reset         = virtio_vsock_pci_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = virtio_vsock_config
};

#endif /* VIRTIO_HOST_POSIX */
