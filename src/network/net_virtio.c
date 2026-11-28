/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO network device (VirtIO 1.2, section 5.1).
 *
 *          Queue 0 receives, queue 1 transmits. Offered features: MAC,
 *          STATUS (link state), and the transport's VERSION_1 and
 *          INDIRECT_DESC. No offloads and no mergeable receive buffers,
 *          so each receive buffer must hold the header and a full frame:
 *          the header is 10 bytes with the legacy interface and 12 bytes
 *          (num_buffers = 1) with VERSION_1.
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
#include <86box/timer.h>
#include <86box/io.h>
#include <86box/mem.h>
#include <86box/pci.h>
#include <86box/random.h>
#include <86box/device.h>
#include <86box/thread.h>
#include <86box/network.h>
#include <86box/virtio.h>

#define VIRTIO_NET_F_CSUM       0
#define VIRTIO_NET_F_GUEST_CSUM 1
#define VIRTIO_NET_F_MTU        3
#define VIRTIO_NET_F_MAC        5
#define VIRTIO_NET_F_MRG_RXBUF  15
#define VIRTIO_NET_F_STATUS     16

#define VIRTIO_NET_S_LINK_UP    1

#define VIRTIO_NET_RXQ          0
#define VIRTIO_NET_TXQ          1
#define VIRTIO_NET_QUEUE_SIZE   256

#define VIRTIO_NET_CFG_MAC      0
#define VIRTIO_NET_CFG_STATUS   6
#define VIRTIO_NET_CFG_PAIRS    8
#define VIRTIO_NET_CFG_MTU      10
#define VIRTIO_NET_CFG_LEN      12

#define VIRTIO_NET_MTU          1500
#define VIRTIO_NET_MAX_FRAME    (VIRTIO_NET_MTU + 18)

typedef struct virtio_net_t {
    virtio_dev_t   vdev;
    netcard_t     *nic;
    uint8_t        mac[6];
    uint8_t        config[VIRTIO_NET_CFG_LEN];
    uint8_t        link_up;
    virtio_elem_t *elem;
    uint8_t        frame[65536];
} virtio_net_t;

#ifdef ENABLE_VIRTIO_NET_LOG
int virtio_net_do_log = ENABLE_VIRTIO_NET_LOG;

