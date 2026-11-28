/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO sound device (VirtIO 1.2, section 5.14).
 *
 *          Two PCM streams: 0 is output (playback), 1 is input (capture).
 *          No jacks, one channel map per stream (FL, FR), no controls.
 *          Mono and stereo, U8 / S16 / S32 / FLOAT, 8 kHz to 48 kHz.
 *
 *          Queue 0 is the control queue, 1 the event queue (no events are
 *          sent), 2 the transmit queue, 3 the receive queue. Transmit
 *          buffers are copied into a FIFO as they arrive and completed only
 *          once the mixer has played them, so the guest sees the real
 *          playback rate; receive buffers are filled at the stream rate
 *          from the host capture device (or with silence).
 *
 * Authors: Felipe Andrade Allemand Borges
 *
 *          Copyright 2026 Felipe Andrade Allemand Borges.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/timer.h>
#include <86box/device.h>
#include <86box/sound.h>
#include <86box/plat_unused.h>
#include <86box/virtio.h>

#define SND_CTRLQ  0
#define SND_EVENTQ 1
#define SND_TXQ    2
#define SND_RXQ    3
#define SND_QSIZE  256

/* Request codes. */
#define VIRTIO_SND_R_JACK_INFO      1
#define VIRTIO_SND_R_JACK_REMAP     2
#define VIRTIO_SND_R_PCM_INFO       0x0100
#define VIRTIO_SND_R_PCM_SET_PARAMS 0x0101
#define VIRTIO_SND_R_PCM_PREPARE    0x0102
#define VIRTIO_SND_R_PCM_RELEASE    0x0103
#define VIRTIO_SND_R_PCM_START      0x0104
#define VIRTIO_SND_R_PCM_STOP       0x0105
#define VIRTIO_SND_R_CHMAP_INFO     0x0200

/* Status codes. */
#define VIRTIO_SND_S_OK       0x8000
#define VIRTIO_SND_S_BAD_MSG  0x8001
#define VIRTIO_SND_S_NOT_SUPP 0x8002
#define VIRTIO_SND_S_IO_ERR   0x8003

#define VIRTIO_SND_D_OUTPUT 0
#define VIRTIO_SND_D_INPUT  1

/* PCM sample formats (bit numbers). */
#define VIRTIO_SND_PCM_FMT_U8    4
#define VIRTIO_SND_PCM_FMT_S16   5
#define VIRTIO_SND_PCM_FMT_S32   17
#define VIRTIO_SND_PCM_FMT_FLOAT 19

/* PCM frame rates (bit numbers). */
#define VIRTIO_SND_PCM_RATE_8000  1
#define VIRTIO_SND_PCM_RATE_11025 2
#define VIRTIO_SND_PCM_RATE_16000 3
#define VIRTIO_SND_PCM_RATE_22050 4
#define VIRTIO_SND_PCM_RATE_32000 5
#define VIRTIO_SND_PCM_RATE_44100 6
#define VIRTIO_SND_PCM_RATE_48000 7

#define VIRTIO_SND_CHMAP_FL 3
#define VIRTIO_SND_CHMAP_FR 4

#define SND_FORMATS ((1ULL << VIRTIO_SND_PCM_FMT_U8) | (1ULL << VIRTIO_SND_PCM_FMT_S16) | \
                     (1ULL << VIRTIO_SND_PCM_FMT_S32) | (1ULL << VIRTIO_SND_PCM_FMT_FLOAT))
#define SND_RATES   ((1ULL << VIRTIO_SND_PCM_RATE_8000) | (1ULL << VIRTIO_SND_PCM_RATE_11025) |   \
                     (1ULL << VIRTIO_SND_PCM_RATE_16000) | (1ULL << VIRTIO_SND_PCM_RATE_22050) | \
                     (1ULL << VIRTIO_SND_PCM_RATE_32000) | (1ULL << VIRTIO_SND_PCM_RATE_44100) | \
                     (1ULL << VIRTIO_SND_PCM_RATE_48000))

#define SND_STREAMS     2
#define SND_PCM_INFO_SZ 32
#define SND_CHMAP_SZ    24

#define SND_PENDING_MAX SND_QSIZE
#define SND_SG_MAX      64
#define SND_FIFO_SIZE   (1 << 20)        /* a power of two */
#define SND_CAP_FRAMES  (SOUND_FREQ * 2) /* two seconds of host capture */
#define SND_RING_FRAMES (SOUND_FREQ / 2) /* played frames for the mixer */
#define SND_TICK_US     1000.0           /* device clock */

