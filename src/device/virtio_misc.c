/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Small VirtIO devices:
 *
 *          - Entropy device (VirtIO 1.2, section 5.4): one request queue,
 *            every writable buffer is filled with random bytes.
 *
 *          - Console device (section 5.3), single port: queue 0 receives
 *            (nothing is ever sent to the guest, the buffers are held),
 *            queue 1 transmits. The guest's output, and every character
 *            written to the emerg_wr configuration register
 *            (VIRTIO_CONSOLE_F_EMERG_WRITE, usable before any queue is
 *            set up, which helps when bringing up a driver), goes to the
 *            configured file, or to the 86Box log when there is none.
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
#include <86box/random.h>
#include <86box/device.h>
#include <86box/plat.h>
#include <86box/plat_unused.h>
#include <86box/virtio.h>

/* ---------------------------------------------------------------------------
 * Entropy device.
 * ------------------------------------------------------------------------- */

typedef struct virtio_rng_t {
    virtio_dev_t   vdev;
    virtio_elem_t *elem;
    uint8_t        buf[4096];
} virtio_rng_t;

static void
virtio_rng_queue_notify(virtio_dev_t *vdev, UNUSED(int q))
{
    virtio_rng_t *dev  = (virtio_rng_t *) vdev->priv;
    int           done = 0;

    while (virtio_queue_pop(vdev, 0, dev->elem)) {
        uint32_t len = dev->elem->in_len;

        if (len > sizeof(dev->buf))
            len = sizeof(dev->buf);
        for (uint32_t i = 0; i < len; i++)
            dev->buf[i] = random_generate();

        virtio_elem_write(dev->elem, 0, dev->buf, len);
        virtio_queue_push(vdev, 0, dev->elem, len);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, 0);
}

static const virtio_ops_t virtio_rng_ops = {
    .queue_notify = virtio_rng_queue_notify
};

static void *
virtio_rng_init(const device_t *info)
{
    virtio_rng_t *dev = calloc(1, sizeof(virtio_rng_t));

    dev->elem = calloc(1, sizeof(virtio_elem_t));

    dev->vdev.name       = info->name;
    dev->vdev.type       = VIRTIO_ID_RNG;
    dev->vdev.legacy     = 1;
    dev->vdev.class_code = 0x00ff00; /* unclassified, as customary */
    dev->vdev.ops        = &virtio_rng_ops;
    dev->vdev.priv       = dev;

    virtio_add_queue(&dev->vdev, 0, 64);
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    return dev;
}

static void
virtio_rng_close(void *priv)
{
    virtio_rng_t *dev = (virtio_rng_t *) priv;

    virtio_pci_close(&dev->vdev);
    free(dev->elem);
    free(dev);
}

static void
virtio_rng_reset(void *priv)
{
    virtio_pci_reset(&((virtio_rng_t *) priv)->vdev);
}

const device_t virtio_rng_device = {
    .name          = "VirtIO RNG",
    .internal_name = "virtio_rng",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = virtio_rng_init,
    .close         = virtio_rng_close,
    .reset         = virtio_rng_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = NULL
};

/* ---------------------------------------------------------------------------
 * Console device.
 * ------------------------------------------------------------------------- */

#define VIRTIO_CONSOLE_F_SIZE        0
#define VIRTIO_CONSOLE_F_EMERG_WRITE 2

#define CON_CFG_COLS     0
#define CON_CFG_ROWS     2
#define CON_CFG_MAXPORTS 4
#define CON_CFG_EMERG    8
#define CON_CFG_LEN      12

typedef struct virtio_console_t {
    virtio_dev_t   vdev;
    uint8_t        config[CON_CFG_LEN];
    FILE          *fp;
    virtio_elem_t *elem;
    char           line[256];
    int            line_len;
    uint8_t        buf[4096];
} virtio_console_t;

static void
console_out(virtio_console_t *dev, const uint8_t *p, uint32_t len)
{
    if (dev->fp != NULL) {
        fwrite(p, 1, len, dev->fp);
        fflush(dev->fp);
        return;
    }

    /* To the log, a line at a time. */
    for (uint32_t i = 0; i < len; i++) {
        if ((p[i] == '\n') || (dev->line_len >= (int) (sizeof(dev->line) - 1))) {
            dev->line[dev->line_len] = '\0';
            pclog("VirtIO console: %s\n", dev->line);
            dev->line_len = 0;
        } else if (p[i] != '\r')
            dev->line[dev->line_len++] = p[i];
    }
}

