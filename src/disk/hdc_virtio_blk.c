/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO block devices (VirtIO 1.2, section 5.2).
 *
 *          The "VirtIO Block" disk controller gives each hard disk on bus
 *          VirtIO (hard disk settings, channels 0 to HDD_VIRTIO_MAX - 1)
 *          its own VirtIO block PCI function, as QEMU's virtio-blk-pci
 *          does. The disks go through the usual hard disk image layer, so
 *          raw, HDI, HDX and VHD images all work. One request queue per
 *          disk; requests complete synchronously when the driver notifies
 *          the queue.
 *
 *          Supported requests: IN, OUT, FLUSH, GET_ID, DISCARD (accepted
 *          and ignored, which the specification allows) and WRITE_ZEROES.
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
#include <wchar.h>
#define HAVE_STDARG_H
#include <86box/86box.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/device.h>
#include <86box/hdd.h>
#include <86box/plat.h>
#include <86box/ui.h>
#include <86box/plat_unused.h>
#include <86box/virtio.h>

#define VIRTIO_BLK_F_SIZE_MAX     1
#define VIRTIO_BLK_F_SEG_MAX      2
#define VIRTIO_BLK_F_GEOMETRY     4
#define VIRTIO_BLK_F_RO           5
#define VIRTIO_BLK_F_BLK_SIZE     6
#define VIRTIO_BLK_F_FLUSH        9
#define VIRTIO_BLK_F_DISCARD      13
#define VIRTIO_BLK_F_WRITE_ZEROES 14

#define VIRTIO_BLK_T_IN           0
#define VIRTIO_BLK_T_OUT          1
#define VIRTIO_BLK_T_FLUSH        4
#define VIRTIO_BLK_T_GET_ID       8
#define VIRTIO_BLK_T_DISCARD      11
#define VIRTIO_BLK_T_WRITE_ZEROES 13

#define VIRTIO_BLK_S_OK           0
#define VIRTIO_BLK_S_IOERR        1
#define VIRTIO_BLK_S_UNSUPP       2

#define VIRTIO_BLK_ID_BYTES       20
#define VIRTIO_BLK_SECTOR         512

#define VIRTIO_BLK_QUEUE_SIZE     256
#define VIRTIO_BLK_SEG_MAX        (VIRTIO_BLK_QUEUE_SIZE - 2)

/* Discard / write zeroes: segments per request, sectors per segment. */
#define VIRTIO_BLK_DWZ_SEG_MAX    1
#define VIRTIO_BLK_DWZ_SECT_MAX   65536

/* Configuration layout. */
#define CFG_CAPACITY      0
#define CFG_SIZE_MAX      8
#define CFG_SEG_MAX       12
#define CFG_GEOM_CYL      16
#define CFG_GEOM_HEAD     18
#define CFG_GEOM_SECT     19
#define CFG_BLK_SIZE      20
#define CFG_MAX_DISC_SECT 36
#define CFG_MAX_DISC_SEG  40
#define CFG_DISC_ALIGN    44
#define CFG_MAX_WZ_SECT   48
#define CFG_MAX_WZ_SEG    52
#define CFG_WZ_MAY_UNMAP  56
#define CFG_LEN           60

#define BOUNCE_SECTORS    128
#define BOUNCE_SIZE       (BOUNCE_SECTORS * VIRTIO_BLK_SECTOR)

typedef struct virtio_blk_t {
    virtio_dev_t   vdev;
    uint8_t        config[CFG_LEN];
    uint8_t        hdd_id;  /* index in hdd[] */
    uint8_t        channel; /* VirtIO bus channel */
    uint64_t       sectors;
    int            read_only;
    char           serial[VIRTIO_BLK_ID_BYTES + 1];
    virtio_elem_t *elem;
    uint8_t        bounce[BOUNCE_SIZE];
} virtio_blk_t;