enum {
    ST_NONE = 0,
    ST_PARAMS,
    ST_PREPARED,
    ST_RUNNING
};

typedef struct snd_pending_t {
    uint16_t    head;
    uint16_t    in_num;
    uint32_t    in_len;  /* writable bytes, the status is the last 8 */
    uint64_t    end_pos; /* output: stream byte position when played */
    uint32_t    filled;  /* input: data bytes written */
    virtio_sg_t in[SND_SG_MAX];
} snd_pending_t;

typedef struct snd_stream_t {
    uint8_t       direction;
    uint8_t       state;
    uint8_t       channels;
    uint8_t       format;
    uint32_t      rate;
    uint32_t      buffer_bytes;
    uint32_t      period_bytes;

    /* Output FIFO. */
    uint8_t      *fifo;
    uint32_t      rd;
    uint32_t      wr;
    uint32_t      fill;
    uint64_t      queued;
    uint64_t      consumed;
    double        pos;

    /* Input. */
    double        frac;

    snd_pending_t pend[SND_PENDING_MAX];
    int           pend_first;
    int           pend_count;
} snd_stream_t;

typedef struct virtio_snd_t {
    virtio_dev_t   vdev;
    uint8_t        config[12];
    snd_stream_t   streams[SND_STREAMS];
    virtio_elem_t *elem;

    /* Host capture ring, stereo int16. */
    int16_t        cap[SND_CAP_FRAMES * 2];
    uint32_t       cap_rd;
    uint32_t       cap_fill;
    double         cap_pos;
    int            cap_started;

    /* Played frames waiting for the mixer, stereo int16 at the stream rate. */
    int16_t        ring[SND_RING_FRAMES * 2];
    uint32_t       ring_rd;
    uint32_t       ring_fill;
    double         ring_pos;

    pc_timer_t     timer;
    uint64_t       tick_latch;

    void          *source; /* the mixer's sound source for the output stream */

    uint8_t        tmp[65536];
} virtio_snd_t;

#ifdef ENABLE_VIRTIO_SND_LOG
int virtio_snd_do_log = ENABLE_VIRTIO_SND_LOG;

static void
virtio_snd_log(const char *fmt, ...)
{
    va_list ap;

    if (virtio_snd_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define virtio_snd_log(fmt, ...)
#endif

static const uint32_t snd_rate_table[] = {
    5512, 8000, 11025, 16000, 22050, 32000, 44100, 48000,
    64000, 88200, 96000, 176400, 192000, 384000
};

static uint32_t
le32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t) p[3] << 24);
}

static void
put32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff;
    p[3] = v >> 24;
}

static void
put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t) v);
    put32(p + 4, (uint32_t) (v >> 32));
}

static int
snd_sample_bytes(uint8_t format)
{
    switch (format) {
        case VIRTIO_SND_PCM_FMT_U8:
            return 1;
        case VIRTIO_SND_PCM_FMT_S16:
            return 2;
        default:
            return 4;
    }
}

static int
snd_frame_bytes(const snd_stream_t *s)
{
    return snd_sample_bytes(s->format) * s->channels;
}

static int16_t
snd_decode(const uint8_t *p, uint8_t format)
{
    switch (format) {
        case VIRTIO_SND_PCM_FMT_U8:
            return (int16_t) ((p[0] - 128) << 8);
        case VIRTIO_SND_PCM_FMT_S16:
            return (int16_t) (p[0] | (p[1] << 8));
        case VIRTIO_SND_PCM_FMT_S32:
            return (int16_t) (le32(p) >> 16);
        case VIRTIO_SND_PCM_FMT_FLOAT: {
            uint32_t u = le32(p);
            float    f;

            memcpy(&f, &u, 4);
            if (f > 1.0f)
                f = 1.0f;
            else if (f < -1.0f)
                f = -1.0f;
            return (int16_t) (f * 32767.0f);
        }
        default:
            return 0;
    }
}

static void
snd_encode(uint8_t *p, uint8_t format, int16_t v)
{
    switch (format) {
        case VIRTIO_SND_PCM_FMT_U8:
            p[0] = (uint8_t) ((v >> 8) + 128);
            break;
        case VIRTIO_SND_PCM_FMT_S16:
            p[0] = v & 0xff;
            p[1] = (v >> 8) & 0xff;
            break;
        case VIRTIO_SND_PCM_FMT_S32:
            put32(p, (uint32_t) ((int32_t) v << 16));
            break;
        case VIRTIO_SND_PCM_FMT_FLOAT: {
            float    f = v / 32768.0f;
            uint32_t u;

            memcpy(&u, &f, 4);
            put32(p, u);
            break;
        }
        default:
            break;
    }
}

