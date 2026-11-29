/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          Definitions for the VirtIO PCI transport (OASIS VirtIO 1.2,
 *          section 4.1) and the split virtqueue (section 2.7).
 *
 *          Every device is "transitional" when it has a legacy device ID:
 *          BAR0 is the legacy (0.9.5) I/O register block, BAR4 is the
 *          modern memory region described by the vendor capabilities.
 *          Modern-only devices (GPU, input, sound) have only BAR4.
 *
 *          BAR4 layout (VIRTIO_PCI_MMIO_SIZE bytes):
 *            0x0000  common configuration  (VIRTIO_PCI_CAP_COMMON_CFG)
 *            0x1000  ISR status            (VIRTIO_PCI_CAP_ISR_CFG)
 *            0x2000  device configuration  (VIRTIO_PCI_CAP_DEVICE_CFG)
 *            0x3000  queue notifications   (VIRTIO_PCI_CAP_NOTIFY_CFG),
 *                    queue n at 0x3000 + 4 * n
 *
 * Authors: Felipe Andrade Allemand Borges
 *
 *          Copyright 2026 Felipe Andrade Allemand Borges.
 */
#ifndef EMU_VIRTIO_H
#define EMU_VIRTIO_H

#include <stdint.h>

/* The devices that reach host files and sockets (9P, VirtIO-FS, vsock) use
   POSIX interfaces: they are built on Linux, macOS and the BSDs. */
#if !defined(_WIN32)
#    define VIRTIO_HOST_POSIX 1
#endif

/* PCI identification. */
#define VIRTIO_PCI_VENDOR_ID          0x1af4
#define VIRTIO_PCI_SUBVENDOR_ID       0x1af4
#define VIRTIO_PCI_MODERN_DEVICE_BASE 0x1040 /* + type, modern only */

/* VirtIO device types (section 5). */
#define VIRTIO_ID_NET     1
#define VIRTIO_ID_BLOCK   2
#define VIRTIO_ID_CONSOLE 3
#define VIRTIO_ID_RNG     4
#define VIRTIO_ID_BALLOON 5
#define VIRTIO_ID_SCSI    8
#define VIRTIO_ID_9P      9
#define VIRTIO_ID_GPU     16
#define VIRTIO_ID_INPUT   18
#define VIRTIO_ID_VSOCK   19
#define VIRTIO_ID_SOUND   25
#define VIRTIO_ID_FS      26

/* Device status bits (section 2.1). */
#define VIRTIO_STATUS_ACKNOWLEDGE        0x01
#define VIRTIO_STATUS_DRIVER             0x02
#define VIRTIO_STATUS_DRIVER_OK          0x04
#define VIRTIO_STATUS_FEATURES_OK        0x08
#define VIRTIO_STATUS_DEVICE_NEEDS_RESET 0x40
#define VIRTIO_STATUS_FAILED             0x80

/* Reserved feature bits (section 6). */
#define VIRTIO_F_NOTIFY_ON_EMPTY    24
#define VIRTIO_F_ANY_LAYOUT         27
#define VIRTIO_F_RING_INDIRECT_DESC 28
#define VIRTIO_F_RING_EVENT_IDX     29
#define VIRTIO_F_VERSION_1          32
#define VIRTIO_F_ACCESS_PLATFORM    33

#define VIRTIO_BIT(b) (1ULL << (b))

/* ISR bits. */
#define VIRTIO_ISR_QUEUE  0x01
#define VIRTIO_ISR_CONFIG 0x02

/* Split virtqueue descriptor flags. */
#define VRING_DESC_F_NEXT     1
#define VRING_DESC_F_WRITE    2
#define VRING_DESC_F_INDIRECT 4

#define VRING_AVAIL_F_NO_INTERRUPT 1
#define VRING_USED_F_NO_NOTIFY     1

/* Legacy I/O register block (BAR0). */
#define VIRTIO_LEGACY_HOST_FEATURES  0x00
#define VIRTIO_LEGACY_GUEST_FEATURES 0x04
#define VIRTIO_LEGACY_QUEUE_PFN      0x08
#define VIRTIO_LEGACY_QUEUE_NUM      0x0c
#define VIRTIO_LEGACY_QUEUE_SEL      0x0e
#define VIRTIO_LEGACY_QUEUE_NOTIFY   0x10
#define VIRTIO_LEGACY_STATUS         0x12
#define VIRTIO_LEGACY_ISR            0x13
#define VIRTIO_LEGACY_CONFIG         0x14 /* without MSI-X */
#define VIRTIO_LEGACY_MSIX_CONFIG    0x16 /* with MSI-X: config vector at 14h */
#define VIRTIO_LEGACY_CONFIG_MSIX    0x18 /* ... and the configuration after */
#define VIRTIO_LEGACY_VRING_ALIGN    4096