typedef struct virtio_blk_ctrl_t {
    int           count;
    virtio_blk_t *disks[HDD_VIRTIO_MAX];
} virtio_blk_ctrl_t;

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

static int
virtio_blk_range_ok(const virtio_blk_t *dev, uint64_t sector, uint64_t count)
{
    return (sector <= dev->sectors) && (count <= (dev->sectors - sector));
}

static uint8_t
virtio_blk_rw(virtio_blk_t *dev, uint64_t sector, uint32_t len, int write)
{
    uint32_t pos = 0;

    if (write && dev->read_only)
        return VIRTIO_BLK_S_IOERR;

    if (len & (VIRTIO_BLK_SECTOR - 1))
        return VIRTIO_BLK_S_IOERR;

    if (!virtio_blk_range_ok(dev, sector, len / VIRTIO_BLK_SECTOR))
        return VIRTIO_BLK_S_IOERR;

    if (write)
        ui_sb_update_icon_write(SB_HDD | HDD_SB_VIRTIO, 1);
    else
        ui_sb_update_icon(SB_HDD | HDD_SB_VIRTIO, 1);

    while (pos < len) {
        uint32_t n     = len - pos;
        uint32_t sect  = (uint32_t) (sector + (pos / VIRTIO_BLK_SECTOR));

        if (n > BOUNCE_SIZE)
            n = BOUNCE_SIZE;

        if (write) {
            /* The data follows the 16-byte header in the readable part. */
            virtio_elem_read(dev->elem, 16 + pos, dev->bounce, n);
            if (hdd_image_write(dev->hdd_id, sect, n / VIRTIO_BLK_SECTOR, dev->bounce) < 0)
                return VIRTIO_BLK_S_IOERR;
        } else {
            if (hdd_image_read(dev->hdd_id, sect, n / VIRTIO_BLK_SECTOR, dev->bounce) < 0)
                return VIRTIO_BLK_S_IOERR;
            virtio_elem_write(dev->elem, pos, dev->bounce, n);
        }

        pos += n;
    }

    return VIRTIO_BLK_S_OK;
}