/* ---------------------------------------------------------------------------
 * Pending requests.
 * ------------------------------------------------------------------------- */

static snd_pending_t *
snd_pend_add(snd_stream_t *s)
{
    snd_pending_t *p;

    if (s->pend_count >= SND_PENDING_MAX)
        return NULL;

    p = &s->pend[(s->pend_first + s->pend_count) % SND_PENDING_MAX];
    s->pend_count++;

    return p;
}

static void
snd_pend_complete(virtio_snd_t *dev, snd_stream_t *s, uint32_t status)
{
    snd_pending_t *p   = &s->pend[s->pend_first];
    int            q   = (s->direction == VIRTIO_SND_D_OUTPUT) ? SND_TXQ : SND_RXQ;
    uint8_t        st[8];
    uint32_t       data = (s->direction == VIRTIO_SND_D_INPUT) ? p->filled : 0;

    put32(st, status);
    put32(st + 4, s->fill); /* latency_bytes */
    virtio_sg_write(p->in, p->in_num, p->in_len - 8, st, 8);
    virtio_queue_push_head(&dev->vdev, q, p->head, data + 8);

    s->pend_first = (s->pend_first + 1) % SND_PENDING_MAX;
    s->pend_count--;
}

static void
snd_flush_stream(virtio_snd_t *dev, snd_stream_t *s)
{
    int q = (s->direction == VIRTIO_SND_D_OUTPUT) ? SND_TXQ : SND_RXQ;

    if (s->pend_count) {
        while (s->pend_count)
            snd_pend_complete(dev, s, VIRTIO_SND_S_OK);
        virtio_queue_notify(&dev->vdev, q);
    }

    s->rd = s->wr = s->fill = 0;
    s->queued = s->consumed = 0;
    s->pos = s->frac = 0.0;
}

/* Answer a request at once, with a status and no data. */
static void
snd_reject(virtio_snd_t *dev, int q, uint32_t status)
{
    uint8_t st[8];

    put32(st, status);
    put32(st + 4, 0);
    if (dev->elem->in_len >= 8)
        virtio_elem_write(dev->elem, dev->elem->in_len - 8, st, 8);
    virtio_queue_push(&dev->vdev, q, dev->elem, (dev->elem->in_len >= 8) ? 8 : 0);
}

/* ---------------------------------------------------------------------------
 * Transmit / receive queues.
 * ------------------------------------------------------------------------- */

static void
snd_process_tx(virtio_snd_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;
    int           done = 0;

    while (virtio_queue_pop(vdev, SND_TXQ, dev->elem)) {
        virtio_elem_t *e = dev->elem;
        uint8_t        hdr[4];
        uint32_t       id;
        uint32_t       len;
        snd_stream_t  *s;
        snd_pending_t *p;

        if ((e->out_len < 4) || (e->in_len < 8) || (e->in_num > SND_SG_MAX)) {
            snd_reject(dev, SND_TXQ, VIRTIO_SND_S_BAD_MSG);
            done++;
            continue;
        }

        virtio_elem_read(e, 0, hdr, 4);
        id = le32(hdr);
        s  = (id < SND_STREAMS) ? &dev->streams[id] : NULL;

        if ((s == NULL) || (s->direction != VIRTIO_SND_D_OUTPUT) || (s->state < ST_PREPARED)) {
            snd_reject(dev, SND_TXQ, VIRTIO_SND_S_BAD_MSG);
            done++;
            continue;
        }

        len = e->out_len - 4;
        if (len > SND_FIFO_SIZE) {
            snd_reject(dev, SND_TXQ, VIRTIO_SND_S_IO_ERR);
            done++;
            continue;
        }

        /* No room yet: leave it in the ring, the mixer retries. */
        if (((SND_FIFO_SIZE - s->fill) < len) || (s->pend_count >= SND_PENDING_MAX)) {
            virtio_queue_unpop(vdev, SND_TXQ);
            break;
        }

        for (uint32_t pos = 0; pos < len;) {
            uint32_t n = SND_FIFO_SIZE - s->wr;

            if (n > (len - pos))
                n = len - pos;
            virtio_elem_read(e, 4 + pos, s->fifo + s->wr, n);
            s->wr = (s->wr + n) & (SND_FIFO_SIZE - 1);
            pos += n;
        }
        s->fill += len;
        s->queued += len;

        virtio_snd_log("VirtIO-snd: tx %u bytes (state %u, fill %u)\n", len, s->state, s->fill);

        p          = snd_pend_add(s);
        p->head    = e->head;
        p->in_num  = e->in_num;
        p->in_len  = e->in_len;
        p->end_pos = s->queued;
        p->filled  = 0;
        memcpy(p->in, e->in, e->in_num * sizeof(virtio_sg_t));
    }

    if (done)
        virtio_queue_notify(vdev, SND_TXQ);
}

