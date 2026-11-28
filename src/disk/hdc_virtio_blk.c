/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO block device (VirtIO 1.2, section 5.2).
 *
 *          One request queue. The disk is a raw image file chosen in the
 *          device configuration (512-byte sectors). Requests complete
 *          synchronously when the driver notifies the queue.
 *
 *          Supported requests: IN, OUT, FLUSH, GET_ID; DISCARD and
 *          WRITE_ZEROES are refused with UNSUPP since their features are
 *          not offered.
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
#include <86box/device.h>
#include <86box/plat.h>
#include <86box/ui.h>
#include <86box/plat_unused.h>
#include <86box/virtio.h>

#define VIRTIO_BLK_F_SIZE_MAX 1
#define VIRTIO_BLK_F_SEG_MAX  2
#define VIRTIO_BLK_F_GEOMETRY 4
#define VIRTIO_BLK_F_RO       5
#define VIRTIO_BLK_F_BLK_SIZE 6
#define VIRTIO_BLK_F_FLUSH    9

#define VIRTIO_BLK_T_IN       0
#define VIRTIO_BLK_T_OUT      1
#define VIRTIO_BLK_T_FLUSH    4
#define VIRTIO_BLK_T_GET_ID   8

#define VIRTIO_BLK_S_OK       0
#define VIRTIO_BLK_S_IOERR    1
#define VIRTIO_BLK_S_UNSUPP   2

#define VIRTIO_BLK_ID_BYTES   20
#define VIRTIO_BLK_SECTOR     512

#define VIRTIO_BLK_QUEUE_SIZE 256
#define VIRTIO_BLK_SEG_MAX    (VIRTIO_BLK_QUEUE_SIZE - 2)

/* Configuration layout. */
#define CFG_CAPACITY  0
#define CFG_SIZE_MAX  8
#define CFG_SEG_MAX   12
#define CFG_GEOM_CYL  16
#define CFG_GEOM_HEAD 18
#define CFG_GEOM_SECT 19
#define CFG_BLK_SIZE  20
#define CFG_LEN       36

#define BOUNCE_SIZE   65536

typedef struct virtio_blk_t {
    virtio_dev_t   vdev;
    uint8_t        config[CFG_LEN];
    FILE          *fp;
    uint64_t       sectors;
    int            read_only;
    int            inst;
    char           serial[VIRTIO_BLK_ID_BYTES + 1];
    virtio_elem_t *elem;
    uint8_t        bounce[BOUNCE_SIZE];
} virtio_blk_t;

#ifdef ENABLE_VIRTIO_BLK_LOG
int virtio_blk_do_log = ENABLE_VIRTIO_BLK_LOG;

