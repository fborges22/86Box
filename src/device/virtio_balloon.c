/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO traditional memory balloon (VirtIO 1.2, section 5.5).
 *
 *          The host asks the guest to give up memory by raising num_pages
 *          (the target, in 4 KB pages): the driver hands pages over on the
 *          inflate queue and updates `actual`. The target comes from the
 *          device configuration and can be changed while the machine runs
 *          through the automation socket ("balloon <MB>"). 86Box allocates
 *          the guest's RAM as one block, so the pages are only counted, not
 *          given back to the host; the balloon is for exercising guests and
 *          drivers under memory pressure, and for reading the guest's memory
 *          statistics (VIRTIO_BALLOON_F_STATS_VQ), which are requested every
 *          `stats_interval` seconds of emulated time.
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
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/timer.h>
#include <86box/device.h>
#include <86box/plat_unused.h>
#include <86box/virtio.h>

#define VIRTIO_BALLOON_F_MUST_TELL_HOST 0
#define VIRTIO_BALLOON_F_STATS_VQ       1
#define VIRTIO_BALLOON_F_DEFLATE_ON_OOM 2

#define Q_INFLATE 0
#define Q_DEFLATE 1
#define Q_STATS   2

#define CFG_NUM_PAGES 0
#define CFG_ACTUAL    4
#define CFG_LEN       8

#ifdef ENABLE_VIRTIO_BALLOON_LOG
int virtio_balloon_do_log = ENABLE_VIRTIO_BALLOON_LOG;