static void
snd_process_rx(virtio_snd_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;
    int           done = 0;

    while (virtio_queue_pop(vdev, SND_RXQ, dev->elem)) {
        virtio_elem_t *e = dev->elem;
        uint8_t        hdr[4];
        uint32_t       id;
        snd_stream_t  *s;
        snd_pending_t *p;

        if ((e->out_len < 4) || (e->in_len < 8) || (e->in_num > SND_SG_MAX)) {
            snd_reject(dev, SND_RXQ, VIRTIO_SND_S_BAD_MSG);
            done++;
            continue;
        }

        virtio_elem_read(e, 0, hdr, 4);
        id = le32(hdr);
        s  = (id < SND_STREAMS) ? &dev->streams[id] : NULL;

        if ((s == NULL) || (s->direction != VIRTIO_SND_D_INPUT) || (s->state < ST_PREPARED)) {
            snd_reject(dev, SND_RXQ, VIRTIO_SND_S_BAD_MSG);
            done++;
            continue;
        }

        if (s->pend_count >= SND_PENDING_MAX) {
            virtio_queue_unpop(vdev, SND_RXQ);
            break;
        }

        p          = snd_pend_add(s);
        p->head    = e->head;
        p->in_num  = e->in_num;
        p->in_len  = e->in_len;
        p->end_pos = 0;
        p->filled  = 0;
        memcpy(p->in, e->in, e->in_num * sizeof(virtio_sg_t));
    }

    if (done)
        virtio_queue_notify(vdev, SND_RXQ);
}

/* ---------------------------------------------------------------------------
 * Device clock. Every millisecond of emulated time the device takes the
 * stream's worth of frames: playback frames move from the FIFO into the
 * play ring (completing the requests they came from), capture frames go
 * into the receive requests. The mixer, which only runs every 1/50 s,
 * drains the play ring; this keeps the completions at the real rate even
 * for buffers much shorter than a mixer block.
 * ------------------------------------------------------------------------- */

static void
snd_consume(virtio_snd_t *dev, snd_stream_t *s, uint32_t want)
{
    const int fb     = snd_frame_bytes(s);
    const int ss     = snd_sample_bytes(s->format);
    uint32_t  frames = s->fill / fb;
    uint32_t  take   = (want < frames) ? want : frames;
    int       done   = 0;

    for (uint32_t i = 0; i < take; i++) {
        const uint8_t *f = s->fifo + ((s->rd + i * fb) & (SND_FIFO_SIZE - 1));
        int16_t        l = snd_decode(f, s->format);
        int16_t        r = (s->channels > 1) ? snd_decode(f + ss, s->format) : l;
        uint32_t       w;

        if (dev->ring_fill >= SND_RING_FRAMES) {
            /* The mixer stopped draining: drop the oldest. */
            dev->ring_rd = (dev->ring_rd + 1) % SND_RING_FRAMES;
            dev->ring_fill--;
        }
        w                    = (dev->ring_rd + dev->ring_fill) % SND_RING_FRAMES;
        dev->ring[w * 2]     = l;
        dev->ring[w * 2 + 1] = r;
        dev->ring_fill++;
    }

    s->rd = (s->rd + take * fb) & (SND_FIFO_SIZE - 1);
    s->fill -= take * fb;
    s->consumed += (uint64_t) take * fb;

    while (s->pend_count && (s->pend[s->pend_first].end_pos <= s->consumed)) {
        snd_pend_complete(dev, s, VIRTIO_SND_S_OK);
        done++;
    }

    if (done)
        virtio_queue_notify(&dev->vdev, SND_TXQ);
}

