/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO SCSI host adapter (VirtIO 1.2, section 5.6).
 *
 *          The adapter owns one 86Box SCSI bus, so the hard disks, CD-ROM
 *          drives, removable disks and tapes configured on it appear to
 *          the guest as targets 0-15 on channel 0. Queue 0 is the control
 *          queue, queue 1 the event queue (buffers are held, no events are
 *          sent: no hotplug features), queue 2 the single request queue.
 *          Commands complete synchronously with autosense.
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
#include <86box/scsi.h>
#include <86box/scsi_device.h>
#include <86box/plat_unused.h>
#include <86box/virtio.h>

#define VIRTIO_SCSI_CTRLQ   0
#define VIRTIO_SCSI_EVENTQ  1
#define VIRTIO_SCSI_REQQ    2
#define VIRTIO_SCSI_QSIZE   128

#define VIRTIO_SCSI_CDB_DEFAULT_SIZE   32
#define VIRTIO_SCSI_SENSE_DEFAULT_SIZE 96
#define VIRTIO_SCSI_SENSE_MAX          252

/* Response codes. */
#define VIRTIO_SCSI_S_OK                0
#define VIRTIO_SCSI_S_OVERRUN           1
#define VIRTIO_SCSI_S_BAD_TARGET        3
#define VIRTIO_SCSI_S_FAILURE           9
#define VIRTIO_SCSI_S_FUNCTION_COMPLETE 0
#define VIRTIO_SCSI_S_FUNCTION_REJECTED 11

/* Control queue request types. */
#define VIRTIO_SCSI_T_TMF          0
#define VIRTIO_SCSI_T_AN_QUERY     1
#define VIRTIO_SCSI_T_AN_SUBSCRIBE 2

#define VIRTIO_SCSI_T_TMF_ABORT_TASK         0
#define VIRTIO_SCSI_T_TMF_LOGICAL_UNIT_RESET 5
#define VIRTIO_SCSI_T_TMF_I_T_NEXUS_RESET    7

/* Configuration layout. */
#define CFG_NUM_QUEUES   0
#define CFG_SEG_MAX      4
#define CFG_MAX_SECTORS  8
#define CFG_CMD_PER_LUN  12
#define CFG_EVENT_INFO   16
#define CFG_SENSE_SIZE   20
#define CFG_CDB_SIZE     24
#define CFG_MAX_CHANNEL  28
#define CFG_MAX_TARGET   30
#define CFG_MAX_LUN      32
#define CFG_LEN          36

typedef struct virtio_scsi_t {
    virtio_dev_t   vdev;
    uint8_t        config[CFG_LEN];
    uint8_t        bus;
    uint32_t       sense_size;
    uint32_t       cdb_size;
    virtio_elem_t *elem;
} virtio_scsi_t;

#ifdef ENABLE_VIRTIO_SCSI_LOG
int virtio_scsi_do_log = ENABLE_VIRTIO_SCSI_LOG;

