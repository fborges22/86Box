/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO input devices (VirtIO 1.2, section 5.8): a relative
 *          mouse, an absolute tablet and a keyboard. Each is its own PCI
 *          function; the mouse and the tablet can add the keyboard.
 *
 *          Queue 0 carries events (evdev type/code/value) to the driver,
 *          queue 1 takes status events (LEDs) from it, which are consumed.
 *          Events wait in a small ring until the driver posts buffers.
 *
 *          The keyboard takes the host keys only while its driver is up
 *          (DRIVER_OK): before that, and after a reset, the keys go to the
 *          machine's own keyboard as usual, so the BIOS and boot loaders
 *          still work.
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
#include <86box/timer.h>
#include <86box/device.h>
#include <86box/thread.h>
#include <86box/keyboard.h>
#include <86box/mouse.h>
#include <86box/video.h>
#include <86box/plat_unused.h>
#include <86box/virtio.h>

/* Configuration selectors. */
#define VIRTIO_INPUT_CFG_UNSET     0x00
#define VIRTIO_INPUT_CFG_ID_NAME   0x01
#define VIRTIO_INPUT_CFG_ID_SERIAL 0x02
#define VIRTIO_INPUT_CFG_ID_DEVIDS 0x03
#define VIRTIO_INPUT_CFG_PROP_BITS 0x10
#define VIRTIO_INPUT_CFG_EV_BITS   0x11
#define VIRTIO_INPUT_CFG_ABS_INFO  0x12

#define CFG_SELECT 0
#define CFG_SUBSEL 1
#define CFG_SIZE   2
#define CFG_U      8
#define CFG_LEN    (8 + 128)

/* evdev. */
#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_REL 0x02
#define EV_ABS 0x03
#define EV_REP 0x14
#define EV_LED 0x11

#define SYN_REPORT 0
#define REL_X      0x00
#define REL_Y      0x01
#define REL_HWHEEL 0x06
#define REL_WHEEL  0x08
#define ABS_X      0x00
#define ABS_Y      0x01
#define BTN_LEFT   0x110
#define BTN_RIGHT  0x111
#define BTN_MIDDLE 0x112
#define BTN_SIDE   0x113
#define BTN_EXTRA  0x114
#define LED_NUML   0x00
#define LED_CAPSL  0x01
#define LED_SCROLLL 0x02
#define INPUT_PROP_POINTER 0x00
#define BUS_VIRTUAL 0x06

#define INPUT_ABS_MAX  32767
#define INPUT_RING     512
#define INPUT_POLL_US  10000.0

enum {
    VI_MOUSE = 0,
    VI_TABLET,
    VI_KEYBOARD
};

typedef struct input_event_t {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} input_event_t;

typedef struct virtio_input_t {
    virtio_dev_t   vdev;
    int            kind;
    uint8_t        config[CFG_LEN];
    virtio_elem_t *elem;
    pc_timer_t     timer;

    /* Events not yet delivered. */
    input_event_t  ring[INPUT_RING];
    int            ring_first;
    int            ring_count;

    /* Pointer state. */
    int            buttons;
    uint16_t       abs_x;
    uint16_t       abs_y;

    /* Keyboard: host keys arrive on the GUI thread. */
    mutex_t       *lock;
    input_event_t  keys[INPUT_RING];
    int            keys_count;
    int            hooked;
} virtio_input_t;

/* Linux key codes of the set 1 scan codes 0x80 - 0xff (prefixed with E0),
   0 where none. The plain codes 01-58 are the same numbers. */
static const uint8_t ext_keys[128] = {
    [0x10] = 165, /* previous song */
    [0x19] = 163, /* next song */
    [0x1c] = 96,  /* KP enter */
    [0x1d] = 97,  /* right ctrl */
    [0x20] = 113, /* mute */
    [0x21] = 140, /* calculator */
    [0x22] = 164, /* play/pause */
    [0x24] = 166, /* stop */
    [0x2e] = 114, /* volume down */
    [0x30] = 115, /* volume up */
    [0x32] = 172, /* www home */
    [0x35] = 98,  /* KP / */
    [0x37] = 99,  /* sysrq */
    [0x38] = 100, /* right alt */
    [0x45] = 119, /* pause */
    [0x46] = 119, /* break */
    [0x47] = 102, /* home */
    [0x48] = 103, /* up */
    [0x49] = 104, /* page up */
    [0x4b] = 105, /* left */
    [0x4d] = 106, /* right */
    [0x4f] = 107, /* end */
    [0x50] = 108, /* down */
    [0x51] = 109, /* page down */
    [0x52] = 110, /* insert */
    [0x53] = 111, /* delete */
    [0x5b] = 125, /* left meta */
    [0x5c] = 126, /* right meta */
    [0x5d] = 127, /* compose */
    [0x5e] = 116, /* power */
    [0x5f] = 142, /* sleep */
    [0x63] = 143, /* wake */
};