static int16_t
snd_cap_sample(virtio_snd_t *dev, uint32_t frame, int ch)
{
    if (frame >= dev->cap_fill)
        return 0;

    return dev->cap[((dev->cap_rd + frame) % SND_CAP_FRAMES) * 2 + ch];
}

static void
snd_capture(virtio_snd_t *dev, snd_stream_t *s, uint32_t frames)
{
    const int    fb       = snd_frame_bytes(s);
    const int    ss       = snd_sample_bytes(s->format);
    const int    cap_rate = (sound_backend_input_get_rate() > 0) ? sound_backend_input_get_rate() : SOUND_FREQ;
    const double cstep    = (double) cap_rate / (double) s->rate;
    uint32_t     bytes;
    uint32_t     off  = 0;
    int          done = 0;
    uint32_t     used;

    if ((frames * fb) > sizeof(dev->tmp))
        frames = sizeof(dev->tmp) / fb;

    for (uint32_t i = 0; i < frames; i++) {
        uint32_t cf = (uint32_t) dev->cap_pos;
        uint8_t *f  = dev->tmp + i * fb;

        if (s->channels > 1) {
            snd_encode(f, s->format, snd_cap_sample(dev, cf, 0));
            snd_encode(f + ss, s->format, snd_cap_sample(dev, cf, 1));
        } else
            snd_encode(f, s->format, (int16_t) ((snd_cap_sample(dev, cf, 0) + snd_cap_sample(dev, cf, 1)) / 2));

        dev->cap_pos += cstep;
    }

    used = (uint32_t) dev->cap_pos;
    if (used > dev->cap_fill)
        used = dev->cap_fill;
    dev->cap_rd = (dev->cap_rd + used) % SND_CAP_FRAMES;
    dev->cap_fill -= used;
    dev->cap_pos -= used;
    if (dev->cap_fill == 0)
        dev->cap_pos = 0.0;

    bytes = frames * fb;
    while ((off < bytes) && s->pend_count) {
        snd_pending_t *p    = &s->pend[s->pend_first];
        uint32_t       room = p->in_len - 8 - p->filled;
        uint32_t       n    = bytes - off;

        if (n > room)
            n = room;
        virtio_sg_write(p->in, p->in_num, p->filled, dev->tmp + off, n);
        p->filled += n;
        off += n;

        if (p->filled >= (p->in_len - 8)) {
            snd_pend_complete(dev, s, VIRTIO_SND_S_OK);
            done++;
        }
    }

    if (done)
        virtio_queue_notify(&dev->vdev, SND_RXQ);
}

/* Frames of a stream due in this tick. */
static uint32_t
snd_due(snd_stream_t *s)
{
    double   want = s->frac + (double) s->rate * (SND_TICK_US / 1000000.0);
    uint32_t n    = (uint32_t) want;

    s->frac = want - n;

    return n;
}

static void
snd_tick(void *priv)
{
    virtio_snd_t *dev = (virtio_snd_t *) priv;
    snd_stream_t *out = &dev->streams[0];
    snd_stream_t *in  = &dev->streams[1];

    if (out->state == ST_RUNNING) {
        snd_consume(dev, out, snd_due(out));
        /* Requests that did not fit in the FIFO before. */
        snd_process_tx(dev);
    }

    if (in->state == ST_RUNNING)
        snd_capture(dev, in, snd_due(in));

    if ((out->state == ST_RUNNING) || (in->state == ST_RUNNING))
        timer_advance_u64(&dev->timer, dev->tick_latch);
}

static void
snd_timer_update(virtio_snd_t *dev)
{
    int running = (dev->streams[0].state == ST_RUNNING) || (dev->streams[1].state == ST_RUNNING);

    if (running && !timer_is_enabled(&dev->timer)) {
        dev->tick_latch = (uint64_t) (SND_TICK_US * TIMER_USEC);
        timer_set_delay_u64(&dev->timer, dev->tick_latch);
    } else if (!running)
        timer_disable(&dev->timer);
}