/* Modern capability types. */
#define VIRTIO_PCI_CAP_COMMON_CFG 1
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2
#define VIRTIO_PCI_CAP_ISR_CFG    3
#define VIRTIO_PCI_CAP_DEVICE_CFG 4
#define VIRTIO_PCI_CAP_PCI_CFG    5

/* Layout of the modern region. */
#define VIRTIO_PCI_MMIO_SIZE      0x4000
#define VIRTIO_PCI_COMMON_OFF     0x0000
#define VIRTIO_PCI_COMMON_LEN     0x0038
#define VIRTIO_PCI_ISR_OFF        0x1000
#define VIRTIO_PCI_ISR_LEN        0x0001
#define VIRTIO_PCI_DEVICE_OFF     0x2000
#define VIRTIO_PCI_DEVICE_LEN     0x1000
#define VIRTIO_PCI_NOTIFY_OFF     0x3000
#define VIRTIO_PCI_NOTIFY_LEN     0x1000
#define VIRTIO_PCI_NOTIFY_MULT    4

/* Where the capability list starts in configuration space. */
#define VIRTIO_PCI_CAP_BASE       0x40

#define VIRTIO_MSI_NO_VECTOR      0xffff

#define VIRTIO_QUEUE_MAX          16

/* MSI-X (opt-in, virtio_msix_enabled): one vector per queue plus one for
   configuration changes; the table and PBA are in the modern BAR, after
   the notification registers. */
#define VIRTIO_MSIX_MAX           (VIRTIO_QUEUE_MAX + 1)
#define VIRTIO_PCI_MSIX_TABLE_OFF 0x3800
#define VIRTIO_PCI_MSIX_PBA_OFF   0x3c00
#define VIRTIO_QUEUE_SIZE_MAX     1024
#define VIRTIO_SG_MAX             1024

typedef struct virtio_queue_t {
    uint16_t size;      /* negotiated size */
    uint16_t max_size;  /* 0 = queue does not exist */
    uint16_t enabled;   /* modern queue_enable */
    uint16_t msix_vector;
    uint64_t desc;
    uint64_t avail;
    uint64_t used;
    uint16_t last_avail_idx;
    uint16_t used_idx;
    /* VIRTIO_F_RING_EVENT_IDX: used_idx at the last interrupt raised. */
    uint16_t signalled_used;
    uint8_t  signalled_used_valid;
} virtio_queue_t;

typedef struct virtio_sg_t {
    uint32_t addr;
    uint32_t len;
} virtio_sg_t;

/* One request popped from a virtqueue: the device-readable ("out") and
   device-writable ("in") parts of the descriptor chain. */
typedef struct virtio_elem_t {
    uint16_t    head;
    uint16_t    out_num;
    uint16_t    in_num;
    uint32_t    out_len; /* total bytes */
    uint32_t    in_len;  /* total bytes */
    virtio_sg_t out[VIRTIO_SG_MAX];
    virtio_sg_t in[VIRTIO_SG_MAX];
} virtio_elem_t;

typedef struct virtio_dev_t virtio_dev_t;

typedef struct virtio_ops_t {
    /* The driver kicked queue `q`. */
    void (*queue_notify)(virtio_dev_t *vdev, int q);
    /* The driver reset the device (status written to 0) or PCI RST#. */
    void (*reset)(virtio_dev_t *vdev);
    /* Called before the driver reads `len` bytes of device configuration
       at `off`, so the device can refresh vdev->config. Optional. */
    void (*config_read)(virtio_dev_t *vdev, uint32_t off, int len);
    /* Called after the driver wrote `len` bytes at `off`. Optional. */
    void (*config_write)(virtio_dev_t *vdev, uint32_t off, int len);
    /* Called after the driver changed the device status. Optional. */
    void (*status_changed)(virtio_dev_t *vdev, uint8_t old_status);
} virtio_ops_t;

struct virtio_dev_t {
    const char         *name;
    uint16_t            type;        /* VIRTIO_ID_* */
    uint16_t            pci_device;  /* PCI device ID */
    uint8_t             revision;    /* 0 transitional, 1 modern */
    uint8_t             legacy;      /* has the legacy I/O BAR */
    uint32_t            class_code;  /* class:subclass:prog-if */
    uint16_t            subsystem;   /* PCI subsystem ID */

    /* Feature negotiation. */
    uint64_t            host_features;
    uint64_t            guest_features;
    uint32_t            dev_feat_sel;
    uint32_t            drv_feat_sel;