static uint16_t
scan_to_key(uint16_t scan)
{
    if (scan & 0x100)
        return ext_keys[scan & 0x7f];

    if ((scan >= 0x01) && (scan <= 0x58))
        return scan;

    switch (scan) {
        case 0x70:
            return 93; /* katakana/hiragana */
        case 0x73:
            return 89; /* ro */
        case 0x79:
            return 92; /* henkan */
        case 0x7b:
            return 94; /* muhenkan */
        case 0x7d:
            return 124; /* yen */
        default:
            return 0;
    }
}

/* ---------------------------------------------------------------------------
 * Event delivery.
 * ------------------------------------------------------------------------- */

static void
input_queue_event(virtio_input_t *dev, uint16_t type, uint16_t code, uint32_t value)
{
    input_event_t *ev;

    if (dev->ring_count >= INPUT_RING) {
        /* Full: drop the oldest. */
        dev->ring_first = (dev->ring_first + 1) % INPUT_RING;
        dev->ring_count--;
    }

    ev        = &dev->ring[(dev->ring_first + dev->ring_count) % INPUT_RING];
    ev->type  = type;
    ev->code  = code;
    ev->value = value;
    dev->ring_count++;
}

static void
input_flush(virtio_input_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;
    int           done = 0;

    if (!(vdev->status & VIRTIO_STATUS_DRIVER_OK)) {
        dev->ring_count = 0;
        return;
    }

    while (dev->ring_count && virtio_queue_pop(vdev, 0, dev->elem)) {
        const input_event_t *ev = &dev->ring[dev->ring_first];
        uint8_t              raw[8];

        raw[0] = ev->type & 0xff;
        raw[1] = ev->type >> 8;
        raw[2] = ev->code & 0xff;
        raw[3] = ev->code >> 8;
        raw[4] = ev->value & 0xff;
        raw[5] = (ev->value >> 8) & 0xff;
        raw[6] = (ev->value >> 16) & 0xff;
        raw[7] = ev->value >> 24;

        virtio_elem_write(dev->elem, 0, raw, 8);
        virtio_queue_push(vdev, 0, dev->elem, 8);
        dev->ring_first = (dev->ring_first + 1) % INPUT_RING;
        dev->ring_count--;
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, 0);
}

/* ---------------------------------------------------------------------------
 * Sampling the host.
 * ------------------------------------------------------------------------- */

static void
input_buttons(virtio_input_t *dev, int b)
{
    static const uint16_t codes[5] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA };

    for (int i = 0; i < 5; i++) {
        if ((b ^ dev->buttons) & (1 << i))
            input_queue_event(dev, EV_KEY, codes[i], !!(b & (1 << i)));
    }

    dev->buttons = b;
}

static uint16_t
input_axis(double a)
{
    if (!(a > 0.0))
        a = 0.0;
    if (a > 1.0)
        a = 1.0;

    return (uint16_t) (a * INPUT_ABS_MAX + 0.5);
}

static void
input_sample_mouse(virtio_input_t *dev)
{
    int dx = 0;
    int dy = 0;
    int dz = 0;
    int ox;
    int oy;
    int b;
    int before = dev->ring_count;

    if (mouse_input_mode != 0)
        return;

    mouse_subtract_coords(&dx, &dy, &ox, &oy, -32768, 32767, 0, 0);
    mouse_subtract_z(&dz, -127, 127, 0);
    b = mouse_get_buttons_ex() & 0x1f;

    if (dx)
        input_queue_event(dev, EV_REL, REL_X, (uint32_t) dx);
    if (dy)
        input_queue_event(dev, EV_REL, REL_Y, (uint32_t) dy);
    if (dz)
        input_queue_event(dev, EV_REL, REL_WHEEL, (uint32_t) dz);
    input_buttons(dev, b);

    if (dev->ring_count != before)
        input_queue_event(dev, EV_SYN, SYN_REPORT, 0);
}