/* Mixer side: every 1/50 s, `len` frames at sound_sample_rate. */
static void
virtio_snd_get_buffer(int32_t *buffer, uint16_t len, void *priv)
{
    virtio_snd_t *dev  = (virtio_snd_t *) priv;
    snd_stream_t *out  = &dev->streams[0];
    double        step = (double) (out->rate ? out->rate : SOUND_FREQ) / (double) sound_sample_rate;
    uint32_t      used;

    if (dev->ring_fill == 0)
        return;

    for (int i = 0; i < len; i++) {
        uint32_t idx = (uint32_t) dev->ring_pos;

        if (idx >= dev->ring_fill)
            break; /* underrun: silence */

        buffer[i * 2] += dev->ring[((dev->ring_rd + idx) % SND_RING_FRAMES) * 2];
        buffer[i * 2 + 1] += dev->ring[((dev->ring_rd + idx) % SND_RING_FRAMES) * 2 + 1];
        dev->ring_pos += step;
    }

    used = (uint32_t) dev->ring_pos;
    if (used > dev->ring_fill)
        used = dev->ring_fill;
    dev->ring_rd = (dev->ring_rd + used) % SND_RING_FRAMES;
    dev->ring_fill -= used;
    dev->ring_pos -= used;
    if (dev->ring_fill == 0)
        dev->ring_pos = 0.0;
}

static void
virtio_snd_put_buffer(int16_t *buffer, int len, void *priv)
{
    virtio_snd_t *dev = (virtio_snd_t *) priv;

    if (dev->streams[1].state != ST_RUNNING)
        return;

    for (int i = 0; i < len; i++) {
        uint32_t w;

        if (dev->cap_fill >= SND_CAP_FRAMES) {
            /* Overrun: drop the oldest frame. */
            dev->cap_rd = (dev->cap_rd + 1) % SND_CAP_FRAMES;
            dev->cap_fill--;
        }

        w                  = (dev->cap_rd + dev->cap_fill) % SND_CAP_FRAMES;
        dev->cap[w * 2]     = buffer[i * 2];
        dev->cap[w * 2 + 1] = buffer[i * 2 + 1];
        dev->cap_fill++;
    }
}

/* ---------------------------------------------------------------------------
 * Control queue.
 * ------------------------------------------------------------------------- */

static uint32_t
snd_query(virtio_snd_t *dev, const uint8_t *req, uint32_t req_len, uint32_t code, uint32_t *written)
{
    uint32_t start;
    uint32_t count;
    uint32_t size;
    uint32_t total;
    uint32_t item;

    if (req_len < 16)
        return VIRTIO_SND_S_BAD_MSG;

    start = le32(req + 4);
    count = le32(req + 8);
    size  = le32(req + 12);

    switch (code) {
        case VIRTIO_SND_R_PCM_INFO:
            total = SND_STREAMS;
            item  = SND_PCM_INFO_SZ;
            break;
        case VIRTIO_SND_R_CHMAP_INFO:
            total = SND_STREAMS;
            item  = SND_CHMAP_SZ;
            break;
        default:
            total = 0; /* no jacks */
            item  = 0;
            break;
    }

    if ((start >= total) || (count > (total - start)) || (size < item) ||
        ((4 + (uint64_t) count * size) > dev->elem->in_len))
        return VIRTIO_SND_S_BAD_MSG;

    for (uint32_t i = 0; i < count; i++) {
        uint8_t             info[256] = { 0 };
        const snd_stream_t *s         = &dev->streams[start + i];
        uint32_t            n         = (size < sizeof(info)) ? size : sizeof(info);

        /* hda_fn_nid = 0 */
        if (code == VIRTIO_SND_R_PCM_INFO) {
            put32(info + 4, 0); /* features */
            put64(info + 8, SND_FORMATS);
            put64(info + 16, SND_RATES);
            info[24] = s->direction;
            info[25] = 1; /* channels_min */
            info[26] = 2; /* channels_max */
        } else {
            info[4] = s->direction;
            info[5] = 2;
            info[6] = VIRTIO_SND_CHMAP_FL;
            info[7] = VIRTIO_SND_CHMAP_FR;
        }

        virtio_elem_write(dev->elem, 4 + i * size, info, n);
        /* Zero any larger structure the driver expects. */
        for (uint32_t z = n; z < size; z++)
            virtio_elem_write(dev->elem, 4 + i * size + z, "", 1);
    }

    *written = 4 + count * size;

    return VIRTIO_SND_S_OK;
}