/* DISCARD and WRITE_ZEROES: a list of 16-byte segments after the header. */
static uint8_t
virtio_blk_dwz(virtio_blk_t *dev, uint32_t type)
{
    const virtio_elem_t *e    = dev->elem;
    uint32_t             len  = e->out_len - 16;
    uint32_t             segs = len / 16;

    if ((len & 15) || (segs == 0) || (segs > VIRTIO_BLK_DWZ_SEG_MAX))
        return VIRTIO_BLK_S_IOERR;

    if (dev->read_only)
        return VIRTIO_BLK_S_IOERR;

    for (uint32_t s = 0; s < segs; s++) {
        uint8_t  seg[16];
        uint64_t sector = 0;
        uint32_t num;
        uint32_t flags;

        virtio_elem_read(e, 16 + (s * 16), seg, 16);
        for (int i = 0; i < 8; i++)
            sector |= (uint64_t) seg[i] << (i * 8);
        num   = seg[8] | (seg[9] << 8) | (seg[10] << 16) | ((uint32_t) seg[11] << 24);
        flags = seg[12] | (seg[13] << 8) | (seg[14] << 16) | ((uint32_t) seg[15] << 24);

        /* Flags: only "unmap" (bit 0), and only for WRITE_ZEROES. */
        if ((flags & ~1u) || ((type == VIRTIO_BLK_T_DISCARD) && flags))
            return VIRTIO_BLK_S_UNSUPP;

        if ((num > VIRTIO_BLK_DWZ_SECT_MAX) || !virtio_blk_range_ok(dev, sector, num))
            return VIRTIO_BLK_S_IOERR;

        if ((type == VIRTIO_BLK_T_WRITE_ZEROES) && num) {
            ui_sb_update_icon_write(SB_HDD | HDD_SB_VIRTIO, 1);
            if (hdd_image_zero(dev->hdd_id, (uint32_t) sector, num) < 0)
                return VIRTIO_BLK_S_IOERR;
        }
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
                hdd_image_sync(dev->hdd_id);
                status = VIRTIO_BLK_S_OK;
                break;
            case VIRTIO_BLK_T_GET_ID: {
                uint8_t  id[VIRTIO_BLK_ID_BYTES] = { 0 };
                uint32_t n = (data_in < VIRTIO_BLK_ID_BYTES) ? data_in : VIRTIO_BLK_ID_BYTES;

                memcpy(id, dev->serial, strlen(dev->serial));
                virtio_elem_write(e, 0, id, n);
                written = n;
                status  = VIRTIO_BLK_S_OK;
                break;
            }
            case VIRTIO_BLK_T_DISCARD:
            case VIRTIO_BLK_T_WRITE_ZEROES:
                status = virtio_blk_dwz(dev, type);
                break;
            default:
                virtio_blk_log("VirtIO-blk: unsupported request %u\n", type);
                status = VIRTIO_BLK_S_UNSUPP;
                break;
        }

        virtio_blk_log("VirtIO-blk %i: type %u sector %llu len %u -> %u\n", dev->channel, type,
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
    virtio_dev_t      *vdev = &dev->vdev;
    const hard_disk_t *hd   = &hdd[dev->hdd_id];
    uint32_t           cyl  = hd->tracks;
    uint32_t           hpc  = hd->hpc;
    uint32_t           spt  = hd->spt;

    /* The geometry of the hard disk settings, as far as it fits. */
    if ((hpc == 0) || (spt == 0) || (hpc > 255) || (spt > 255)) {
        hpc = 16;
        spt = 63;
        cyl = (uint32_t) (dev->sectors / (16 * 63));
    }
    if (cyl > 65535)
        cyl = 65535;

    memset(dev->config, 0x00, sizeof(dev->config));
    virtio_config_set64(vdev, CFG_CAPACITY, dev->sectors);
    virtio_config_set32(vdev, CFG_SIZE_MAX, BOUNCE_SIZE);
    virtio_config_set32(vdev, CFG_SEG_MAX, VIRTIO_BLK_SEG_MAX);
    virtio_config_set16(vdev, CFG_GEOM_CYL, (uint16_t) cyl);
    dev->config[CFG_GEOM_HEAD] = (uint8_t) hpc;
    dev->config[CFG_GEOM_SECT] = (uint8_t) spt;
    virtio_config_set32(vdev, CFG_BLK_SIZE, VIRTIO_BLK_SECTOR);
    virtio_config_set32(vdev, CFG_MAX_DISC_SECT, VIRTIO_BLK_DWZ_SECT_MAX);
    virtio_config_set32(vdev, CFG_MAX_DISC_SEG, VIRTIO_BLK_DWZ_SEG_MAX);
    virtio_config_set32(vdev, CFG_DISC_ALIGN, 1);
    virtio_config_set32(vdev, CFG_MAX_WZ_SECT, VIRTIO_BLK_DWZ_SECT_MAX);
    virtio_config_set32(vdev, CFG_MAX_WZ_SEG, VIRTIO_BLK_DWZ_SEG_MAX);
    dev->config[CFG_WZ_MAY_UNMAP] = 0;
}

static const virtio_ops_t virtio_blk_ops = {
    .queue_notify   = virtio_blk_queue_notify,
    .reset          = NULL,
    .config_read    = NULL,
    .config_write   = NULL,
    .status_changed = NULL
};

static virtio_blk_t *
virtio_blk_disk_init(const device_t *info, int id, int bios)
{
    virtio_blk_t *dev = calloc(1, sizeof(virtio_blk_t));

    dev->elem      = calloc(1, sizeof(virtio_elem_t));
    dev->hdd_id    = id;
    dev->channel   = hdd[id].virtio_channel;
    dev->read_only = hdd[id].wp;
    dev->sectors   = (uint64_t) hdd_image_get_last_sector(id) + 1;

    snprintf(dev->serial, sizeof(dev->serial), "86BOX-VIRTIO-BLK-%d", dev->channel);

    dev->vdev.name          = info->name;
    dev->vdev.type          = VIRTIO_ID_BLOCK;
    dev->vdev.legacy        = 1;
    dev->vdev.class_code    = 0x010000; /* SCSI storage controller, as customary */
    dev->vdev.host_features = VIRTIO_BIT(VIRTIO_BLK_F_SIZE_MAX) | VIRTIO_BIT(VIRTIO_BLK_F_SEG_MAX) |
                              VIRTIO_BIT(VIRTIO_BLK_F_GEOMETRY) | VIRTIO_BIT(VIRTIO_BLK_F_BLK_SIZE) |
                              VIRTIO_BIT(VIRTIO_BLK_F_FLUSH) | VIRTIO_BIT(VIRTIO_F_ANY_LAYOUT);
    if (dev->read_only)
        dev->vdev.host_features |= VIRTIO_BIT(VIRTIO_BLK_F_RO);
    else
        dev->vdev.host_features |= VIRTIO_BIT(VIRTIO_BLK_F_DISCARD) | VIRTIO_BIT(VIRTIO_BLK_F_WRITE_ZEROES);
    dev->vdev.config        = dev->config;
    dev->vdev.config_len    = CFG_LEN;
    dev->vdev.ops           = &virtio_blk_ops;
    dev->vdev.priv          = dev;

    virtio_add_queue(&dev->vdev, 0, VIRTIO_BLK_QUEUE_SIZE);
    virtio_blk_update_config(dev);
    virtio_pci_set_rom(&dev->vdev, VIRTIO_BLK_ROM_PATH, bios);
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    return dev;
}

static void *
virtio_blk_init(const device_t *info)
{
    virtio_blk_ctrl_t *ctrl = calloc(1, sizeof(virtio_blk_ctrl_t));
    const int          bios = device_get_config_int("bios");

    /* Channel order, so that PCI slots (and the boot ROMs' drive numbers)
       follow the channels. */
    for (int ch = 0; ch < HDD_VIRTIO_MAX; ch++) {
        for (int id = 0; id < HDD_NUM; id++) {
            if ((hdd[id].bus_type != HDD_BUS_VIRTIO) || (hdd[id].virtio_channel != ch) ||
                (hdd[id].fn[0] == '\0'))
                continue;

            if (!hdd_image_load(id)) {
                warning("VirtIO block: could not open \"%s\"\n", hdd[id].fn);
                break;
            }

            ctrl->disks[ctrl->count++] = virtio_blk_disk_init(info, id, bios);
            break;
        }
    }

    if (ctrl->count == 0)
        virtio_blk_log("VirtIO-blk: no hard disks on bus VirtIO\n");

    ui_sb_update_icon(SB_HDD | HDD_SB_VIRTIO, 0);
    ui_sb_update_icon_write(SB_HDD | HDD_SB_VIRTIO, 0);

    return ctrl;
}

static void
virtio_blk_close(void *priv)
{
    virtio_blk_ctrl_t *ctrl = (virtio_blk_ctrl_t *) priv;

    for (int i = 0; i < ctrl->count; i++) {
        virtio_blk_t *dev = ctrl->disks[i];

        virtio_pci_close(&dev->vdev);
        hdd_image_close(dev->hdd_id);
        free(dev->elem);
        free(dev);
    }

    free(ctrl);
}

static void
virtio_blk_reset(void *priv)
{
    virtio_blk_ctrl_t *ctrl = (virtio_blk_ctrl_t *) priv;

    for (int i = 0; i < ctrl->count; i++)
        virtio_pci_reset(&ctrl->disks[i]->vdev);
}

// clang-format off
static const device_config_t virtio_blk_config[] = {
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