static void
input_sample_tablet(virtio_input_t *dev)
{
    const monitor_t *m;
    double           x;
    double           y;
    uint16_t         vx;
    uint16_t         vy;
    int              dz     = 0;
    int              b;
    int              before = dev->ring_count;

    if (mouse_input_mode < 1)
        return;

    mouse_get_abs_coords(&x, &y);

    if ((mouse_tablet_in_proximity > 0) && (mouse_tablet_in_proximity <= MONITORS_NUM))
        m = &monitors[mouse_tablet_in_proximity - 1];
    else
        m = &monitors[0];

    /* With overscan, the guest screen is the inner part of the image. */
    if (enable_overscan && (m->mon_xsize > 0) && (m->mon_ysize > 0)) {
        x = (x * (m->mon_xsize + m->mon_overscan_x) - (m->mon_overscan_x / 2.0)) / m->mon_xsize;
        y = (y * (m->mon_ysize + m->mon_overscan_y) - (m->mon_overscan_y / 2.0)) / m->mon_ysize;
    }

    vx = input_axis(x);
    vy = input_axis(y);
    b  = tablet_get_buttons_ex() | tablet_take_pressed();
    mouse_subtract_z(&dz, -127, 127, 0);

    if (vx != dev->abs_x)
        input_queue_event(dev, EV_ABS, ABS_X, vx);
    if (vy != dev->abs_y)
        input_queue_event(dev, EV_ABS, ABS_Y, vy);
    dev->abs_x = vx;
    dev->abs_y = vy;
    if (dz)
        input_queue_event(dev, EV_REL, REL_WHEEL, (uint32_t) dz);
    input_buttons(dev, b & 0x1f);

    if (dev->ring_count != before)
        input_queue_event(dev, EV_SYN, SYN_REPORT, 0);
}

static void
input_sample_keyboard(virtio_input_t *dev)
{
    input_event_t keys[INPUT_RING];
    int           n;

    thread_wait_mutex(dev->lock);
    n = dev->keys_count;
    memcpy(keys, dev->keys, n * sizeof(input_event_t));
    dev->keys_count = 0;
    thread_release_mutex(dev->lock);

    for (int i = 0; i < n; i++) {
        input_queue_event(dev, EV_KEY, keys[i].code, keys[i].value);
        input_queue_event(dev, EV_SYN, SYN_REPORT, 0);
    }
}

static void
input_timer(void *priv)
{
    virtio_input_t *dev = (virtio_input_t *) priv;

    timer_on_auto(&dev->timer, INPUT_POLL_US);

    if (!(dev->vdev.status & VIRTIO_STATUS_DRIVER_OK))
        return;

    switch (dev->kind) {
        case VI_MOUSE:
            input_sample_mouse(dev);
            break;
        case VI_TABLET:
            input_sample_tablet(dev);
            break;
        default:
            input_sample_keyboard(dev);
            break;
    }

    input_flush(dev);
}

static void
input_host_key(uint16_t scan, int down, void *priv)
{
    virtio_input_t *dev  = (virtio_input_t *) priv;
    uint16_t        code = scan_to_key(scan);

    if (code == 0)
        return;

    thread_wait_mutex(dev->lock);
    if (dev->keys_count < INPUT_RING) {
        dev->keys[dev->keys_count].type  = EV_KEY;
        dev->keys[dev->keys_count].code  = code;
        dev->keys[dev->keys_count].value = down ? 1 : 0;
        dev->keys_count++;
    }
    thread_release_mutex(dev->lock);
}

static void
input_keyboard_hook(virtio_input_t *dev, int on)
{
    if ((dev->kind != VI_KEYBOARD) || (dev->hooked == on))
        return;

    if (on) {
        keyboard_all_up();
        keyboard_set_input_handler(input_host_key, dev);
    } else
        keyboard_set_input_handler(NULL, NULL);

    dev->hooked = on;
}

/* ---------------------------------------------------------------------------
 * Configuration space.
 * ------------------------------------------------------------------------- */

static void
cfg_bit(uint8_t *u, int bit, int *size)
{
    u[bit >> 3] |= 1 << (bit & 7);
    if (((bit >> 3) + 1) > *size)
        *size = (bit >> 3) + 1;
}