static uint32_t
snd_set_params(virtio_snd_t *dev, const uint8_t *req, uint32_t req_len)
{
    snd_stream_t *s;
    uint32_t      id;
    uint8_t       channels;
    uint8_t       format;
    uint8_t       rate;

    if (req_len < 24)
        return VIRTIO_SND_S_BAD_MSG;

    id       = le32(req + 4);
    channels = req[20];
    format   = req[21];
    rate     = req[22];

    if (id >= SND_STREAMS)
        return VIRTIO_SND_S_BAD_MSG;

    s = &dev->streams[id];
    if (s->state == ST_RUNNING)
        return VIRTIO_SND_S_BAD_MSG;

    if ((channels < 1) || (channels > 2) || (format >= 64) || !(SND_FORMATS & (1ULL << format)) ||
        (rate >= 64) || !(SND_RATES & (1ULL << rate)))
        return VIRTIO_SND_S_NOT_SUPP;

    snd_flush_stream(dev, s);

    s->buffer_bytes = le32(req + 8);
    s->period_bytes = le32(req + 12);
    s->channels     = channels;
    s->format       = format;
    s->rate         = snd_rate_table[rate];
    s->state        = ST_PARAMS;

    virtio_snd_log("VirtIO-snd: stream %u: %u ch, format %u, %u Hz, buffer %u, period %u\n",
                   id, channels, format, s->rate, s->buffer_bytes, s->period_bytes);

    return VIRTIO_SND_S_OK;
}

static uint32_t
snd_pcm_op(virtio_snd_t *dev, const uint8_t *req, uint32_t req_len, uint32_t code)
{
    snd_stream_t *s;
    uint32_t      id;

    if (req_len < 8)
        return VIRTIO_SND_S_BAD_MSG;

    id = le32(req + 4);
    if (id >= SND_STREAMS)
        return VIRTIO_SND_S_BAD_MSG;

    s = &dev->streams[id];

    switch (code) {
        case VIRTIO_SND_R_PCM_PREPARE:
            if ((s->state == ST_NONE) || (s->state == ST_RUNNING))
                return VIRTIO_SND_S_BAD_MSG;
            snd_flush_stream(dev, s);
            s->state = ST_PREPARED;
            break;
        case VIRTIO_SND_R_PCM_RELEASE:
            if (s->state == ST_RUNNING)
                return VIRTIO_SND_S_BAD_MSG;
            snd_flush_stream(dev, s);
            if (s->state != ST_NONE)
                s->state = ST_PARAMS;
            break;
        case VIRTIO_SND_R_PCM_START:
            if (s->state != ST_PREPARED)
                return VIRTIO_SND_S_BAD_MSG;
            s->state = ST_RUNNING;
            if ((s->direction == VIRTIO_SND_D_INPUT) && !dev->cap_started) {
                sound_in_start_input();
                dev->cap_started = 1;
            }
            break;
        case VIRTIO_SND_R_PCM_STOP:
            if (s->state != ST_RUNNING)
                return VIRTIO_SND_S_BAD_MSG;
            s->state = ST_PREPARED;
            break;
        default:
            return VIRTIO_SND_S_NOT_SUPP;
    }

    snd_timer_update(dev);

    virtio_snd_log("VirtIO-snd: stream %u: request %04X -> state %u\n", id, code, s->state);

    return VIRTIO_SND_S_OK;
}

static void
snd_process_ctrl(virtio_snd_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;
    int           done = 0;

    while (virtio_queue_pop(vdev, SND_CTRLQ, dev->elem)) {
        uint8_t  req[64] = { 0 };
        uint32_t req_len = virtio_elem_read(dev->elem, 0, req, sizeof(req));
        uint32_t code    = le32(req);
        uint32_t status;
        uint32_t written = 4;
        uint8_t  hdr[4];

        if ((req_len < 4) || (dev->elem->in_len < 4))
            status = VIRTIO_SND_S_BAD_MSG;
        else switch (code) {
            case VIRTIO_SND_R_JACK_INFO:
            case VIRTIO_SND_R_PCM_INFO:
            case VIRTIO_SND_R_CHMAP_INFO:
                status = snd_query(dev, req, req_len, code, &written);
                break;
            case VIRTIO_SND_R_PCM_SET_PARAMS:
                status = snd_set_params(dev, req, req_len);
                break;
            case VIRTIO_SND_R_PCM_PREPARE:
            case VIRTIO_SND_R_PCM_RELEASE:
            case VIRTIO_SND_R_PCM_START:
            case VIRTIO_SND_R_PCM_STOP:
                status = snd_pcm_op(dev, req, req_len, code);
                break;
            default:
                status = VIRTIO_SND_S_NOT_SUPP;
                break;
        }

        if (status != VIRTIO_SND_S_OK)
            written = 4;

        virtio_snd_log("VirtIO-snd: control %04X (%u bytes, in %u) -> %04X\n", code, req_len, dev->elem->in_len, status);

        put32(hdr, status);
        virtio_elem_write(dev->elem, 0, hdr, 4);
        virtio_queue_push(vdev, SND_CTRLQ, dev->elem, (dev->elem->in_len >= 4) ? written : 0);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, SND_CTRLQ);
}