static void
virtio_console_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_console_t *dev  = (virtio_console_t *) vdev->priv;
    int               done = 0;

    if (q != 1)
        return; /* receive buffers: held, no input */

    while (virtio_queue_pop(vdev, 1, dev->elem)) {
        uint32_t off = 0;

        while (off < dev->elem->out_len) {
            uint32_t n = virtio_elem_read(dev->elem, off, dev->buf, sizeof(dev->buf));

            if (n == 0)
                break;
            console_out(dev, dev->buf, n);
            off += n;
        }

        virtio_queue_push(vdev, 1, dev->elem, 0);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, 1);
}

static void
virtio_console_config_write(virtio_dev_t *vdev, uint32_t off, UNUSED(int len))
{
    virtio_console_t *dev = (virtio_console_t *) vdev->priv;

    if ((off >= CON_CFG_EMERG) && (off < (CON_CFG_EMERG + 4))) {
        uint8_t c = dev->config[CON_CFG_EMERG];

        console_out(dev, &c, 1);
        virtio_config_set32(vdev, CON_CFG_EMERG, 0);
    }
}

static const virtio_ops_t virtio_console_ops = {
    .queue_notify = virtio_console_queue_notify,
    .config_write = virtio_console_config_write
};

static void *
virtio_console_init(const device_t *info)
{
    virtio_console_t *dev = calloc(1, sizeof(virtio_console_t));
    const char       *fn  = device_get_config_string("output");

    dev->elem = calloc(1, sizeof(virtio_elem_t));

    if ((fn != NULL) && (fn[0] != '\0')) {
        dev->fp = plat_fopen(fn, "ab");
        if (dev->fp == NULL)
            warning("VirtIO console: could not open \"%s\"\n", fn);
    }

    dev->vdev.name          = info->name;
    dev->vdev.type          = VIRTIO_ID_CONSOLE;
    dev->vdev.legacy        = 1;
    dev->vdev.class_code    = 0x078000; /* other communications controller */
    dev->vdev.host_features = VIRTIO_BIT(VIRTIO_CONSOLE_F_SIZE) | VIRTIO_BIT(VIRTIO_CONSOLE_F_EMERG_WRITE);
    dev->vdev.config        = dev->config;
    dev->vdev.config_len    = CON_CFG_LEN;
    dev->vdev.ops           = &virtio_console_ops;
    dev->vdev.priv          = dev;

    virtio_config_set16(&dev->vdev, CON_CFG_COLS, 80);
    virtio_config_set16(&dev->vdev, CON_CFG_ROWS, 25);
    virtio_config_set32(&dev->vdev, CON_CFG_MAXPORTS, 1);

    virtio_add_queue(&dev->vdev, 0, 64);
    virtio_add_queue(&dev->vdev, 1, 64);
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    return dev;
}

static void
virtio_console_close(void *priv)
{
    virtio_console_t *dev = (virtio_console_t *) priv;

    if (dev->line_len)
        console_out(dev, (const uint8_t *) "\n", 1);
    virtio_pci_close(&dev->vdev);
    if (dev->fp != NULL)
        fclose(dev->fp);
    free(dev->elem);
    free(dev);
}

static void
virtio_console_reset(void *priv)
{
    virtio_pci_reset(&((virtio_console_t *) priv)->vdev);
}

// clang-format off
static const device_config_t virtio_console_config[] = {
    {
        .name           = "output",
        .description    = "Output file (empty: the log)",
        .type           = CONFIG_FNAME,
        .default_string = "",
        .default_int    = 0,
        .file_filter    = "Text files (*.txt *.log)|*.txt;*.log",
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};
// clang-format on

const device_t virtio_console_device = {
    .name          = "VirtIO Console",
    .internal_name = "virtio_console",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = virtio_console_init,
    .close         = virtio_console_close,
    .reset         = virtio_console_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = virtio_console_config
};