    uint8_t             status;
    uint8_t             isr;
    uint8_t             config_generation;
    uint8_t             pad0;
    uint16_t            queue_sel;
    uint16_t            config_msix_vector;
    uint8_t             msix_vectors; /* 0: no MSI-X capability */
    uint32_t            msix_table[VIRTIO_MSIX_MAX][4]; /* addr lo, hi, data, ctrl */
    uint32_t            msix_pba;
    uint16_t            num_queues;
    virtio_queue_t      queues[VIRTIO_QUEUE_MAX];

    /* Device-specific configuration space, little-endian. */
    uint8_t            *config;
    uint32_t            config_len;

    const virtio_ops_t *ops;
    void               *priv; /* the device's own state */

    /* PCI. */
    uint8_t             pci_slot;
    uint8_t             irq_state;
    uint8_t             pci_add_type;
    uint8_t             own_pci;  /* 0: the device owns PCI config space and
                                     forwards to virtio_pci_conf_read/write */
    uint8_t             conf[256];
    uint16_t            io_base;
    uint16_t            io_size;
    uint32_t            mmio_base;
    struct _mem_mapping_ *mmio;
    /* Which BAR holds the modern region (4 normally). */
    uint8_t             mmio_bar;
    uint8_t             io_enabled;

    /* Expansion ROM (BAR at 30h): the image and its length, set by
       virtio_pci_set_rom() before virtio_pci_init(); NULL for none. */
    uint8_t            *rom;
    uint32_t            rom_len;
    uint32_t            rom_size;    /* the BAR's size: a power of two */
    uint32_t            rom_base;
    struct _mem_mapping_ *rom_mapping;
};