static void
virtio_blk_log(const char *fmt, ...)
{
    va_list ap;

    if (virtio_blk_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define virtio_blk_log(fmt, ...)
#endif

static uint8_t
virtio_blk_rw(virtio_blk_t *dev, uint64_t sector, uint32_t len, int write)
{
    uint32_t pos = 0;

    if (dev->fp == NULL)
        return VIRTIO_BLK_S_IOERR;

    if (write && dev->read_only)
        return VIRTIO_BLK_S_IOERR;

    if (len & (VIRTIO_BLK_SECTOR - 1))
        return VIRTIO_BLK_S_IOERR;

    if ((sector > dev->sectors) || ((len / VIRTIO_BLK_SECTOR) > (dev->sectors - sector)))
        return VIRTIO_BLK_S_IOERR;

    if (fseeko64(dev->fp, (int64_t) (sector * VIRTIO_BLK_SECTOR), SEEK_SET) != 0)
        return VIRTIO_BLK_S_IOERR;

    while (pos < len) {
        uint32_t n = len - pos;

        if (n > BOUNCE_SIZE)
            n = BOUNCE_SIZE;

        if (write) {
            /* The data follows the 16-byte header in the readable part. */
            virtio_elem_read(dev->elem, 16 + pos, dev->bounce, n);
            if (fwrite(dev->bounce, 1, n, dev->fp) != n)
                return VIRTIO_BLK_S_IOERR;
        } else {
            size_t got = fread(dev->bounce, 1, n, dev->fp);

            /* Past the end of a short image file reads as zeroes. */
            if (got < n)
                memset(dev->bounce + got, 0x00, n - got);
            virtio_elem_write(dev->elem, pos, dev->bounce, n);
        }

        pos += n;
    }

    return VIRTIO_BLK_S_OK;
}

static void
virtio_blk_process(virtio_blk_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;
    int           done = 0;

    while (virtio_queue_pop(vdev, 0, dev->elem)) {
        virtio_elem_t *e = dev->elem;
        uint8_t        hdr[16];
        uint8_t        status;
        uint32_t       type;
        uint64_t       sector;
        uint32_t       written = 0;
        uint32_t       data_in;

        if ((e->out_len < 16) || (e->in_len < 1)) {
            /* Malformed: no header or no status byte. */
            virtio_queue_push(vdev, 0, e, 0);
            done++;
            continue;
        }

        virtio_elem_read(e, 0, hdr, 16);
        type   = hdr[0] | (hdr[1] << 8) | (hdr[2] << 16) | ((uint32_t) hdr[3] << 24);
        sector = 0;
        for (int i = 0; i < 8; i++)
            sector |= (uint64_t) hdr[8 + i] << (i * 8);

        /* The status byte is the last writable byte. */
        data_in = e->in_len - 1;

        switch (type) {
            case VIRTIO_BLK_T_IN:
                status  = virtio_blk_rw(dev, sector, data_in, 0);
                written = (status == VIRTIO_BLK_S_OK) ? data_in : 0;
                break;
            case VIRTIO_BLK_T_OUT:
                status = virtio_blk_rw(dev, sector, e->out_len - 16, 1);
                break;
            case VIRTIO_BLK_T_FLUSH:
                status = (dev->fp && !fflush(dev->fp)) ? VIRTIO_BLK_S_OK : VIRTIO_BLK_S_IOERR;
                break;
            case VIRTIO_BLK_T_GET_ID: {
                uint8_t id[VIRTIO_BLK_ID_BYTES] = { 0 };
                uint32_t n = (data_in < VIRTIO_BLK_ID_BYTES) ? data_in : VIRTIO_BLK_ID_BYTES;

                memcpy(id, dev->serial, strlen(dev->serial));
                virtio_elem_write(e, 0, id, n);
                written = n;
                status  = VIRTIO_BLK_S_OK;
                break;
            }
            default:
                virtio_blk_log("VirtIO-blk: unsupported request %u\n", type);
                status = VIRTIO_BLK_S_UNSUPP;
                break;
        }

        virtio_blk_log("VirtIO-blk: type %u sector %llu len %u -> %u\n", type,
                       (unsigned long long) sector, data_in, status);

        virtio_elem_write(e, data_in, &status, 1);
        virtio_queue_push(vdev, 0, e, written + 1);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, 0);
}

static void
virtio_blk_queue_notify(virtio_dev_t *vdev, UNUSED(int q))
{
    virtio_blk_process((virtio_blk_t *) vdev->priv);
}

static void
virtio_blk_update_config(virtio_blk_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;
    uint64_t      cyl  = dev->sectors / (16 * 63);

    if (cyl > 65535)
        cyl = 65535;

    memset(dev->config, 0x00, sizeof(dev->config));
    virtio_config_set64(vdev, CFG_CAPACITY, dev->sectors);
    virtio_config_set32(vdev, CFG_SIZE_MAX, BOUNCE_SIZE);
    virtio_config_set32(vdev, CFG_SEG_MAX, VIRTIO_BLK_SEG_MAX);
    virtio_config_set16(vdev, CFG_GEOM_CYL, (uint16_t) cyl);
    dev->config[CFG_GEOM_HEAD] = 16;
    dev->config[CFG_GEOM_SECT] = 63;
    virtio_config_set32(vdev, CFG_BLK_SIZE, VIRTIO_BLK_SECTOR);
}

static const virtio_ops_t virtio_blk_ops = {
    .queue_notify   = virtio_blk_queue_notify,
    .reset          = NULL,
    .config_read    = NULL,
    .config_write   = NULL,
    .status_changed = NULL
};

static void *
virtio_blk_init(const device_t *info)
{
    virtio_blk_t *dev = calloc(1, sizeof(virtio_blk_t));
    const char   *fn;

    dev->elem      = calloc(1, sizeof(virtio_elem_t));
    dev->inst      = device_get_instance();
    dev->read_only = device_get_config_int("read_only");
    fn             = device_get_config_string("image");

    if ((fn != NULL) && (fn[0] != '\0')) {
        if (!dev->read_only)
            dev->fp = plat_fopen64(fn, "rb+");
        if (dev->fp == NULL) {
            dev->fp = plat_fopen64(fn, "rb");
            if (dev->fp != NULL)
                dev->read_only = 1;
        }
        if (dev->fp != NULL) {
            fseeko64(dev->fp, 0, SEEK_END);
            dev->sectors = (uint64_t) ftello64(dev->fp) / VIRTIO_BLK_SECTOR;
        } else
            warning("VirtIO block: could not open \"%s\"\n", fn);
    }

    snprintf(dev->serial, sizeof(dev->serial), "86BOX-VIRTIO-BLK-%d", dev->inst);

    dev->vdev.name          = info->name;
    dev->vdev.type          = VIRTIO_ID_BLOCK;
    dev->vdev.legacy        = 1;
    dev->vdev.class_code    = 0x010000; /* SCSI storage controller, as customary */
    dev->vdev.host_features = VIRTIO_BIT(VIRTIO_BLK_F_SIZE_MAX) | VIRTIO_BIT(VIRTIO_BLK_F_SEG_MAX) |
                              VIRTIO_BIT(VIRTIO_BLK_F_GEOMETRY) | VIRTIO_BIT(VIRTIO_BLK_F_BLK_SIZE) |
                              VIRTIO_BIT(VIRTIO_BLK_F_FLUSH) | VIRTIO_BIT(VIRTIO_F_ANY_LAYOUT);
    if (dev->read_only)
        dev->vdev.host_features |= VIRTIO_BIT(VIRTIO_BLK_F_RO);
    dev->vdev.config        = dev->config;
    dev->vdev.config_len    = CFG_LEN;
    dev->vdev.ops           = &virtio_blk_ops;
    dev->vdev.priv          = dev;

    virtio_add_queue(&dev->vdev, 0, VIRTIO_BLK_QUEUE_SIZE);
    virtio_blk_update_config(dev);
    virtio_pci_set_rom(&dev->vdev, virtio_blk_rom, virtio_blk_rom_size, device_get_config_int("bios"));
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    return dev;
}

static void
virtio_blk_close(void *priv)
{
    virtio_blk_t *dev = (virtio_blk_t *) priv;

    virtio_pci_close(&dev->vdev);
    if (dev->fp != NULL)
        fclose(dev->fp);
    free(dev->elem);
    free(dev);
}

static void
virtio_blk_reset(void *priv)
{
    virtio_blk_t *dev = (virtio_blk_t *) priv;

    virtio_pci_reset(&dev->vdev);
}

// clang-format off
static const device_config_t virtio_blk_config[] = {
    {
        .name           = "image",
        .description    = "Raw disk image",
        .type           = CONFIG_FNAME,
        .default_string = "",
        .default_int    = 0,
        .file_filter    = "Raw disk images (*.img *.ima *.raw *.bin *.iso)|*.img;*.ima;*.raw;*.bin;*.iso",
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    {
        .name           = "bios",
        .description    = "Boot ROM (INT 13h)",
        .type           = CONFIG_BINARY,
        .default_string = NULL,
        .default_int    = 1,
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

const device_t virtio_blk_device = {
    .name          = "VirtIO Block",
    .internal_name = "virtio_blk",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = virtio_blk_init,
    .close         = virtio_blk_close,
    .reset         = virtio_blk_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = virtio_blk_config
};