static void
virtio_balloon_log(const char *fmt, ...)
{
    va_list ap;

    if (virtio_balloon_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define virtio_balloon_log(fmt, ...)
#endif

typedef struct virtio_balloon_t {
    virtio_dev_t   vdev;
    uint8_t        config[CFG_LEN];
    virtio_elem_t *elem;

    uint32_t       inflated; /* pages the driver has handed over */

    /* The stats buffer the driver gave, held until the next request. */
    virtio_elem_t *stats_elem;
    int            stats_held;
    uint64_t       stats[VIRTIO_BALLOON_S_NR];
    uint32_t       stats_valid; /* bit n: stats[n] was reported */
    uint32_t       stats_count; /* reports received */
    double         stats_interval_us;
    pc_timer_t     stats_timer;
} virtio_balloon_t;

static virtio_balloon_t *balloon; /* the one balloon, for the automation socket */

/* Inflate and deflate: arrays of 32-bit page frame numbers. */
static void
balloon_pages(virtio_balloon_t *dev, int q)
{
    virtio_dev_t *vdev = &dev->vdev;
    int           done = 0;

    while (virtio_queue_pop(vdev, q, dev->elem)) {
        uint32_t n = dev->elem->out_len / 4;

        if (q == Q_INFLATE)
            dev->inflated += n;
        else
            dev->inflated = (n > dev->inflated) ? 0 : (dev->inflated - n);

        virtio_queue_push(vdev, q, dev->elem, 0);
        done++;
    }

    if (done) {
        virtio_balloon_log("VirtIO balloon: %u pages inflated\n", dev->inflated);
        virtio_queue_notify(vdev, q);
    }
}

/* A stats buffer: 10-byte entries, a 16-bit tag and a 64-bit value. */
static void
balloon_stats_in(virtio_balloon_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;

    if (dev->stats_held)
        return;

    if (!virtio_queue_pop(vdev, Q_STATS, dev->stats_elem))
        return;

    for (uint32_t off = 0; (off + 10) <= dev->stats_elem->out_len; off += 10) {
        uint8_t  e[10];
        uint16_t tag;
        uint64_t val = 0;

        virtio_elem_read(dev->stats_elem, off, e, 10);
        tag = e[0] | (e[1] << 8);
        for (int i = 0; i < 8; i++)
            val |= (uint64_t) e[2 + i] << (i * 8);

        if (tag < VIRTIO_BALLOON_S_NR) {
            dev->stats[tag] = val;
            dev->stats_valid |= 1u << tag;
        }
    }

    dev->stats_count++;
    dev->stats_held = 1;
}

/* Ask for fresh statistics: give the held buffer back. */
static void
balloon_stats_timer(void *priv)
{
    virtio_balloon_t *dev = (virtio_balloon_t *) priv;

    if (dev->stats_held && virtio_queue_ready(&dev->vdev, Q_STATS)) {
        dev->stats_held = 0;
        virtio_queue_complete(&dev->vdev, Q_STATS, dev->stats_elem, 0);
    }

    timer_on_auto(&dev->stats_timer, dev->stats_interval_us);
}

static void
virtio_balloon_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_balloon_t *dev = (virtio_balloon_t *) vdev->priv;

    if (q == Q_STATS)
        balloon_stats_in(dev);
    else
        balloon_pages(dev, q);
}

static void
virtio_balloon_reset(virtio_dev_t *vdev)
{
    virtio_balloon_t *dev = (virtio_balloon_t *) vdev->priv;

    /* The guest has all its memory back; a held stats buffer is gone. */
    dev->inflated    = 0;
    dev->stats_held  = 0;
    dev->stats_valid = 0;
    virtio_config_set32(vdev, CFG_ACTUAL, 0);
}

static const virtio_ops_t virtio_balloon_ops = {
    .queue_notify = virtio_balloon_queue_notify,
    .reset        = virtio_balloon_reset
};

int
virtio_balloon_query(virtio_balloon_info_t *info)
{
    if (balloon == NULL)
        return 0;

    memset(info, 0, sizeof(virtio_balloon_info_t));
    info->target   = virtio_config_get32(&balloon->vdev, CFG_NUM_PAGES);
    info->actual   = virtio_config_get32(&balloon->vdev, CFG_ACTUAL);
    info->inflated = balloon->inflated;
    info->driver   = !!(balloon->vdev.status & VIRTIO_STATUS_DRIVER_OK);
    info->stats_valid = balloon->stats_valid;
    info->stats_count = balloon->stats_count;
    memcpy(info->stats, balloon->stats, sizeof(info->stats));

    return 1;
}

int
virtio_balloon_set_target(uint32_t pages)
{
    if (balloon == NULL)
        return 0;

    if (virtio_config_get32(&balloon->vdev, CFG_NUM_PAGES) != pages) {
        virtio_config_set32(&balloon->vdev, CFG_NUM_PAGES, pages);
        virtio_config_changed(&balloon->vdev);
    }

    return 1;
}

static void *
virtio_balloon_init(const device_t *info)
{
    virtio_balloon_t *dev = calloc(1, sizeof(virtio_balloon_t));
    uint32_t          mb  = device_get_config_int("target");

    dev->elem       = calloc(1, sizeof(virtio_elem_t));
    dev->stats_elem = calloc(1, sizeof(virtio_elem_t));

    dev->vdev.name          = info->name;
    dev->vdev.type          = VIRTIO_ID_BALLOON;
    dev->vdev.legacy        = 1;
    dev->vdev.class_code    = 0x05ff00; /* other memory controller */
    dev->vdev.host_features = VIRTIO_BIT(VIRTIO_BALLOON_F_STATS_VQ) |
                              VIRTIO_BIT(VIRTIO_BALLOON_F_DEFLATE_ON_OOM);
    dev->vdev.config        = dev->config;
    dev->vdev.config_len    = CFG_LEN;
    dev->vdev.ops           = &virtio_balloon_ops;
    dev->vdev.priv          = dev;

    virtio_config_set32(&dev->vdev, CFG_NUM_PAGES, mb * 256);

    virtio_add_queue(&dev->vdev, Q_INFLATE, 128);
    virtio_add_queue(&dev->vdev, Q_DEFLATE, 128);
    virtio_add_queue(&dev->vdev, Q_STATS, 128);
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    dev->stats_interval_us = device_get_config_int("stats_interval") * 1000000.0;
    if (dev->stats_interval_us > 0.0) {
        timer_add(&dev->stats_timer, balloon_stats_timer, dev, 0);
        timer_on_auto(&dev->stats_timer, dev->stats_interval_us);
    }

    balloon = dev;

    return dev;
}

static void
virtio_balloon_close(void *priv)
{
    virtio_balloon_t *dev = (virtio_balloon_t *) priv;

    if (dev->stats_interval_us > 0.0)
        timer_stop(&dev->stats_timer);
    virtio_pci_close(&dev->vdev);
    if (balloon == dev)
        balloon = NULL;
    free(dev->stats_elem);
    free(dev->elem);
    free(dev);
}

static void
virtio_balloon_pci_reset(void *priv)
{
    virtio_pci_reset(&((virtio_balloon_t *) priv)->vdev);
}

// clang-format off
static const device_config_t virtio_balloon_config[] = {
    {
        .name           = "target",
        .description    = "Balloon size at start (MB)",
        .type           = CONFIG_SPINNER,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { .min = 0, .max = 4096, .step = 1 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "stats_interval",
        .description    = "Memory statistics interval (s, 0: off)",
        .type           = CONFIG_SPINNER,
        .default_string = NULL,
        .default_int    = 2,
        .file_filter    = NULL,
        .spinner        = { .min = 0, .max = 3600, .step = 1 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};
// clang-format on

const device_t virtio_balloon_device = {
    .name          = "VirtIO Balloon",
    .internal_name = "virtio_balloon",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = virtio_balloon_init,
    .close         = virtio_balloon_close,
    .reset         = virtio_balloon_pci_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = virtio_balloon_config
};