#ifdef __cplusplus
extern "C" {
#endif

/* Other peripherals (86box.c). */
extern int virtio_rng_enabled;
extern int virtio_console_enabled;
extern int virtio_balloon_enabled;
extern int virtio_9p_enabled;
extern int virtio_fs_enabled;
extern int virtio_vsock_enabled;
extern int virtio_msix_enabled; /* offer MSI-X (needs an APIC board) */

/* Set up the transport. With own_pci set, the core registers the PCI card
   itself (add_type is a PCI_ADD_* value); otherwise the caller owns the
   configuration space and forwards the capability area (0x40-0xff) and
   the BAR4 registers through virtio_pci_conf_read()/write(). */
extern void     virtio_pci_init(virtio_dev_t *vdev, uint8_t add_type, int own_pci);
extern void     virtio_pci_close(virtio_dev_t *vdev);
/* PCI RST#. */
extern void     virtio_pci_reset(virtio_dev_t *vdev);

extern uint8_t  virtio_pci_conf_read(virtio_dev_t *vdev, int addr);
extern void     virtio_pci_conf_write(virtio_dev_t *vdev, int addr, uint8_t val);
/* For a caller that owns PCI space: (re)map BAR4 and the legacy BAR. */
extern void     virtio_pci_update_mappings(virtio_dev_t *vdev, uint8_t command);

/* Queue setup, called by the device at init. */
extern void     virtio_add_queue(virtio_dev_t *vdev, int q, uint16_t max_size);

/* Is the driver up (DRIVER_OK) and is the queue usable? */
extern int      virtio_queue_ready(virtio_dev_t *vdev, int q);
/* Has the driver negotiated feature `bit`? */
extern int      virtio_has_feature(const virtio_dev_t *vdev, int bit);
/* Is the device operating through the modern (VERSION_1) interface? */
extern int      virtio_is_modern(const virtio_dev_t *vdev);

/* Number of available but not yet popped requests. */
extern int      virtio_queue_pending(virtio_dev_t *vdev, int q);
/* Pop the next request; returns 0 if none (or the chain is malformed). */
extern int      virtio_queue_pop(virtio_dev_t *vdev, int q, virtio_elem_t *elem);
/* Put a popped request back so it is popped again later. */
extern void     virtio_queue_unpop(virtio_dev_t *vdev, int q);
/* Return a request to the driver with `written` bytes written. */
extern void     virtio_queue_push(virtio_dev_t *vdev, int q, const virtio_elem_t *elem, uint32_t written);
/* The same by descriptor head, for requests completed later. */
extern void     virtio_queue_push_head(virtio_dev_t *vdev, int q, uint16_t head, uint32_t written);
/* Raise the queue interrupt unless the driver suppressed it. */
extern void     virtio_queue_notify(virtio_dev_t *vdev, int q);
/* Push and notify. */
extern void     virtio_queue_complete(virtio_dev_t *vdev, int q, const virtio_elem_t *elem, uint32_t written);

/* Signal a configuration change. */
extern void     virtio_config_changed(virtio_dev_t *vdev);
/* Report a fatal device error to the driver. */
extern void     virtio_set_needs_reset(virtio_dev_t *vdev);

/* Copy to/from the scatter/gather lists of a request; return bytes moved. */
extern uint32_t virtio_elem_read(const virtio_elem_t *elem, uint32_t off, void *buf, uint32_t len);
extern uint32_t virtio_elem_write(const virtio_elem_t *elem, uint32_t off, const void *buf, uint32_t len);

/* The same on a bare scatter/gather list. */
extern uint32_t virtio_sg_read(const virtio_sg_t *sg, int num, uint32_t off, void *buf, uint32_t len);
extern uint32_t virtio_sg_write(const virtio_sg_t *sg, int num, uint32_t off, const void *buf, uint32_t len);

/* Little-endian accessors for the device configuration. */
static inline void
virtio_config_set16(virtio_dev_t *vdev, uint32_t off, uint16_t v)
{
    vdev->config[off]     = v & 0xff;
    vdev->config[off + 1] = v >> 8;
}

static inline void
virtio_config_set32(virtio_dev_t *vdev, uint32_t off, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        vdev->config[off + i] = (v >> (i * 8)) & 0xff;
}

static inline void
virtio_config_set64(virtio_dev_t *vdev, uint32_t off, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        vdev->config[off + i] = (v >> (i * 8)) & 0xff;
}

static inline uint32_t
virtio_config_get32(const virtio_dev_t *vdev, uint32_t off)
{
    return vdev->config[off] | (vdev->config[off + 1] << 8) |
           (vdev->config[off + 2] << 16) | ((uint32_t) vdev->config[off + 3] << 24);
}

/* The virtio-gpu half of the VirtIO VGA card (vid_virtio_gpu.c). */
typedef struct virtio_gpu_t virtio_gpu_t;
struct svga_t;
extern virtio_gpu_t *virtio_gpu_init(struct svga_t *svga, const char *name, int pref_w, int pref_h, int virgl);
extern void          virtio_gpu_reset(virtio_gpu_t *gpu);
extern void          virtio_gpu_close(virtio_gpu_t *gpu);
extern virtio_dev_t *virtio_gpu_vdev(virtio_gpu_t *gpu);
/* Is a resource on the scanout, and of what size? */
extern int           virtio_gpu_scanout_active(virtio_gpu_t *gpu, int *w, int *h);
extern void          virtio_gpu_hwcursor_draw(struct svga_t *svga, int displine);

/* Give the device the boot ROM `fn` (from the ROM directory) as an
   expansion ROM BAR, if `enable`; without the file, the device has none. */
extern void     virtio_pci_set_rom(virtio_dev_t *vdev, const char *fn, int enable);

/* The boot ROMs, built from src/device/virtio_rom/ (see mkrom.py). */
#define VIRTIO_BLK_ROM_PATH  "roms/hdd/virtio/virtio_blk.bin"
#define VIRTIO_SCSI_ROM_PATH "roms/hdd/virtio/virtio_scsi.bin"

/* The memory balloon (virtio_balloon.c), for the automation socket. Pages
   are 4 KB. */
#define VIRTIO_BALLOON_S_NR 16 /* statistics tags kept (VIRTIO_BALLOON_S_*) */
typedef struct virtio_balloon_info_t {
    uint32_t target;   /* pages the host asks for */
    uint32_t actual;   /* pages the driver says it has given */
    uint32_t inflated; /* pages handed over on the inflate queue, net */
    int      driver;   /* the driver is up */
    uint32_t stats_valid; /* bit n: stats[n] was reported */
    uint32_t stats_count; /* statistics reports received */
    uint64_t stats[VIRTIO_BALLOON_S_NR];
} virtio_balloon_info_t;
extern int virtio_balloon_query(virtio_balloon_info_t *info);
extern int virtio_balloon_set_target(uint32_t pages);

#ifdef EMU_DEVICE_H
extern const device_t virtio_balloon_device;
#ifdef VIRTIO_HOST_POSIX
extern const device_t virtio_9p_device;
extern const device_t virtio_fs_device;
extern const device_t virtio_vsock_device;
#endif
extern const device_t virtio_net_device;
extern const device_t virtio_blk_device;
extern const device_t virtio_scsi_device;
extern const device_t virtio_vga_device;
extern const device_t virtio_snd_device;
extern const device_t virtio_input_mouse_device;
extern const device_t virtio_input_tablet_device;
extern const device_t virtio_input_keyboard_device;
extern const device_t virtio_rng_device;
extern const device_t virtio_console_device;
#endif

#ifdef __cplusplus
}
#endif

#endif /*EMU_VIRTIO_H*/