static void
input_update_config(virtio_input_t *dev)
{
    uint8_t  sel  = dev->config[CFG_SELECT];
    uint8_t  sub  = dev->config[CFG_SUBSEL];
    uint8_t *u    = &dev->config[CFG_U];
    int      size = 0;

    memset(u, 0x00, 128);

    switch (sel) {
        case VIRTIO_INPUT_CFG_ID_NAME: {
            static const char *names[] = { "86Box VirtIO Mouse", "86Box VirtIO Tablet", "86Box VirtIO Keyboard" };

            if (sub == 0) {
                size = (int) strlen(names[dev->kind]);
                memcpy(u, names[dev->kind], size);
            }
            break;
        }
        case VIRTIO_INPUT_CFG_ID_SERIAL:
            if (sub == 0) {
                size = 4;
                memcpy(u, "0001", 4);
            }
            break;
        case VIRTIO_INPUT_CFG_ID_DEVIDS:
            if (sub == 0) {
                u[0] = BUS_VIRTUAL;
                u[2] = VIRTIO_PCI_VENDOR_ID & 0xff;
                u[3] = VIRTIO_PCI_VENDOR_ID >> 8;
                u[4] = dev->kind + 1;
                u[6] = 1;
                size = 8;
            }
            break;
        case VIRTIO_INPUT_CFG_PROP_BITS:
            if ((sub == 0) && (dev->kind == VI_TABLET)) {
                /* Nothing special: a plain absolute pointer. */
                size = 0;
            }
            break;
        case VIRTIO_INPUT_CFG_EV_BITS:
            switch (sub) {
                case EV_KEY:
                    if (dev->kind == VI_KEYBOARD) {
                        for (int k = 1; k <= 0x58; k++)
                            cfg_bit(u, k, &size);
                        for (int k = 0; k < 128; k++) {
                            if (ext_keys[k])
                                cfg_bit(u, ext_keys[k], &size);
                        }
                        cfg_bit(u, 89, &size);
                        cfg_bit(u, 92, &size);
                        cfg_bit(u, 93, &size);
                        cfg_bit(u, 94, &size);
                        cfg_bit(u, 124, &size);
                    } else {
                        for (int k = BTN_LEFT; k <= BTN_EXTRA; k++)
                            cfg_bit(u, k, &size);
                    }
                    break;
                case EV_REL:
                    if (dev->kind == VI_MOUSE) {
                        cfg_bit(u, REL_X, &size);
                        cfg_bit(u, REL_Y, &size);
                    }
                    if (dev->kind != VI_KEYBOARD)
                        cfg_bit(u, REL_WHEEL, &size);
                    break;
                case EV_ABS:
                    if (dev->kind == VI_TABLET) {
                        cfg_bit(u, ABS_X, &size);
                        cfg_bit(u, ABS_Y, &size);
                    }
                    break;
                case EV_LED:
                    if (dev->kind == VI_KEYBOARD) {
                        cfg_bit(u, LED_NUML, &size);
                        cfg_bit(u, LED_CAPSL, &size);
                        cfg_bit(u, LED_SCROLLL, &size);
                    }
                    break;
                default:
                    break;
            }
            break;
        case VIRTIO_INPUT_CFG_ABS_INFO:
            if ((dev->kind == VI_TABLET) && ((sub == ABS_X) || (sub == ABS_Y))) {
                /* min 0, max INPUT_ABS_MAX, fuzz 0, flat 0, res 0 */
                u[4] = INPUT_ABS_MAX & 0xff;
                u[5] = INPUT_ABS_MAX >> 8;
                size = 20;
            }
            break;
        default:
            break;
    }

    dev->config[CFG_SIZE] = size;
}

static void
input_config_write(virtio_dev_t *vdev, uint32_t off, UNUSED(int len))
{
    virtio_input_t *dev = (virtio_input_t *) vdev->priv;

    if (off <= CFG_SUBSEL)
        input_update_config(dev);
}

static void
input_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_input_t *dev  = (virtio_input_t *) vdev->priv;
    int             done = 0;

    if (q == 0) {
        input_flush(dev);
        return;
    }

    /* Status queue: LED changes and the like, consumed. */
    while (virtio_queue_pop(vdev, 1, dev->elem)) {
        virtio_queue_push(vdev, 1, dev->elem, 0);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, 1);
}