static void
virtio_scsi_log(const char *fmt, ...)
{
    va_list ap;

    if (virtio_scsi_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define virtio_scsi_log(fmt, ...)
#endif

/* Decode the single-level LUN structure: 1, target, 0x40 | lun >> 8, lun. */
static int
virtio_scsi_decode_lun(const uint8_t *lun, uint8_t *target, uint8_t *l)
{
    if (lun[0] != 1)
        return 0;

    *target = lun[1];
    *l      = lun[3]; /* only flat LUNs 0-255 */

    return ((lun[2] & 0xc0) == 0x40) || ((lun[2] == 0) && (lun[3] == 0));
}

static void
virtio_scsi_cmd(virtio_scsi_t *dev)
{
    virtio_elem_t *e         = dev->elem;
    uint32_t       req_len   = 19 + dev->cdb_size;
    uint32_t       resp_len  = 12 + dev->sense_size;
    uint8_t        req[19 + 256];
    uint8_t        resp[12 + VIRTIO_SCSI_SENSE_MAX] = { 0 };
    uint8_t        cdb[16]                          = { 0 };
    uint8_t        target;
    uint8_t        lun;
    uint32_t       out_data;
    uint32_t       in_data;
    uint32_t       residual = 0;
    uint32_t       sense_len = 0;
    uint32_t       written;
    scsi_device_t *sd;

    if ((e->out_len < req_len) || (e->in_len < resp_len)) {
        virtio_queue_push(&dev->vdev, VIRTIO_SCSI_REQQ, e, 0);
        return;
    }

    virtio_elem_read(e, 0, req, req_len);
    memcpy(cdb, &req[19], (dev->cdb_size < 16) ? dev->cdb_size : 16);

    out_data = e->out_len - req_len;
    in_data  = e->in_len - resp_len;
    written  = resp_len;

    if (!virtio_scsi_decode_lun(req, &target, &lun) || (target >= SCSI_ID_MAX) ||
        !scsi_device_present(&scsi_devices[dev->bus][target])) {
        resp[11] = VIRTIO_SCSI_S_BAD_TARGET;
        residual = out_data + in_data;
        goto done;
    }

    sd = &scsi_devices[dev->bus][target];

    if (out_data && in_data) {
        /* Bidirectional commands are not supported by the 86Box targets. */
        resp[11] = VIRTIO_SCSI_S_FAILURE;
        residual = out_data + in_data;
        goto done;
    }

    scsi_device_identify(sd, lun);

    sd->buffer_length = (int32_t) (in_data ? in_data : out_data);
    scsi_device_command_phase0(sd, cdb);

    virtio_scsi_log("VirtIO-SCSI: %02i:%i CDB %02X, phase %02X, len %i (in %u out %u)\n",
                    target, lun, cdb[0], sd->phase, sd->buffer_length, in_data, out_data);

    if (sd->phase != SCSI_PHASE_STATUS) {
        uint32_t len = (sd->buffer_length > 0) ? (uint32_t) sd->buffer_length : 0;

        if (sd->phase == SCSI_PHASE_DATA_IN) {
            if (len > in_data) {
                resp[11] = VIRTIO_SCSI_S_OVERRUN;
                len      = in_data;
            }
            virtio_elem_write(e, resp_len, sd->sc->temp_buffer, len);
            written += len;
            residual = in_data - len;
        } else if (sd->phase == SCSI_PHASE_DATA_OUT) {
            if (len > out_data) {
                resp[11] = VIRTIO_SCSI_S_OVERRUN;
                memset(sd->sc->temp_buffer, 0x00, len);
                len = out_data;
            }
            virtio_elem_read(e, req_len, sd->sc->temp_buffer, len);
            residual = out_data - len;
        }

        scsi_device_command_phase1(sd);
    } else
        residual = in_data + out_data;

    resp[10] = sd->status;

    if (sd->status == SCSI_STATUS_CHECK_CONDITION) {
        uint8_t sense[VIRTIO_SCSI_SENSE_MAX] = { 0 };

        sense_len = (dev->sense_size < 18) ? dev->sense_size : 18;
        scsi_device_request_sense(sd, sense, (uint8_t) sense_len);
        memcpy(&resp[12], sense, sense_len);
    }

done:
    resp[0] = sense_len & 0xff;
    resp[4] = residual & 0xff;
    resp[5] = (residual >> 8) & 0xff;
    resp[6] = (residual >> 16) & 0xff;
    resp[7] = (residual >> 24) & 0xff;

    virtio_elem_write(e, 0, resp, resp_len);
    virtio_queue_push(&dev->vdev, VIRTIO_SCSI_REQQ, e, written);
}

static void
virtio_scsi_ctrl(virtio_scsi_t *dev)
{
    virtio_elem_t *e = dev->elem;
    uint8_t        req[24] = { 0 };
    uint32_t       type;
    uint32_t       written = 0;

    virtio_elem_read(e, 0, req, (e->out_len < 24) ? e->out_len : 24);
    type = req[0] | (req[1] << 8) | (req[2] << 16) | ((uint32_t) req[3] << 24);

    if (type == VIRTIO_SCSI_T_TMF) {
        uint32_t subtype = req[4] | (req[5] << 8) | (req[6] << 16) | ((uint32_t) req[7] << 24);
        uint8_t  response = VIRTIO_SCSI_S_FUNCTION_COMPLETE;
        uint8_t  target;
        uint8_t  lun;

        /* Commands complete synchronously, so aborts find nothing; the
           resets reset the addressed target. */
        if (virtio_scsi_decode_lun(&req[8], &target, &lun) && (target < SCSI_ID_MAX) &&
            ((subtype == VIRTIO_SCSI_T_TMF_LOGICAL_UNIT_RESET) || (subtype == VIRTIO_SCSI_T_TMF_I_T_NEXUS_RESET)))
            scsi_device_reset(&scsi_devices[dev->bus][target]);

        written = virtio_elem_write(e, 0, &response, 1);
    } else if ((type == VIRTIO_SCSI_T_AN_QUERY) || (type == VIRTIO_SCSI_T_AN_SUBSCRIBE)) {
        uint8_t resp[5] = { 0, 0, 0, 0, VIRTIO_SCSI_S_OK };

        written = virtio_elem_write(e, 0, resp, 5);
    } else {
        uint8_t response = VIRTIO_SCSI_S_FUNCTION_REJECTED;

        written = virtio_elem_write(e, 0, &response, 1);
    }

    virtio_queue_push(&dev->vdev, VIRTIO_SCSI_CTRLQ, e, written);
}

static void
virtio_scsi_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_scsi_t *dev  = (virtio_scsi_t *) vdev->priv;
    int            done = 0;

    if (q == VIRTIO_SCSI_EVENTQ)
        return; /* keep the buffers, no events to report */

    while (virtio_queue_pop(vdev, q, dev->elem)) {
        if (q == VIRTIO_SCSI_CTRLQ)
            virtio_scsi_ctrl(dev);
        else
            virtio_scsi_cmd(dev);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, q);
}

static void
virtio_scsi_update_config(virtio_scsi_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;

    memset(dev->config, 0x00, sizeof(dev->config));
    virtio_config_set32(vdev, CFG_NUM_QUEUES, 1);
    virtio_config_set32(vdev, CFG_SEG_MAX, VIRTIO_SCSI_QSIZE - 2);
    virtio_config_set32(vdev, CFG_MAX_SECTORS, 0xffff);
    virtio_config_set32(vdev, CFG_CMD_PER_LUN, 1);
    virtio_config_set32(vdev, CFG_EVENT_INFO, 16);
    virtio_config_set32(vdev, CFG_SENSE_SIZE, dev->sense_size);
    virtio_config_set32(vdev, CFG_CDB_SIZE, dev->cdb_size);
    virtio_config_set16(vdev, CFG_MAX_CHANNEL, 0);
    virtio_config_set16(vdev, CFG_MAX_TARGET, SCSI_ID_MAX - 1);
    virtio_config_set32(vdev, CFG_MAX_LUN, 7);
}

static void
virtio_scsi_config_write(virtio_dev_t *vdev, UNUSED(uint32_t off), UNUSED(int len))
{
    virtio_scsi_t *dev   = (virtio_scsi_t *) vdev->priv;
    uint32_t       sense = virtio_config_get32(vdev, CFG_SENSE_SIZE);
    uint32_t       cdb   = virtio_config_get32(vdev, CFG_CDB_SIZE);

    /* Only sense_size and cdb_size are writable. */
    if ((sense >= 18) && (sense <= VIRTIO_SCSI_SENSE_MAX))
        dev->sense_size = sense;
    if ((cdb >= 6) && (cdb <= 255))
        dev->cdb_size = cdb;

    virtio_scsi_update_config(dev);
}

static void
virtio_scsi_reset_cb(virtio_dev_t *vdev)
{
    virtio_scsi_t *dev = (virtio_scsi_t *) vdev->priv;

    dev->sense_size = VIRTIO_SCSI_SENSE_DEFAULT_SIZE;
    dev->cdb_size   = VIRTIO_SCSI_CDB_DEFAULT_SIZE;
    virtio_scsi_update_config(dev);

    for (int i = 0; i < SCSI_ID_MAX; i++)
        scsi_device_reset(&scsi_devices[dev->bus][i]);
}

static const virtio_ops_t virtio_scsi_ops = {
    .queue_notify   = virtio_scsi_queue_notify,
    .reset          = virtio_scsi_reset_cb,
    .config_read    = NULL,
    .config_write   = virtio_scsi_config_write,
    .status_changed = NULL
};

static void *
virtio_scsi_init(const device_t *info)
{
    virtio_scsi_t *dev = calloc(1, sizeof(virtio_scsi_t));

    dev->elem = calloc(1, sizeof(virtio_elem_t));
    dev->bus  = scsi_get_bus();

    dev->sense_size = VIRTIO_SCSI_SENSE_DEFAULT_SIZE;
    dev->cdb_size   = VIRTIO_SCSI_CDB_DEFAULT_SIZE;

    dev->vdev.name          = info->name;
    dev->vdev.type          = VIRTIO_ID_SCSI;
    dev->vdev.legacy        = 1;
    dev->vdev.class_code    = 0x010000; /* SCSI storage controller */
    dev->vdev.host_features = VIRTIO_BIT(VIRTIO_F_ANY_LAYOUT);
    dev->vdev.config        = dev->config;
    dev->vdev.config_len    = CFG_LEN;
    dev->vdev.ops           = &virtio_scsi_ops;
    dev->vdev.priv          = dev;

    virtio_add_queue(&dev->vdev, VIRTIO_SCSI_CTRLQ, VIRTIO_SCSI_QSIZE);
    virtio_add_queue(&dev->vdev, VIRTIO_SCSI_EVENTQ, VIRTIO_SCSI_QSIZE);
    virtio_add_queue(&dev->vdev, VIRTIO_SCSI_REQQ, VIRTIO_SCSI_QSIZE);

    virtio_scsi_update_config(dev);
    virtio_pci_set_rom(&dev->vdev, virtio_scsi_rom, virtio_scsi_rom_size, device_get_config_int("bios"));
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    scsi_bus_set_speed(dev->bus, 320000000.0);

    return dev;
}

static void
virtio_scsi_close(void *priv)
{
    virtio_scsi_t *dev = (virtio_scsi_t *) priv;

    virtio_pci_close(&dev->vdev);
    free(dev->elem);
    free(dev);
}

static void
virtio_scsi_reset(void *priv)
{
    virtio_scsi_t *dev = (virtio_scsi_t *) priv;

    virtio_pci_reset(&dev->vdev);
}

// clang-format off
static const device_config_t virtio_scsi_config[] = {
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

const device_t virtio_scsi_device = {
    .name          = "VirtIO SCSI",
    .internal_name = "virtio_scsi",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = virtio_scsi_init,
    .close         = virtio_scsi_close,
    .reset         = virtio_scsi_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = virtio_scsi_config
};
