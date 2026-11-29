/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO PCI transport and split virtqueues, shared by all the
 *          VirtIO devices.
 *
 *          References: OASIS "Virtual I/O Device (VIRTIO) Version 1.2",
 *          section 2 (basic facilities), 4.1 (PCI transport, including
 *          4.1.4.10 / 4.1.5 for the legacy interface).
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
#include <86box/dma.h>
#include <86box/pci.h>
#include <86box/device.h>
#include <86box/rom.h>
#include <86box/chipset.h>
#include <86box/plat_unused.h>
#include <86box/virtio.h>

#ifdef ENABLE_VIRTIO_LOG
int virtio_do_log = ENABLE_VIRTIO_LOG;

static void
virtio_log(const char *fmt, ...)
{
    va_list ap;

    if (virtio_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define virtio_log(fmt, ...)
#endif

/* Capability layout in configuration space. */
#define CAP_COMMON  0x40
#define CAP_ISR     0x50
#define CAP_DEVICE  0x60
#define CAP_NOTIFY  0x70 /* 20 bytes */
#define CAP_PCICFG  0x84 /* 20 bytes */
#define CAP_PCICFG_DATA (CAP_PCICFG + 16)
#define CAP_MSIX    0x98 /* 12 bytes, when offered */

/* ---------------------------------------------------------------------------
 * Interrupts.
 * ------------------------------------------------------------------------- */

/* MSI-X: enabled and function mask, in the message control's high byte. */
static int
msix_active(const virtio_dev_t *vdev)
{
    return vdev->msix_vectors && (vdev->conf[CAP_MSIX + 3] & 0x80);
}

static void
msix_send(virtio_dev_t *vdev, uint16_t vector)
{
    const uint32_t *e;

    if (vector >= vdev->msix_vectors)
        return; /* VIRTIO_MSI_NO_VECTOR: no interrupt at all */

    e = vdev->msix_table[vector];
    if ((vdev->conf[CAP_MSIX + 3] & 0x40) || (e[3] & 1)) {
        vdev->msix_pba |= 1u << vector; /* masked: pending */
        return;
    }

    vdev->msix_pba &= ~(1u << vector);
    apic_msi_deliver(e[0], e[2]);
}

/* Deliver what became pending while masked and is unmasked now. */
static void
msix_unmasked(virtio_dev_t *vdev)
{
    for (uint16_t v = 0; v < vdev->msix_vectors; v++) {
        if (vdev->msix_pba & (1u << v))
            msix_send(vdev, v);
    }
}

static void
virtio_update_irq(virtio_dev_t *vdev)
{
    int masked = !!(vdev->conf[PCI_REG_COMMAND_H] & PCI_COMMAND_H_INT_DIS) || msix_active(vdev);

    if (vdev->isr && !masked)
        pci_set_irq(vdev->pci_slot, PCI_INTA, &vdev->irq_state);
    else
        pci_clear_irq(vdev->pci_slot, PCI_INTA, &vdev->irq_state);
}

static uint8_t
virtio_isr_read(virtio_dev_t *vdev)
{
    uint8_t ret = vdev->isr;

    vdev->isr = 0;
    virtio_update_irq(vdev);

    return ret;
}

void
virtio_config_changed(virtio_dev_t *vdev)
{
    vdev->config_generation++;
    if (vdev->status & VIRTIO_STATUS_DRIVER_OK) {
        vdev->isr |= VIRTIO_ISR_CONFIG;
        if (msix_active(vdev))
            msix_send(vdev, vdev->config_msix_vector);
        else
            virtio_update_irq(vdev);
    }
}

void
virtio_set_needs_reset(virtio_dev_t *vdev)
{
    vdev->status |= VIRTIO_STATUS_DEVICE_NEEDS_RESET;
    virtio_config_changed(vdev);
}

/* ---------------------------------------------------------------------------
 * Device reset and features.
 * ------------------------------------------------------------------------- */

static void
virtio_device_reset(virtio_dev_t *vdev)
{
    vdev->status         = 0;
    vdev->isr            = 0;
    vdev->guest_features = 0;
    vdev->dev_feat_sel   = 0;
    vdev->drv_feat_sel   = 0;
    vdev->queue_sel      = 0;
    vdev->config_msix_vector = VIRTIO_MSI_NO_VECTOR;
    vdev->msix_pba       = 0;

    for (int i = 0; i < VIRTIO_QUEUE_MAX; i++) {
        virtio_queue_t *vq = &vdev->queues[i];

        vq->size           = vq->max_size;
        vq->enabled        = 0;
        vq->msix_vector    = VIRTIO_MSI_NO_VECTOR;
        vq->desc           = 0;
        vq->avail          = 0;
        vq->used           = 0;
        vq->last_avail_idx = 0;
        vq->used_idx       = 0;
        vq->signalled_used_valid = 0;
    }

    virtio_update_irq(vdev);

    if (vdev->ops && vdev->ops->reset)
        vdev->ops->reset(vdev);
}

int
virtio_has_feature(const virtio_dev_t *vdev, int bit)
{
    return !!(vdev->guest_features & VIRTIO_BIT(bit));
}

int
virtio_is_modern(const virtio_dev_t *vdev)
{
    return virtio_has_feature(vdev, VIRTIO_F_VERSION_1);
}

static void
virtio_set_status(virtio_dev_t *vdev, uint8_t val)
{
    uint8_t old = vdev->status;

    if (val == 0) {
        virtio_log("VirtIO %s: reset\n", vdev->name);
        virtio_device_reset(vdev);
        return;
    }

    /* FEATURES_OK is refused if the driver accepted something not offered. */
    if ((val & VIRTIO_STATUS_FEATURES_OK) && (vdev->guest_features & ~vdev->host_features))
        val &= ~VIRTIO_STATUS_FEATURES_OK;

    vdev->status = val;
    virtio_log("VirtIO %s: status %02X\n", vdev->name, val);

    if (vdev->ops && vdev->ops->status_changed)
        vdev->ops->status_changed(vdev, old);
}

/* ---------------------------------------------------------------------------
 * Virtqueues.
 * ------------------------------------------------------------------------- */

void
virtio_add_queue(virtio_dev_t *vdev, int q, uint16_t max_size)
{
    if (q >= VIRTIO_QUEUE_MAX)
        fatal("VirtIO %s: queue %i out of range\n", vdev->name, q);

    vdev->queues[q].max_size    = max_size;
    vdev->queues[q].size        = max_size;
    vdev->queues[q].msix_vector = VIRTIO_MSI_NO_VECTOR;
    if ((q + 1) > vdev->num_queues)
        vdev->num_queues = q + 1;
}

int
virtio_queue_ready(virtio_dev_t *vdev, int q)
{
    const virtio_queue_t *vq;

    if ((q < 0) || (q >= vdev->num_queues))
        return 0;

    vq = &vdev->queues[q];

    return vq->max_size && vq->enabled && vq->size && vq->desc && vq->avail && vq->used &&
           !(vdev->status & VIRTIO_STATUS_DEVICE_NEEDS_RESET);
}

static uint16_t
vq_avail_idx(const virtio_queue_t *vq)
{
    return mem_readw_phys((uint32_t) vq->avail + 2);
}

static uint16_t
vq_avail_flags(const virtio_queue_t *vq)
{
    return mem_readw_phys((uint32_t) vq->avail);
}

/* VIRTIO_F_RING_EVENT_IDX (2.7.10): the driver's used_event follows the
   available ring, the device's avail_event follows the used ring. */
static uint16_t
vq_used_event(const virtio_queue_t *vq)
{
    return mem_readw_phys((uint32_t) vq->avail + 4 + 2 * vq->size);
}

/* Ask for a notification as soon as anything past what was popped is made
   available: every request is wanted at once. */
static void
vq_set_avail_event(virtio_dev_t *vdev, const virtio_queue_t *vq)
{
    if (virtio_has_feature(vdev, VIRTIO_F_RING_EVENT_IDX))
        mem_writew_phys((uint32_t) vq->used + 4 + 8 * vq->size, vq->last_avail_idx);
}

/* vring_need_event() of the specification. */
static int
vq_need_event(uint16_t event_idx, uint16_t new_idx, uint16_t old_idx)
{
    return (uint16_t) (new_idx - event_idx - 1) < (uint16_t) (new_idx - old_idx);
}

int
virtio_queue_pending(virtio_dev_t *vdev, int q)
{
    const virtio_queue_t *vq;

    if (!virtio_queue_ready(vdev, q))
        return 0;

    vq = &vdev->queues[q];

    return (uint16_t) (vq_avail_idx(vq) - vq->last_avail_idx);
}

static int
vq_add_sg(virtio_elem_t *elem, uint32_t addr, uint32_t len, int write)
{
    if (len == 0)
        return 1;

    if (write) {
        if (elem->in_num >= VIRTIO_SG_MAX)
            return 0;
        elem->in[elem->in_num].addr = addr;
        elem->in[elem->in_num].len  = len;
        elem->in_num++;
        elem->in_len += len;
    } else {
        if (elem->out_num >= VIRTIO_SG_MAX)
            return 0;
        elem->out[elem->out_num].addr = addr;
        elem->out[elem->out_num].len  = len;
        elem->out_num++;
        elem->out_len += len;
    }

    return 1;
}

typedef struct vring_desc_t {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vring_desc_t;

static void
vq_read_desc(uint32_t table, uint16_t i, vring_desc_t *d)
{
    uint8_t raw[16];

    dma_bm_read(table + (i * 16), raw, 16, 4);
    d->addr  = (uint64_t) (raw[0] | (raw[1] << 8) | (raw[2] << 16) | ((uint32_t) raw[3] << 24)) |
               ((uint64_t) (raw[4] | (raw[5] << 8) | (raw[6] << 16) | ((uint32_t) raw[7] << 24)) << 32);
    d->len   = raw[8] | (raw[9] << 8) | (raw[10] << 16) | ((uint32_t) raw[11] << 24);
    d->flags = raw[12] | (raw[13] << 8);
    d->next  = raw[14] | (raw[15] << 8);
}

/* Walk a descriptor table starting at `i`; `max` bounds the chain length. */
static int
vq_walk(virtio_dev_t *vdev, virtio_elem_t *elem, uint32_t table, uint16_t i, uint32_t max, int allow_indirect)
{
    vring_desc_t d;
    uint32_t     count = 0;

    for (;;) {
        if ((i >= max) || (count++ >= max)) {
            virtio_log("VirtIO %s: malformed descriptor chain\n", vdev->name);
            return 0;
        }

        vq_read_desc(table, i, &d);

        if (d.flags & VRING_DESC_F_INDIRECT) {
            if (!allow_indirect || (d.flags & VRING_DESC_F_NEXT) || (d.len < 16) || (d.len & 15))
                return 0;
            if (!vq_walk(vdev, elem, (uint32_t) d.addr, 0, d.len / 16, 0))
                return 0;
        } else if (!vq_add_sg(elem, (uint32_t) d.addr, d.len, !!(d.flags & VRING_DESC_F_WRITE)))
            return 0;

        if (!(d.flags & VRING_DESC_F_NEXT))
            break;

        i = d.next;
    }

    return 1;
}

int
virtio_queue_pop(virtio_dev_t *vdev, int q, virtio_elem_t *elem)
{
    virtio_queue_t *vq;
    uint16_t        head;

    if (!virtio_queue_pending(vdev, q))
        return 0;

    vq = &vdev->queues[q];

    head = mem_readw_phys((uint32_t) vq->avail + 4 + 2 * (vq->last_avail_idx % vq->size));
    vq->last_avail_idx++;
    vq_set_avail_event(vdev, vq);

    elem->head    = head;
    elem->out_num = elem->in_num = 0;
    elem->out_len = elem->in_len = 0;

    if (!vq_walk(vdev, elem, (uint32_t) vq->desc, head, vq->size, 1)) {
        /* Hand the broken chain back unused rather than lose it. */
        virtio_queue_push(vdev, q, elem, 0);
        virtio_set_needs_reset(vdev);
        return 0;
    }

    return 1;
}

void
virtio_queue_unpop(virtio_dev_t *vdev, int q)
{
    vdev->queues[q].last_avail_idx--;
    vq_set_avail_event(vdev, &vdev->queues[q]);
}

void
virtio_queue_push(virtio_dev_t *vdev, int q, const virtio_elem_t *elem, uint32_t written)
{
    virtio_queue_push_head(vdev, q, elem->head, written);
}

void
virtio_queue_push_head(virtio_dev_t *vdev, int q, uint16_t head, uint32_t written)
{
    virtio_queue_t *vq = &vdev->queues[q];
    uint32_t        e;

    if (!vq->size)
        return;

    e = (uint32_t) vq->used + 4 + 8 * (vq->used_idx % vq->size);

    mem_writel_phys(e, head);
    mem_writel_phys(e + 4, written);
    vq->used_idx++;
    mem_writew_phys((uint32_t) vq->used + 2, vq->used_idx);
}

void
virtio_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_queue_t *vq = &vdev->queues[q];

    if (!virtio_queue_ready(vdev, q))
        return;

    if (virtio_has_feature(vdev, VIRTIO_F_RING_EVENT_IDX)) {
        /* The flags are ignored; interrupt only when used_idx passed the
           driver's used_event since the last interrupt. */
        uint16_t old   = vq->signalled_used;
        int      valid = vq->signalled_used_valid;

        vq->signalled_used       = vq->used_idx;
        vq->signalled_used_valid = 1;
        if (valid && !vq_need_event(vq_used_event(vq), vq->used_idx, old))
            return;
    } else if ((vq_avail_flags(vq) & VRING_AVAIL_F_NO_INTERRUPT) &&
               !(virtio_has_feature(vdev, VIRTIO_F_NOTIFY_ON_EMPTY) && !virtio_queue_pending(vdev, q)))
        return;

    if (msix_active(vdev)) {
        msix_send(vdev, vq->msix_vector);
        return;
    }

    vdev->isr |= VIRTIO_ISR_QUEUE;
    virtio_update_irq(vdev);
}

void
virtio_queue_complete(virtio_dev_t *vdev, int q, const virtio_elem_t *elem, uint32_t written)
{
    virtio_queue_push(vdev, q, elem, written);
    virtio_queue_notify(vdev, q);
}

static void
virtio_kick(virtio_dev_t *vdev, uint32_t q)
{
    if ((q < vdev->num_queues) && vdev->queues[q].max_size && vdev->ops && vdev->ops->queue_notify)
        vdev->ops->queue_notify(vdev, (int) q);
}

/* ---------------------------------------------------------------------------
 * Scatter/gather copies.
 * ------------------------------------------------------------------------- */

uint32_t
virtio_sg_read(const virtio_sg_t *sg, int num, uint32_t off, void *buf, uint32_t len)
{
    uint8_t *p    = (uint8_t *) buf;
    uint32_t done = 0;

    for (int i = 0; (i < num) && (done < len); i++) {
        uint32_t sl = sg[i].len;

        if (off >= sl) {
            off -= sl;
            continue;
        }

        uint32_t n = sl - off;
        if (n > (len - done))
            n = len - done;
        dma_bm_read(sg[i].addr + off, p + done, n, 1);
        done += n;
        off = 0;
    }

    return done;
}

uint32_t
virtio_sg_write(const virtio_sg_t *sg, int num, uint32_t off, const void *buf, uint32_t len)
{
    const uint8_t *p    = (const uint8_t *) buf;
    uint32_t       done = 0;

    for (int i = 0; (i < num) && (done < len); i++) {
        uint32_t sl = sg[i].len;

        if (off >= sl) {
            off -= sl;
            continue;
        }

        uint32_t n = sl - off;
        if (n > (len - done))
            n = len - done;
        dma_bm_write(sg[i].addr + off, p + done, n, 1);
        done += n;
        off = 0;
    }

    return done;
}

uint32_t
virtio_elem_read(const virtio_elem_t *elem, uint32_t off, void *buf, uint32_t len)
{
    return virtio_sg_read(elem->out, elem->out_num, off, buf, len);
}

uint32_t
virtio_elem_write(const virtio_elem_t *elem, uint32_t off, const void *buf, uint32_t len)
{
    return virtio_sg_write(elem->in, elem->in_num, off, buf, len);
}

/* ---------------------------------------------------------------------------
 * Register files. Both the legacy block and the modern common configuration
 * are tables of naturally aligned registers; any access width is split
 * into the registers it covers and merged byte-wise.
 * ------------------------------------------------------------------------- */

typedef struct reg_desc_t {
    uint16_t off;
    uint8_t  size;
} reg_desc_t;

static const reg_desc_t legacy_regs[] = {
    { VIRTIO_LEGACY_HOST_FEATURES,  4 },
    { VIRTIO_LEGACY_GUEST_FEATURES, 4 },
    { VIRTIO_LEGACY_QUEUE_PFN,      4 },
    { VIRTIO_LEGACY_QUEUE_NUM,      2 },
    { VIRTIO_LEGACY_QUEUE_SEL,      2 },
    { VIRTIO_LEGACY_QUEUE_NOTIFY,   2 },
    { VIRTIO_LEGACY_STATUS,         1 },
    { VIRTIO_LEGACY_ISR,            1 },
    { 0,                            0 }
};

/* With MSI-X enabled: the two vector registers come before the device
   configuration (4.1.4.10). */
static const reg_desc_t legacy_regs_msix[] = {
    { VIRTIO_LEGACY_HOST_FEATURES,  4 },
    { VIRTIO_LEGACY_GUEST_FEATURES, 4 },
    { VIRTIO_LEGACY_QUEUE_PFN,      4 },
    { VIRTIO_LEGACY_QUEUE_NUM,      2 },
    { VIRTIO_LEGACY_QUEUE_SEL,      2 },
    { VIRTIO_LEGACY_QUEUE_NOTIFY,   2 },
    { VIRTIO_LEGACY_STATUS,         1 },
    { VIRTIO_LEGACY_ISR,            1 },
    { VIRTIO_LEGACY_CONFIG,         2 }, /* config_msix_vector */
    { VIRTIO_LEGACY_MSIX_CONFIG,    2 }, /* queue_msix_vector */
    { 0,                            0 }
};

static const reg_desc_t common_regs[] = {
    { 0x00, 4 }, /* device_feature_select */
    { 0x04, 4 }, /* device_feature */
    { 0x08, 4 }, /* driver_feature_select */
    { 0x0c, 4 }, /* driver_feature */
    { 0x10, 2 }, /* config_msix_vector */
    { 0x12, 2 }, /* num_queues */
    { 0x14, 1 }, /* device_status */
    { 0x15, 1 }, /* config_generation */
    { 0x16, 2 }, /* queue_select */
    { 0x18, 2 }, /* queue_size */
    { 0x1a, 2 }, /* queue_msix_vector */
    { 0x1c, 2 }, /* queue_enable */
    { 0x1e, 2 }, /* queue_notify_off */
    { 0x20, 4 }, /* queue_desc lo */
    { 0x24, 4 }, /* queue_desc hi */
    { 0x28, 4 }, /* queue_driver lo */
    { 0x2c, 4 }, /* queue_driver hi */
    { 0x30, 4 }, /* queue_device lo */
    { 0x34, 4 }, /* queue_device hi */
    { 0,    0 }
};

static const reg_desc_t *
reg_find(const reg_desc_t *table, uint32_t off)
{
    for (const reg_desc_t *r = table; r->size; r++) {
        if ((off >= r->off) && (off < (uint32_t) (r->off + r->size)))
            return r;
    }

    return NULL;
}

static virtio_queue_t *
cur_queue(virtio_dev_t *vdev)
{
    if (vdev->queue_sel < VIRTIO_QUEUE_MAX)
        return &vdev->queues[vdev->queue_sel];

    return NULL;
}

static void
legacy_set_pfn(virtio_dev_t *vdev, virtio_queue_t *vq, uint32_t pfn)
{
    if (pfn == 0) {
        vq->desc = vq->avail = vq->used = 0;
        vq->enabled = 0;
        return;
    }

    vq->size           = vq->max_size;
    vq->desc           = (uint64_t) pfn << 12;
    vq->avail          = vq->desc + 16 * vq->size;
    vq->used           = (vq->avail + 6 + 2 * vq->size + VIRTIO_LEGACY_VRING_ALIGN - 1) &
                         ~(uint64_t) (VIRTIO_LEGACY_VRING_ALIGN - 1);
    vq->last_avail_idx = 0;
    vq->used_idx       = 0;
    vq->signalled_used_valid = 0;
    vq->enabled        = 1;

    virtio_log("VirtIO %s: legacy queue %i at %08X, size %i\n", vdev->name,
               vdev->queue_sel, (uint32_t) vq->desc, vq->size);
}

/* Reads. ISR has a read side effect, which is why reads go register by
   register only once per access. */
static uint32_t
legacy_get(virtio_dev_t *vdev, uint16_t off)
{
    virtio_queue_t *vq = cur_queue(vdev);

    switch (off) {
        case VIRTIO_LEGACY_HOST_FEATURES:
            return (uint32_t) vdev->host_features;
        case VIRTIO_LEGACY_GUEST_FEATURES:
            return (uint32_t) vdev->guest_features;
        case VIRTIO_LEGACY_QUEUE_PFN:
            return (vq && vq->enabled) ? (uint32_t) (vq->desc >> 12) : 0;
        case VIRTIO_LEGACY_QUEUE_NUM:
            return vq ? vq->max_size : 0;
        case VIRTIO_LEGACY_QUEUE_SEL:
            return vdev->queue_sel;
        case VIRTIO_LEGACY_STATUS:
            return vdev->status;
        case VIRTIO_LEGACY_ISR:
            return virtio_isr_read(vdev);
        case VIRTIO_LEGACY_CONFIG:
            return vdev->config_msix_vector;
        case VIRTIO_LEGACY_MSIX_CONFIG:
            return vq ? vq->msix_vector : VIRTIO_MSI_NO_VECTOR;
        default:
            return 0;
    }
}

static void
legacy_set(virtio_dev_t *vdev, uint16_t off, uint32_t val)
{
    virtio_queue_t *vq = cur_queue(vdev);

    switch (off) {
        case VIRTIO_LEGACY_GUEST_FEATURES:
            /* The legacy interface can only see the low 32 bits. */
            vdev->guest_features = val & (uint32_t) vdev->host_features;
            break;
        case VIRTIO_LEGACY_QUEUE_PFN:
            if (vq && vq->max_size)
                legacy_set_pfn(vdev, vq, val);
            break;
        case VIRTIO_LEGACY_QUEUE_SEL:
            vdev->queue_sel = val;
            break;
        case VIRTIO_LEGACY_QUEUE_NOTIFY:
            virtio_kick(vdev, val & 0xffff);
            break;
        case VIRTIO_LEGACY_STATUS:
            virtio_set_status(vdev, val);
            break;
        case VIRTIO_LEGACY_CONFIG:
            vdev->config_msix_vector = (val < vdev->msix_vectors) ? val : VIRTIO_MSI_NO_VECTOR;
            break;
        case VIRTIO_LEGACY_MSIX_CONFIG:
            if (vq && vq->max_size)
                vq->msix_vector = (val < vdev->msix_vectors) ? val : VIRTIO_MSI_NO_VECTOR;
            break;
        default:
            break;
    }
}

static uint32_t
common_get(virtio_dev_t *vdev, uint16_t off)
{
    virtio_queue_t *vq = cur_queue(vdev);

    switch (off) {
        case 0x00:
            return vdev->dev_feat_sel;
        case 0x04:
            if (vdev->dev_feat_sel < 2)
                return (uint32_t) (vdev->host_features >> (32 * vdev->dev_feat_sel));
            return 0;
        case 0x08:
            return vdev->drv_feat_sel;
        case 0x0c:
            if (vdev->drv_feat_sel < 2)
                return (uint32_t) (vdev->guest_features >> (32 * vdev->drv_feat_sel));
            return 0;
        case 0x10:
            return vdev->config_msix_vector;
        case 0x12:
            return vdev->num_queues;
        case 0x14:
            return vdev->status;
        case 0x15:
            return vdev->config_generation;
        case 0x16:
            return vdev->queue_sel;
        case 0x18:
            return vq ? (vq->max_size ? vq->size : 0) : 0;
        case 0x1a:
            return vq ? vq->msix_vector : VIRTIO_MSI_NO_VECTOR;
        case 0x1c:
            return vq ? vq->enabled : 0;
        case 0x1e:
            return vdev->queue_sel;
        case 0x20:
            return vq ? (uint32_t) vq->desc : 0;
        case 0x24:
            return vq ? (uint32_t) (vq->desc >> 32) : 0;
        case 0x28:
            return vq ? (uint32_t) vq->avail : 0;
        case 0x2c:
            return vq ? (uint32_t) (vq->avail >> 32) : 0;
        case 0x30:
            return vq ? (uint32_t) vq->used : 0;
        case 0x34:
            return vq ? (uint32_t) (vq->used >> 32) : 0;
        default:
            return 0;
    }
}

static void
common_set(virtio_dev_t *vdev, uint16_t off, uint32_t val)
{
    virtio_queue_t *vq = cur_queue(vdev);
    int             qok = vq && vq->max_size;

    switch (off) {
        case 0x00:
            vdev->dev_feat_sel = val;
            break;
        case 0x08:
            vdev->drv_feat_sel = val;
            break;
        case 0x0c:
            if (vdev->drv_feat_sel < 2) {
                uint64_t mask = 0xffffffffULL << (32 * vdev->drv_feat_sel);

                vdev->guest_features = (vdev->guest_features & ~mask) |
                                       (((uint64_t) val << (32 * vdev->drv_feat_sel)) & mask);
            }
            break;
        case 0x14:
            virtio_set_status(vdev, val);
            break;
        case 0x16:
            vdev->queue_sel = val;
            break;
        case 0x18:
            /* Any size up to the maximum, power of two not required for
               split rings by 1.2, but keep it sane. */
            if (qok && !vq->enabled && val && (val <= vq->max_size))
                vq->size = val;
            break;
        case 0x10:
            vdev->config_msix_vector = (val < vdev->msix_vectors) ? val : VIRTIO_MSI_NO_VECTOR;
            break;
        case 0x1a:
            /* A vector the device can't map reads back as NO_VECTOR. */
            if (qok)
                vq->msix_vector = (val < vdev->msix_vectors) ? val : VIRTIO_MSI_NO_VECTOR;
            break;
        case 0x1c:
            if (qok && (val & 1)) {
                vq->enabled        = 1;
                vq->last_avail_idx = 0;
                vq->used_idx       = 0;
                vq->signalled_used_valid = 0;
                virtio_log("VirtIO %s: queue %i enabled, size %i, desc %08X\n", vdev->name,
                           vdev->queue_sel, vq->size, (uint32_t) vq->desc);
            }
            break;
        case 0x20:
            if (qok)
                vq->desc = (vq->desc & 0xffffffff00000000ULL) | val;
            break;
        case 0x24:
            if (qok)
                vq->desc = (vq->desc & 0xffffffffULL) | ((uint64_t) val << 32);
            break;
        case 0x28:
            if (qok)
                vq->avail = (vq->avail & 0xffffffff00000000ULL) | val;
            break;
        case 0x2c:
            if (qok)
                vq->avail = (vq->avail & 0xffffffffULL) | ((uint64_t) val << 32);
            break;
        case 0x30:
            if (qok)
                vq->used = (vq->used & 0xffffffff00000000ULL) | val;
            break;
        case 0x34:
            if (qok)
                vq->used = (vq->used & 0xffffffffULL) | ((uint64_t) val << 32);
            break;
        default:
            break;
    }
}

typedef uint32_t (*reg_get_t)(virtio_dev_t *, uint16_t);
typedef void (*reg_set_t)(virtio_dev_t *, uint16_t, uint32_t);

static uint32_t
regs_read(virtio_dev_t *vdev, const reg_desc_t *table, reg_get_t get, uint32_t off, int len)
{
    uint32_t ret = 0;
    int      pos = 0;

    while (pos < len) {
        const reg_desc_t *r = reg_find(table, off + pos);

        if (r == NULL) {
            pos++;
            continue;
        }

        uint32_t v     = get(vdev, r->off);
        int      first = (off + pos) - r->off;

        for (int b = first; (b < r->size) && (pos < len); b++, pos++)
            ret |= ((v >> (b * 8)) & 0xff) << (pos * 8);
    }

    return ret;
}

static void
regs_write(virtio_dev_t *vdev, const reg_desc_t *table, reg_get_t get, reg_set_t set,
           uint32_t off, uint32_t val, int len)
{
    int pos = 0;

    while (pos < len) {
        const reg_desc_t *r = reg_find(table, off + pos);

        if (r == NULL) {
            pos++;
            continue;
        }

        int      first = (off + pos) - r->off;
        uint32_t v;

        /* A partial write merges into the current value; registers with
           read side effects (ISR) are read-only, so this is harmless. */
        if ((first == 0) && ((len - pos) >= r->size))
            v = 0;
        else
            v = ((r->off == VIRTIO_LEGACY_ISR) && (table != common_regs)) ? 0 : get(vdev, r->off);

        for (int b = first; (b < r->size) && (pos < len); b++, pos++) {
            v &= ~(0xffu << (b * 8));
            v |= ((val >> (pos * 8)) & 0xff) << (b * 8);
        }

        set(vdev, r->off, v);
    }
}

/* Device configuration: plain bytes with optional callbacks. */
static uint32_t
devcfg_read(virtio_dev_t *vdev, uint32_t off, int len)
{
    uint32_t ret = 0;

    if (vdev->ops && vdev->ops->config_read && (off < vdev->config_len))
        vdev->ops->config_read(vdev, off, len);

    for (int i = 0; i < len; i++) {
        if ((off + i) < vdev->config_len)
            ret |= vdev->config[off + i] << (i * 8);
    }

    return ret;
}

static void
devcfg_write(virtio_dev_t *vdev, uint32_t off, uint32_t val, int len)
{
    int n = 0;

    for (int i = 0; i < len; i++) {
        if ((off + i) < vdev->config_len) {
            vdev->config[off + i] = (val >> (i * 8)) & 0xff;
            n++;
        }
    }

    if (n && vdev->ops && vdev->ops->config_write)
        vdev->ops->config_write(vdev, off, n);
}

/* ---------------------------------------------------------------------------
 * Legacy I/O BAR.
 * ------------------------------------------------------------------------- */

static uint32_t
legacy_read(virtio_dev_t *vdev, uint16_t port, int len)
{
    uint32_t off = port - vdev->io_base;
    uint32_t cfg = msix_active(vdev) ? VIRTIO_LEGACY_CONFIG_MSIX : VIRTIO_LEGACY_CONFIG;

    if (off >= cfg)
        return devcfg_read(vdev, off - cfg, len);

    return regs_read(vdev, msix_active(vdev) ? legacy_regs_msix : legacy_regs, legacy_get, off, len);
}

static void
legacy_write(virtio_dev_t *vdev, uint16_t port, uint32_t val, int len)
{
    uint32_t off = port - vdev->io_base;
    uint32_t cfg = msix_active(vdev) ? VIRTIO_LEGACY_CONFIG_MSIX : VIRTIO_LEGACY_CONFIG;

    if (off >= cfg)
        devcfg_write(vdev, off - cfg, val, len);
    else
        regs_write(vdev, msix_active(vdev) ? legacy_regs_msix : legacy_regs, legacy_get, legacy_set, off, val, len);
}

static uint8_t
legacy_inb(uint16_t port, void *priv)
{
    return legacy_read((virtio_dev_t *) priv, port, 1);
}

static uint16_t
legacy_inw(uint16_t port, void *priv)
{
    return legacy_read((virtio_dev_t *) priv, port, 2);
}

static uint32_t
legacy_inl(uint16_t port, void *priv)
{
    return legacy_read((virtio_dev_t *) priv, port, 4);
}

static void
legacy_outb(uint16_t port, uint8_t val, void *priv)
{
    legacy_write((virtio_dev_t *) priv, port, val, 1);
}

static void
legacy_outw(uint16_t port, uint16_t val, void *priv)
{
    legacy_write((virtio_dev_t *) priv, port, val, 2);
}

static void
legacy_outl(uint16_t port, uint32_t val, void *priv)
{
    legacy_write((virtio_dev_t *) priv, port, val, 4);
}

/* ---------------------------------------------------------------------------
 * Modern memory BAR.
 * ------------------------------------------------------------------------- */

static uint32_t
modern_read(virtio_dev_t *vdev, uint32_t off, int len)
{
    if (off < (VIRTIO_PCI_COMMON_OFF + VIRTIO_PCI_COMMON_LEN))
        return regs_read(vdev, common_regs, common_get, off - VIRTIO_PCI_COMMON_OFF, len);

    if ((off >= VIRTIO_PCI_ISR_OFF) && (off < (VIRTIO_PCI_ISR_OFF + 4)))
        return (off == VIRTIO_PCI_ISR_OFF) ? virtio_isr_read(vdev) : 0;

    if ((off >= VIRTIO_PCI_DEVICE_OFF) && (off < (VIRTIO_PCI_DEVICE_OFF + VIRTIO_PCI_DEVICE_LEN)))
        return devcfg_read(vdev, off - VIRTIO_PCI_DEVICE_OFF, len);

    if (vdev->msix_vectors && (off >= VIRTIO_PCI_MSIX_TABLE_OFF) &&
        (off < (VIRTIO_PCI_MSIX_TABLE_OFF + 16u * vdev->msix_vectors))) {
        uint32_t i = (off - VIRTIO_PCI_MSIX_TABLE_OFF) / 16;
        uint32_t w = ((off - VIRTIO_PCI_MSIX_TABLE_OFF) % 16) / 4;
        uint32_t v = vdev->msix_table[i][w] >> (8 * (off & 3));

        return (len == 4) ? vdev->msix_table[i][w] : ((len == 2) ? (v & 0xffff) : (v & 0xff));
    }

    if (vdev->msix_vectors && (off >= VIRTIO_PCI_MSIX_PBA_OFF) && (off < (VIRTIO_PCI_MSIX_PBA_OFF + 8)))
        return (off < (VIRTIO_PCI_MSIX_PBA_OFF + 4)) ? (vdev->msix_pba >> (8 * (off & 3))) : 0;

    return 0;
}

static void
modern_write(virtio_dev_t *vdev, uint32_t off, uint32_t val, int len)
{
    if (off < (VIRTIO_PCI_COMMON_OFF + VIRTIO_PCI_COMMON_LEN))
        regs_write(vdev, common_regs, common_get, common_set, off - VIRTIO_PCI_COMMON_OFF, val, len);
    else if ((off >= VIRTIO_PCI_DEVICE_OFF) && (off < (VIRTIO_PCI_DEVICE_OFF + VIRTIO_PCI_DEVICE_LEN)))
        devcfg_write(vdev, off - VIRTIO_PCI_DEVICE_OFF, val, len);
    else if (vdev->msix_vectors && (off >= VIRTIO_PCI_MSIX_TABLE_OFF) &&
             (off < (VIRTIO_PCI_MSIX_TABLE_OFF + 16u * vdev->msix_vectors))) {
        uint32_t  i     = (off - VIRTIO_PCI_MSIX_TABLE_OFF) / 16;
        uint32_t  w     = ((off - VIRTIO_PCI_MSIX_TABLE_OFF) % 16) / 4;
        uint32_t  sh    = 8 * (off & 3);
        uint32_t  mask  = ((len == 4) ? 0xffffffffu : ((len == 2) ? 0xffffu : 0xffu)) << sh;
        uint32_t *e     = &vdev->msix_table[i][w];
        uint32_t  was   = vdev->msix_table[i][3] & 1;

        *e = (*e & ~mask) | ((val << sh) & mask);
        if (w == 3)
            *e &= 1; /* only the mask bit is writable */
        if (was && !(vdev->msix_table[i][3] & 1))
            msix_unmasked(vdev);
    } else if ((off >= VIRTIO_PCI_NOTIFY_OFF) && (off < (VIRTIO_PCI_NOTIFY_OFF + VIRTIO_PCI_NOTIFY_MULT * VIRTIO_QUEUE_MAX)))
        virtio_kick(vdev, (off - VIRTIO_PCI_NOTIFY_OFF) / VIRTIO_PCI_NOTIFY_MULT);
}

static uint8_t
modern_readb(uint32_t addr, void *priv)
{
    virtio_dev_t *vdev = (virtio_dev_t *) priv;

    return modern_read(vdev, addr - vdev->mmio_base, 1);
}

static uint16_t
modern_readw(uint32_t addr, void *priv)
{
    virtio_dev_t *vdev = (virtio_dev_t *) priv;

    return modern_read(vdev, addr - vdev->mmio_base, 2);
}

static uint32_t
modern_readl(uint32_t addr, void *priv)
{
    virtio_dev_t *vdev = (virtio_dev_t *) priv;

    return modern_read(vdev, addr - vdev->mmio_base, 4);
}

static void
modern_writeb(uint32_t addr, uint8_t val, void *priv)
{
    virtio_dev_t *vdev = (virtio_dev_t *) priv;

    modern_write(vdev, addr - vdev->mmio_base, val, 1);
}

static void
modern_writew(uint32_t addr, uint16_t val, void *priv)
{
    virtio_dev_t *vdev = (virtio_dev_t *) priv;

    modern_write(vdev, addr - vdev->mmio_base, val, 2);
}

static void
modern_writel(uint32_t addr, uint32_t val, void *priv)
{
    virtio_dev_t *vdev = (virtio_dev_t *) priv;

    modern_write(vdev, addr - vdev->mmio_base, val, 4);
}

/* ---------------------------------------------------------------------------
 * PCI configuration space.
 * ------------------------------------------------------------------------- */

static void
legacy_io_remove(virtio_dev_t *vdev)
{
    if (vdev->io_enabled) {
        io_removehandler(vdev->io_base, vdev->io_size,
                         legacy_inb, legacy_inw, legacy_inl,
                         legacy_outb, legacy_outw, legacy_outl, vdev);
        vdev->io_enabled = 0;
    }
}

void
virtio_pci_update_mappings(virtio_dev_t *vdev, uint8_t command)
{
    legacy_io_remove(vdev);

    if (vdev->legacy) {
        vdev->io_base = (vdev->conf[0x10] | (vdev->conf[0x11] << 8)) & ~(vdev->io_size - 1);
        if ((command & PCI_COMMAND_IO) && vdev->io_base) {
            io_sethandler(vdev->io_base, vdev->io_size,
                          legacy_inb, legacy_inw, legacy_inl,
                          legacy_outb, legacy_outw, legacy_outl, vdev);
            vdev->io_enabled = 1;
        }
    }

    {
        int bar = 0x10 + 4 * vdev->mmio_bar;

        vdev->mmio_base = (vdev->conf[bar] | (vdev->conf[bar + 1] << 8) | (vdev->conf[bar + 2] << 16) |
                           ((uint32_t) vdev->conf[bar + 3] << 24)) & ~(VIRTIO_PCI_MMIO_SIZE - 1);
    }

    if ((command & PCI_COMMAND_MEM) && vdev->mmio_base)
        mem_mapping_set_addr(vdev->mmio, vdev->mmio_base, VIRTIO_PCI_MMIO_SIZE);
    else
        mem_mapping_disable(vdev->mmio);

    /* The expansion ROM decodes when both its enable bit and memory space
       are on (PCI 2.2, 6.2.5.2). */
    if (vdev->rom_mapping != NULL) {
        vdev->rom_base = (vdev->conf[0x31] << 8 | (vdev->conf[0x32] << 16) |
                          ((uint32_t) vdev->conf[0x33] << 24)) & ~(vdev->rom_size - 1);
        if ((command & PCI_COMMAND_MEM) && (vdev->conf[0x30] & 0x01) && vdev->rom_base)
            mem_mapping_set_addr(vdev->rom_mapping, vdev->rom_base, vdev->rom_size);
        else
            mem_mapping_disable(vdev->rom_mapping);
    }
}

static uint8_t
vrom_readb(uint32_t addr, void *priv)
{
    const virtio_dev_t *vdev = (virtio_dev_t *) priv;
    uint32_t            off  = (addr - vdev->rom_base) & (vdev->rom_size - 1);

    return (off < vdev->rom_len) ? vdev->rom[off] : 0xff;
}

void
virtio_pci_set_rom(virtio_dev_t *vdev, const char *fn, int enable)
{
    FILE *fp;
    long  len;

    if (!enable || (fn == NULL))
        return;

    fp = rom_fopen(fn, "rb");
    if (fp == NULL) {
        pclog("%s: boot ROM %s not found, continuing without it\n", vdev->name, fn);
        return;
    }

    fseek(fp, 0, SEEK_END);
    len = ftell(fp);
    fseek(fp, 0, SEEK_SET);

    /* A PCI expansion ROM image: 55 AA, at most 64 KB here. */
    if ((len >= 512) && (len <= 0x10000)) {
        vdev->rom = malloc(len);
        if (fread(vdev->rom, 1, len, fp) != (size_t) len || (vdev->rom[0] != 0x55) || (vdev->rom[1] != 0xaa)) {
            free(vdev->rom);
            vdev->rom = NULL;
        }
    }
    fclose(fp);

    if (vdev->rom == NULL) {
        pclog("%s: boot ROM %s is not a valid ROM image\n", vdev->name, fn);
        return;
    }

    vdev->rom_len  = (uint32_t) len;
    vdev->rom_size = 0x800;
    while (vdev->rom_size < vdev->rom_len)
        vdev->rom_size <<= 1;
}

static uint16_t
vrom_readw(uint32_t addr, void *priv)
{
    return vrom_readb(addr, priv) | (vrom_readb(addr + 1, priv) << 8);
}

static uint32_t
vrom_readl(uint32_t addr, void *priv)
{
    return vrom_readw(addr, priv) | ((uint32_t) vrom_readw(addr + 2, priv) << 16);
}

/* Access the BAR through the VIRTIO_PCI_CAP_PCI_CFG window. */
static uint32_t
pcicfg_window_len(virtio_dev_t *vdev, uint32_t *off, uint8_t *bar)
{
    *bar = vdev->conf[CAP_PCICFG + 4];
    *off = vdev->conf[CAP_PCICFG + 8] | (vdev->conf[CAP_PCICFG + 9] << 8) |
           (vdev->conf[CAP_PCICFG + 10] << 16) | ((uint32_t) vdev->conf[CAP_PCICFG + 11] << 24);

    return vdev->conf[CAP_PCICFG + 12];
}

uint8_t
virtio_pci_conf_read(virtio_dev_t *vdev, int addr)
{
    if ((addr >= CAP_PCICFG_DATA) && (addr < (CAP_PCICFG_DATA + 4))) {
        uint32_t off;
        uint8_t  bar;
        uint32_t len = pcicfg_window_len(vdev, &off, &bar);

        if ((bar == vdev->mmio_bar) && ((len == 1) || (len == 2) || (len == 4)) && (addr == CAP_PCICFG_DATA)) {
            uint32_t v = modern_read(vdev, off, len);

            for (uint32_t i = 0; i < 4; i++)
                vdev->conf[CAP_PCICFG_DATA + i] = (i < len) ? ((v >> (i * 8)) & 0xff) : 0;
        }

        return vdev->conf[addr];
    }

    switch (addr) {
        case 0x00:
            return VIRTIO_PCI_VENDOR_ID & 0xff;
        case 0x01:
            return VIRTIO_PCI_VENDOR_ID >> 8;
        case 0x02:
            return vdev->pci_device & 0xff;
        case 0x03:
            return vdev->pci_device >> 8;
        case 0x06:
            return PCI_STATUS_L_CAPAB | (vdev->isr ? PCI_STATUS_L_INT : 0);
        case 0x07:
            return PCI_DEVSEL_MEDIUM;
        case 0x08:
            return vdev->revision;
        case 0x09:
            return vdev->class_code & 0xff;
        case 0x0a:
            return (vdev->class_code >> 8) & 0xff;
        case 0x0b:
            return (vdev->class_code >> 16) & 0xff;
        case 0x0e:
            return 0x00;
        case 0x2c:
            return VIRTIO_PCI_SUBVENDOR_ID & 0xff;
        case 0x2d:
            return VIRTIO_PCI_SUBVENDOR_ID >> 8;
        case 0x2e:
            return vdev->subsystem & 0xff;
        case 0x2f:
            return vdev->subsystem >> 8;
        case 0x34:
            return CAP_COMMON;
        case 0x3d:
            return PCI_INTA;
        default:
            return vdev->conf[addr & 0xff];
    }
}

void
virtio_pci_conf_write(virtio_dev_t *vdev, int addr, uint8_t val)
{
    int mbar = 0x10 + 4 * vdev->mmio_bar;

    switch (addr) {
        case 0x04:
            vdev->conf[addr] = val & (PCI_COMMAND_L_IO | PCI_COMMAND_L_MEM | PCI_COMMAND_L_BM |
                                      PCI_COMMAND_L_PARITY);
            if (!vdev->legacy)
                vdev->conf[addr] &= ~PCI_COMMAND_L_IO;
            virtio_pci_update_mappings(vdev, vdev->conf[0x04]);
            break;
        case 0x05:
            vdev->conf[addr] = val & (PCI_COMMAND_H_SERR | PCI_COMMAND_H_INT_DIS);
            virtio_update_irq(vdev);
            break;
        case 0x0c:
        case 0x0d:
        case 0x3c:
            vdev->conf[addr] = val;
            break;
        case 0x30:
        case 0x31:
        case 0x32:
        case 0x33:
            if (vdev->rom_mapping == NULL)
                break; /* no ROM: the BAR reads as 0 */
            if (addr == 0x30)
                val &= 0x01; /* enable bit; bits 1-10 are reserved */
            else if (addr == 0x31)
                val &= ~((vdev->rom_size - 1) >> 8) & 0xff;
            else if (addr == 0x32)
                val &= ~((vdev->rom_size - 1) >> 16) & 0xff;
            vdev->conf[addr] = val;
            virtio_pci_update_mappings(vdev, vdev->conf[0x04]);
            break;
        case 0x10:
        case 0x11:
        case 0x12:
        case 0x13:
            if (!vdev->legacy)
                break;
            if (addr == 0x10)
                val = (val & ~(vdev->io_size - 1) & 0xfc) | 0x01;
            else if (addr >= 0x12)
                val = 0x00; /* 16-bit I/O space */
            vdev->conf[addr] = val;
            virtio_pci_update_mappings(vdev, vdev->conf[0x04]);
            break;
        default:
            if ((addr >= mbar) && (addr < (mbar + 4))) {
                if (addr == mbar)
                    val = 0x00; /* 32-bit, non-prefetchable memory */
                else if (addr == (mbar + 1))
                    val &= ~((VIRTIO_PCI_MMIO_SIZE - 1) >> 8);
                vdev->conf[addr] = val;
                virtio_pci_update_mappings(vdev, vdev->conf[0x04]);
            } else if (vdev->msix_vectors && (addr == (CAP_MSIX + 3))) {
                /* MSI-X enable (bit 15) and function mask (bit 14). */
                uint8_t was = vdev->conf[addr];

                vdev->conf[addr] = val & 0xc0;
                virtio_update_irq(vdev);
                if (((was & 0x40) && !(val & 0x40)) || (!(was & 0x80) && (val & 0x80)))
                    msix_unmasked(vdev);
            } else if ((addr >= (CAP_PCICFG + 4)) && (addr < (CAP_PCICFG + 16))) {
                /* bar, offset, length of the PCI_CFG window. */
                if ((addr == (CAP_PCICFG + 4)) || ((addr >= (CAP_PCICFG + 8)) && (addr < (CAP_PCICFG + 16))))
                    vdev->conf[addr] = val;
            } else if ((addr >= CAP_PCICFG_DATA) && (addr < (CAP_PCICFG_DATA + 4))) {
                uint32_t off;
                uint8_t  bar;
                uint32_t len = pcicfg_window_len(vdev, &off, &bar);

                vdev->conf[addr] = val;
                /* Commit once the last byte of the window is written. */
                if ((bar == vdev->mmio_bar) && ((len == 1) || (len == 2) || (len == 4)) &&
                    (addr == (int) (CAP_PCICFG_DATA + len - 1))) {
                    uint32_t v = vdev->conf[CAP_PCICFG_DATA] | (vdev->conf[CAP_PCICFG_DATA + 1] << 8) |
                                 (vdev->conf[CAP_PCICFG_DATA + 2] << 16) |
                                 ((uint32_t) vdev->conf[CAP_PCICFG_DATA + 3] << 24);
                    modern_write(vdev, off, v, len);
                }
            }
            break;
    }
}

static uint8_t
virtio_pci_read(int func, int addr, UNUSED(int len), void *priv)
{
    if (func != 0)
        return 0xff;

    return virtio_pci_conf_read((virtio_dev_t *) priv, addr);
}

static void
virtio_pci_write(int func, int addr, UNUSED(int len), uint8_t val, void *priv)
{
    if (func == 0)
        virtio_pci_conf_write((virtio_dev_t *) priv, addr, val);
}

static void
cap_put(virtio_dev_t *vdev, uint8_t at, uint8_t next, uint8_t len, uint8_t type, uint32_t off, uint32_t length)
{
    uint8_t *c = &vdev->conf[at];

    c[0] = 0x09; /* vendor specific */
    c[1] = next;
    c[2] = len;
    c[3] = type;
    c[4] = vdev->mmio_bar;
    c[5] = 0; /* id */
    c[6] = c[7] = 0;
    for (int i = 0; i < 4; i++) {
        c[8 + i]  = (off >> (i * 8)) & 0xff;
        c[12 + i] = (length >> (i * 8)) & 0xff;
    }
}

static void
virtio_build_caps(virtio_dev_t *vdev)
{
    uint32_t notify_len = VIRTIO_PCI_NOTIFY_MULT * (vdev->num_queues ? vdev->num_queues : 1);
    uint32_t dev_len    = vdev->config_len ? vdev->config_len : 4;

    cap_put(vdev, CAP_COMMON, CAP_ISR, 16, VIRTIO_PCI_CAP_COMMON_CFG,
            VIRTIO_PCI_COMMON_OFF, VIRTIO_PCI_COMMON_LEN);
    cap_put(vdev, CAP_ISR, CAP_DEVICE, 16, VIRTIO_PCI_CAP_ISR_CFG,
            VIRTIO_PCI_ISR_OFF, VIRTIO_PCI_ISR_LEN);
    cap_put(vdev, CAP_DEVICE, CAP_NOTIFY, 16, VIRTIO_PCI_CAP_DEVICE_CFG,
            VIRTIO_PCI_DEVICE_OFF, dev_len);
    cap_put(vdev, CAP_NOTIFY, CAP_PCICFG, 20, VIRTIO_PCI_CAP_NOTIFY_CFG,
            VIRTIO_PCI_NOTIFY_OFF, notify_len);
    vdev->conf[CAP_NOTIFY + 16] = VIRTIO_PCI_NOTIFY_MULT;
    vdev->conf[CAP_NOTIFY + 17] = 0;
    vdev->conf[CAP_NOTIFY + 18] = 0;
    vdev->conf[CAP_NOTIFY + 19] = 0;
    cap_put(vdev, CAP_PCICFG, vdev->msix_vectors ? CAP_MSIX : 0x00, 20, VIRTIO_PCI_CAP_PCI_CFG, 0, 0);
    /* The window's bar is driver-written; it starts at 0. */
    vdev->conf[CAP_PCICFG + 4] = 0;

    if (vdev->msix_vectors) {
        uint8_t *c = &vdev->conf[CAP_MSIX];
        uint32_t t = VIRTIO_PCI_MSIX_TABLE_OFF | vdev->mmio_bar;
        uint32_t p = VIRTIO_PCI_MSIX_PBA_OFF | vdev->mmio_bar;

        c[0] = 0x11; /* MSI-X */
        c[1] = 0x00;
        c[2] = vdev->msix_vectors - 1; /* table size - 1; disabled, unmasked */
        c[3] = 0x00;
        for (int i = 0; i < 4; i++) {
            c[4 + i] = (t >> (8 * i)) & 0xff;
            c[8 + i] = (p >> (8 * i)) & 0xff;
        }
        /* Entries start masked (PCI 3.0, 6.8.2.9). */
        memset(vdev->msix_table, 0, sizeof(vdev->msix_table));
        for (int v = 0; v < vdev->msix_vectors; v++)
            vdev->msix_table[v][3] = 1;
        vdev->msix_pba = 0;
    }
}

void
virtio_pci_reset(virtio_dev_t *vdev)
{
    virtio_device_reset(vdev);

    vdev->conf[0x04] = 0x00;
    vdev->conf[0x05] = 0x00;
    vdev->conf[0x0c] = 0x00;
    vdev->conf[0x0d] = 0x00;
    vdev->conf[0x3c] = 0x00;
    memset(&vdev->conf[0x10], 0x00, 24);
    memset(&vdev->conf[0x30], 0x00, 4);
    if (vdev->legacy)
        vdev->conf[0x10] = 0x01;

    virtio_pci_update_mappings(vdev, 0x00);
    virtio_build_caps(vdev);
}

/* Transitional PCI device IDs (4.1.2.3): not in device type order. */
static uint16_t
virtio_legacy_device_id(uint16_t type)
{
    switch (type) {
        case VIRTIO_ID_NET:
            return 0x1000;
        case VIRTIO_ID_BLOCK:
            return 0x1001;
        case VIRTIO_ID_BALLOON:
            return 0x1002;
        case VIRTIO_ID_CONSOLE:
            return 0x1003;
        case VIRTIO_ID_SCSI:
            return 0x1004;
        case VIRTIO_ID_RNG:
            return 0x1005;
        case VIRTIO_ID_9P:
            return 0x1009;
        default:
            fatal("VirtIO: device type %i has no transitional ID\n", type);
            return 0;
    }
}

void
virtio_pci_init(virtio_dev_t *vdev, uint8_t add_type, int own_pci)
{
    uint32_t need;

    if (vdev->mmio_bar == 0)
        vdev->mmio_bar = 4;

    /* Transitional devices take the legacy ID and revision 0; modern-only
       devices take 0x1040 + type and revision 1 (4.1.2.1). */
    if (vdev->pci_device == 0) {
        if (vdev->legacy)
            vdev->pci_device = virtio_legacy_device_id(vdev->type);
        else
            vdev->pci_device = VIRTIO_PCI_MODERN_DEVICE_BASE + vdev->type;
    }
    vdev->revision = vdev->legacy ? 0x00 : 0x01;
    if (vdev->subsystem == 0)
        vdev->subsystem = vdev->legacy ? vdev->type : 0x1100;

    vdev->host_features |= VIRTIO_BIT(VIRTIO_F_VERSION_1) |
                           VIRTIO_BIT(VIRTIO_F_RING_INDIRECT_DESC) |
                           VIRTIO_BIT(VIRTIO_F_RING_EVENT_IDX);
    if (vdev->legacy)
        vdev->host_features |= VIRTIO_BIT(VIRTIO_F_NOTIFY_ON_EMPTY);

    /* Legacy I/O window: the registers plus the device configuration,
       rounded to a power of two. */
    /* MSI-X, when offered and the board has an APIC to take it (the
       machine's IOAPIC is set up before the cards): one vector per queue
       and one for the configuration. */
    if (virtio_msix_enabled && apic_msi_available())
        vdev->msix_vectors = vdev->num_queues + 1;

    need          = (vdev->msix_vectors ? VIRTIO_LEGACY_CONFIG_MSIX : VIRTIO_LEGACY_CONFIG) + vdev->config_len;
    vdev->io_size = 0x20;
    while (vdev->io_size < need)
        vdev->io_size <<= 1;

    vdev->own_pci = own_pci;

    vdev->mmio = calloc(1, sizeof(mem_mapping_t));
    mem_mapping_add(vdev->mmio, 0, 0,
                    modern_readb, modern_readw, modern_readl,
                    modern_writeb, modern_writew, modern_writel,
                    NULL, MEM_MAPPING_EXTERNAL, vdev);
    mem_mapping_disable(vdev->mmio);

    if ((vdev->rom != NULL) && vdev->rom_size) {
        vdev->rom_mapping = calloc(1, sizeof(mem_mapping_t));
        mem_mapping_add(vdev->rom_mapping, 0, 0,
                        vrom_readb, vrom_readw, vrom_readl,
                        NULL, NULL, NULL,
                        NULL, MEM_MAPPING_EXTERNAL, vdev);
        mem_mapping_disable(vdev->rom_mapping);
    }

    virtio_pci_reset(vdev);

    if (own_pci)
        pci_add_card(add_type, virtio_pci_read, virtio_pci_write, vdev, &vdev->pci_slot);
}

void
virtio_pci_close(virtio_dev_t *vdev)
{
    legacy_io_remove(vdev);
    mem_mapping_disable(vdev->mmio);
    free(vdev->mmio);
    vdev->mmio = NULL;
    if (vdev->rom_mapping != NULL) {
        mem_mapping_disable(vdev->rom_mapping);
        free(vdev->rom_mapping);
        vdev->rom_mapping = NULL;
    }
    free(vdev->rom);
    vdev->rom = NULL;
}