static void
input_status_changed(virtio_dev_t *vdev, UNUSED(uint8_t old))
{
    virtio_input_t *dev = (virtio_input_t *) vdev->priv;

    input_keyboard_hook(dev, !!(vdev->status & VIRTIO_STATUS_DRIVER_OK));
}

static void
input_reset_cb(virtio_dev_t *vdev)
{
    virtio_input_t *dev = (virtio_input_t *) vdev->priv;

    input_keyboard_hook(dev, 0);
    dev->ring_first = dev->ring_count = 0;
    dev->buttons                      = 0;
    dev->abs_x = dev->abs_y           = 0xffff;
    if (dev->lock) {
        thread_wait_mutex(dev->lock);
        dev->keys_count = 0;
        thread_release_mutex(dev->lock);
    }
    memset(dev->config, 0x00, sizeof(dev->config));
}

static const virtio_ops_t virtio_input_ops = {
    .queue_notify   = input_queue_notify,
    .reset          = input_reset_cb,
    .config_read    = NULL,
    .config_write   = input_config_write,
    .status_changed = input_status_changed
};

/* ---------------------------------------------------------------------------
 * Devices.
 * ------------------------------------------------------------------------- */

extern const device_t virtio_input_keyboard_device;

static void *
virtio_input_init(const device_t *info)
{
    virtio_input_t *dev = calloc(1, sizeof(virtio_input_t));

    dev->kind = (int) info->local;
    dev->elem = calloc(1, sizeof(virtio_elem_t));
    if (dev->kind == VI_KEYBOARD)
        dev->lock = thread_create_mutex();

    dev->vdev.name       = info->name;
    dev->vdev.type       = VIRTIO_ID_INPUT;
    dev->vdev.legacy     = 0;
    dev->vdev.class_code = (dev->kind == VI_KEYBOARD) ? 0x090000 : 0x090200; /* input: keyboard / mouse */
    dev->vdev.config     = dev->config;
    dev->vdev.config_len = CFG_LEN;
    dev->vdev.ops        = &virtio_input_ops;
    dev->vdev.priv       = dev;

    virtio_add_queue(&dev->vdev, 0, 64);
    virtio_add_queue(&dev->vdev, 1, 64);

    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    timer_add(&dev->timer, input_timer, dev, 0);
    timer_on_auto(&dev->timer, INPUT_POLL_US);

    if (dev->kind != VI_KEYBOARD) {
        mouse_set_buttons(3);
        if (device_get_config_int("keyboard"))
            device_add(&virtio_input_keyboard_device);
    }

    return dev;
}

static void
virtio_input_close(void *priv)
{
    virtio_input_t *dev = (virtio_input_t *) priv;

    input_keyboard_hook(dev, 0);
    timer_stop(&dev->timer);
    virtio_pci_close(&dev->vdev);
    if (dev->lock)
        thread_close_mutex(dev->lock);
    free(dev->elem);
    free(dev);
}

static void
virtio_input_reset(void *priv)
{
    virtio_input_t *dev = (virtio_input_t *) priv;

    virtio_pci_reset(&dev->vdev);
}

// clang-format off
static const device_config_t virtio_input_config[] = {
    {
        .name           = "keyboard",
        .description    = "Add a VirtIO keyboard",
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

const device_t virtio_input_mouse_device = {
    .name          = "VirtIO Mouse",
    .internal_name = "virtio_mouse",
    .flags         = DEVICE_PCI,
    .local         = VI_MOUSE,
    .init          = virtio_input_init,
    .close         = virtio_input_close,
    .reset         = virtio_input_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = virtio_input_config
};

const device_t virtio_input_tablet_device = {
    .name          = "VirtIO Tablet",
    .internal_name = "virtio_tablet",
    .flags         = DEVICE_PCI,
    .local         = VI_TABLET,
    .init          = virtio_input_init,
    .close         = virtio_input_close,
    .reset         = virtio_input_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = virtio_input_config
};

const device_t virtio_input_keyboard_device = {
    .name          = "VirtIO Keyboard",
    .internal_name = "virtio_keyboard",
    .flags         = DEVICE_PCI,
    .local         = VI_KEYBOARD,
    .init          = virtio_input_init,
    .close         = virtio_input_close,
    .reset         = virtio_input_reset,
    .available     = NULL,
    .speed_changed = NULL,
    .force_redraw  = NULL,
    .config        = NULL
};