static void
virtio_net_log(const char *fmt, ...)
{
    va_list ap;

    if (virtio_net_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define virtio_net_log(fmt, ...)
#endif

static uint32_t
virtio_net_hdr_len(const virtio_net_t *dev)
{
    if (virtio_is_modern(&dev->vdev) || virtio_has_feature(&dev->vdev, VIRTIO_NET_F_MRG_RXBUF))
        return 12;

    return 10;
}

static void
virtio_net_update_config(virtio_net_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;

    memcpy(&dev->config[VIRTIO_NET_CFG_MAC], dev->mac, 6);
    virtio_config_set16(vdev, VIRTIO_NET_CFG_STATUS, dev->link_up ? VIRTIO_NET_S_LINK_UP : 0);
    virtio_config_set16(vdev, VIRTIO_NET_CFG_PAIRS, 1);
    virtio_config_set16(vdev, VIRTIO_NET_CFG_MTU, VIRTIO_NET_MTU);
}

static void
virtio_net_tx(virtio_net_t *dev)
{
    virtio_dev_t *vdev    = &dev->vdev;
    uint32_t      hdr_len = virtio_net_hdr_len(dev);
    int           done    = 0;

    while (virtio_queue_pop(vdev, VIRTIO_NET_TXQ, dev->elem)) {
        uint32_t len = dev->elem->out_len;

        if (len > hdr_len) {
            len -= hdr_len;
            if (len > sizeof(dev->frame))
                len = sizeof(dev->frame);
            virtio_elem_read(dev->elem, hdr_len, dev->frame, len);
            if (dev->link_up)
                network_tx(dev->nic, dev->frame, (int) len);
        }

        virtio_queue_push(vdev, VIRTIO_NET_TXQ, dev->elem, 0);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, VIRTIO_NET_TXQ);
}

static int
virtio_net_accept(const virtio_net_t *dev, const uint8_t *buf)
{
    /* Unicast to us, or any broadcast / multicast (no CTRL_RX filtering). */
    if (buf[0] & 0x01)
        return 1;

    return !memcmp(buf, dev->mac, 6) || (net_cards_conf[dev->nic->card_num].promisc_mode);
}

static int
virtio_net_rx(void *priv, uint8_t *buf, int len)
{
    virtio_net_t *dev     = (virtio_net_t *) priv;
    virtio_dev_t *vdev    = &dev->vdev;
    uint32_t      hdr_len = virtio_net_hdr_len(dev);
    uint8_t       hdr[12] = { 0 };

    /* Drop when the driver is not up rather than stall the backend. */
    if (!(vdev->status & VIRTIO_STATUS_DRIVER_OK) || !virtio_queue_ready(vdev, VIRTIO_NET_RXQ) || !dev->link_up)
        return 1;

    if ((len < 14) || !virtio_net_accept(dev, buf))
        return 1;

    /* No buffer yet: keep the frame queued and retry later. */
    if (!virtio_queue_pop(vdev, VIRTIO_NET_RXQ, dev->elem))
        return 0;

    if (dev->elem->in_len < (hdr_len + (uint32_t) len)) {
        virtio_net_log("VirtIO-net: receive buffer too small (%u < %u)\n",
                       dev->elem->in_len, hdr_len + len);
        /* Truncate rather than wedge the queue. */
        if (dev->elem->in_len <= hdr_len) {
            virtio_queue_complete(vdev, VIRTIO_NET_RXQ, dev->elem, 0);
            return 1;
        }
        len = (int) (dev->elem->in_len - hdr_len);
    }

    /* flags = 0, gso_type = VIRTIO_NET_HDR_GSO_NONE, num_buffers = 1. */
    hdr[10] = 1;
    virtio_elem_write(dev->elem, 0, hdr, hdr_len);
    virtio_elem_write(dev->elem, hdr_len, buf, (uint32_t) len);
    virtio_queue_complete(vdev, VIRTIO_NET_RXQ, dev->elem, hdr_len + (uint32_t) len);

    return 1;
}

static int
virtio_net_set_link_state(void *priv, uint32_t link_state)
{
    virtio_net_t *dev = (virtio_net_t *) priv;
    uint8_t       up  = !(link_state & (NET_LINK_DOWN | NET_LINK_TEMP_DOWN));

    if (up != dev->link_up) {
        dev->link_up = up;
        virtio_net_update_config(dev);
        virtio_config_changed(&dev->vdev);
    }

    return 0;
}

static void
virtio_net_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_net_t *dev = (virtio_net_t *) vdev->priv;

    /* New receive buffers need no action: the network timer retries. */
    if (q == VIRTIO_NET_TXQ)
        virtio_net_tx(dev);
}

static void
virtio_net_reset_cb(virtio_dev_t *vdev)
{
    virtio_net_update_config((virtio_net_t *) vdev->priv);
}

static void
virtio_net_config_write(virtio_dev_t *vdev, uint32_t off, int len)
{
    virtio_net_t *dev = (virtio_net_t *) vdev->priv;

    /* The legacy interface lets the driver set the MAC through the
       configuration space. */
    if (off < 6) {
        memcpy(dev->mac, &dev->config[VIRTIO_NET_CFG_MAC], 6);
        (void) len;
    }

    virtio_net_update_config(dev);
}

static const virtio_ops_t virtio_net_ops = {
    .queue_notify   = virtio_net_queue_notify,
    .reset          = virtio_net_reset_cb,
    .config_read    = NULL,
    .config_write   = virtio_net_config_write,
    .status_changed = NULL
};

static void *
virtio_net_init(const device_t *info)
{
    virtio_net_t *dev = calloc(1, sizeof(virtio_net_t));
    uint32_t      mac;

    dev->elem = calloc(1, sizeof(virtio_elem_t));

    /* 52:54:00 is the customary locally administered VirtIO prefix. */
    dev->mac[0] = 0x52;
    dev->mac[1] = 0x54;
    dev->mac[2] = 0x00;

    mac = device_get_config_mac("mac", -1);
    if (mac & 0xff000000) {
        dev->mac[3] = random_generate();
        dev->mac[4] = random_generate();
        dev->mac[5] = random_generate();
        mac         = (dev->mac[3] << 16) | (dev->mac[4] << 8) | dev->mac[5];
        device_set_config_mac("mac", mac);
    } else {
        dev->mac[3] = (mac >> 16) & 0xff;
        dev->mac[4] = (mac >> 8) & 0xff;
        dev->mac[5] = mac & 0xff;
    }

    dev->link_up = 1;

    dev->vdev.name          = info->name;
    dev->vdev.type          = VIRTIO_ID_NET;
    dev->vdev.legacy        = 1;
    dev->vdev.class_code    = 0x020000; /* Ethernet controller */
    dev->vdev.host_features = VIRTIO_BIT(VIRTIO_NET_F_MAC) | VIRTIO_BIT(VIRTIO_NET_F_STATUS) |
                              VIRTIO_BIT(VIRTIO_NET_F_MTU) | VIRTIO_BIT(VIRTIO_F_ANY_LAYOUT);
    dev->vdev.config        = dev->config;
    dev->vdev.config_len    = VIRTIO_NET_CFG_LEN;
    dev->vdev.ops           = &virtio_net_ops;
    dev->vdev.priv          = dev;

    virtio_add_queue(&dev->vdev, VIRTIO_NET_RXQ, VIRTIO_NET_QUEUE_SIZE);
    virtio_add_queue(&dev->vdev, VIRTIO_NET_TXQ, VIRTIO_NET_QUEUE_SIZE);

    virtio_net_update_config(dev);
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    dev->nic              = network_attach(dev, dev->mac, virtio_net_rx, virtio_net_set_link_state);
    dev->nic->byte_period = NET_PERIOD_100M / 10.0;

    return dev;
}

static void
virtio_net_close(void *priv)
{
    virtio_net_t *dev = (virtio_net_t *) priv;

    netcard_close(dev->nic);
    virtio_pci_close(&dev->vdev);
    free(dev->elem);
    free(dev);
}

static void
virtio_net_reset(void *priv)
{
    virtio_net_t *dev = (virtio_net_t *) priv;

    virtio_pci_reset(&dev->vdev);
}

// clang-format off
static const device_config_t virtio_net_config[] = {
    {
        .name           = "mac",
        .description    = "MAC Address",
        .type           = CONFIG_MAC,
        .default_string = NULL,
        .default_int    = -1,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = { { 0 } },
        .bios           = { { 0 } }
    },
    { .name = "", .description = "", .type = CONFIG_END }
};
// clang-format on

const device_t virtio_net_device = {
    .name          = "VirtIO Network",
    .internal_name = "virtio_net",
    .flags         = DEVICE_PCI,
    .local         = 0,
    .init          = virtio_net_init,
    .close         = virtio_net_close,
    .reset         = virtio_net_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = virtio_net_config
};