static void
virtio_snd_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_snd_t *dev = (virtio_snd_t *) vdev->priv;

    switch (q) {
        case SND_CTRLQ:
            snd_process_ctrl(dev);
            break;
        case SND_TXQ:
            snd_process_tx(dev);
            break;
        case SND_RXQ:
            snd_process_rx(dev);
            break;
        default:
            break; /* event queue: keep the buffers */
    }
}

static void
virtio_snd_reset_cb(virtio_dev_t *vdev)
{
    virtio_snd_t *dev = (virtio_snd_t *) vdev->priv;

    /* The queues are gone: drop the pending requests without completing. */
    for (int i = 0; i < SND_STREAMS; i++) {
        snd_stream_t *s = &dev->streams[i];

        s->state      = ST_NONE;
        s->pend_first = s->pend_count = 0;
        s->rd = s->wr = s->fill = 0;
        s->queued = s->consumed = 0;
        s->pos = s->frac = 0.0;
    }

    dev->cap_rd = dev->cap_fill = 0;
    dev->cap_pos = 0.0;
    dev->ring_rd = dev->ring_fill = 0;
    dev->ring_pos = 0.0;
    snd_timer_update(dev);
}

static const virtio_ops_t virtio_snd_ops = {
    .queue_notify   = virtio_snd_queue_notify,
    .reset          = virtio_snd_reset_cb,
    .config_read    = NULL,
    .config_write   = NULL,
    .status_changed = NULL
};

static void *
virtio_snd_init(const device_t *info)
{
    virtio_snd_t *dev = calloc(1, sizeof(virtio_snd_t));

    dev->elem = calloc(1, sizeof(virtio_elem_t));

    dev->streams[0].direction = VIRTIO_SND_D_OUTPUT;
    dev->streams[0].fifo      = calloc(1, SND_FIFO_SIZE);
    dev->streams[1].direction = VIRTIO_SND_D_INPUT;

    dev->vdev.name       = info->name;
    dev->vdev.type       = VIRTIO_ID_SOUND;
    dev->vdev.legacy     = 0;
    dev->vdev.class_code = 0x040100; /* multimedia audio controller */
    dev->vdev.config     = dev->config;
    dev->vdev.config_len = sizeof(dev->config);
    dev->vdev.ops        = &virtio_snd_ops;
    dev->vdev.priv       = dev;

    virtio_config_set32(&dev->vdev, 0, 0);           /* jacks */
    virtio_config_set32(&dev->vdev, 4, SND_STREAMS); /* streams */
    virtio_config_set32(&dev->vdev, 8, SND_STREAMS); /* chmaps */

    virtio_add_queue(&dev->vdev, SND_CTRLQ, 64);
    virtio_add_queue(&dev->vdev, SND_EVENTQ, 64);
    virtio_add_queue(&dev->vdev, SND_TXQ, SND_QSIZE);
    virtio_add_queue(&dev->vdev, SND_RXQ, SND_QSIZE);

    timer_add(&dev->timer, snd_tick, dev, 0);

    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    dev->source = sound_source_add_stream(I_NORMAL, virtio_snd_get_buffer, dev);
    sound_in_add_handler(virtio_snd_put_buffer, dev);

    return dev;
}

static void
virtio_snd_close(void *priv)
{
    virtio_snd_t *dev = (virtio_snd_t *) priv;

    timer_disable(&dev->timer);
    sound_source_remove(dev->source);
    sound_in_remove_handler(virtio_snd_put_buffer, dev);
    virtio_pci_close(&dev->vdev);
    free(dev->streams[0].fifo);
    free(dev->elem);
    free(dev);
}

static void
virtio_snd_reset(void *priv)
{
    virtio_snd_t *dev = (virtio_snd_t *) priv;

    virtio_pci_reset(&dev->vdev);
}

const device_t virtio_snd_device = {
    .name          = "VirtIO Sound",
    .internal_name = "virtio_snd",
    .flags         = DEVICE_PCI | DEVICE_AUDIO_IN,
    .local         = 0,
    .init          = virtio_snd_init,
    .close         = virtio_snd_close,
    .reset         = virtio_snd_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = NULL
};
