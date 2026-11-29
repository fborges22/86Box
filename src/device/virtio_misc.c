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
 *          - Console device (section 5.3), single port: queue 0 receives,
 *            queue 1 transmits. The host side is one of the COM port
 *            character devices (virtual console, named pipe, host serial
 *            port, automation socket): the guest's output goes to it and
 *            its input fills the receive buffers. Without one, the output
 *            goes to the configured file, or to the 86Box log, and nothing
 *            is received. Every character written to the emerg_wr
 *            configuration register (VIRTIO_CONSOLE_F_EMERG_WRITE, usable
 *            before any queue is set up, which helps when bringing up a
 *            driver) is output too.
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
#include <86box/timer.h>
#include <86box/char.h>
#include <86box/ini.h>
#include <86box/config.h>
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
#define VIRTIO_CONSOLE_F_MULTIPORT   1
#define VIRTIO_CONSOLE_F_EMERG_WRITE 2

/* Multiport control messages (5.3.6.2): id (le32), event, value (le16). */
#define CON_DEVICE_READY 0
#define CON_DEVICE_ADD   1
#define CON_PORT_READY   3
#define CON_CONSOLE_PORT 4
#define CON_PORT_OPEN    6
#define CON_PORT_NAME    7

#define CON_Q_RX   0 /* port 0 */
#define CON_Q_TX   1
#define CON_Q_C_RX 2 /* control, device to driver */
#define CON_Q_C_TX 3 /* control, driver to device */

#define CON_PORT_NAME_STR "org.86box.console"
#define CON_CTRL_MAX      8

#define CON_CFG_COLS     0
#define CON_CFG_ROWS     2
#define CON_CFG_MAXPORTS 4
#define CON_CFG_EMERG    8
#define CON_CFG_LEN      12

/* How often the backend is polled for input, in emulated microseconds. */
#define CON_POLL_US      1000.0

/* The backends, by the "backend" option's value: the character devices of
   the COM ports. */
static const char *const console_backends[] = {
    NULL,                 /* 0: none, output to the file or the log */
    "stdio",              /* 1: virtual console */
    "pipe",               /* 2: named pipe */
    "serial_passthrough", /* 3: host serial port */
    "automation"          /* 4: automation socket */
};
#define CON_BACKENDS ((int) (sizeof(console_backends) / sizeof(console_backends[0])))

typedef struct virtio_console_t {
    virtio_dev_t   vdev;
    uint8_t        config[CON_CFG_LEN];
    FILE          *fp;
    virtio_elem_t *elem;
    char_port_t    port; /* the backend, when one is attached */
    pc_timer_t     timer;
    char           line[256];
    int            line_len;
    /* Multiport: control messages waiting for driver buffers. */
    struct {
        uint16_t event;
        uint16_t value;
    }              ctrl[CON_CTRL_MAX];
    int            ctrl_count;
    int            guest_open; /* the guest has the port open (multiport) */
    uint8_t        buf[4096];
} virtio_console_t;

static int
console_has_backend(const virtio_console_t *dev)
{
    return dev->port.attached && (dev->port.chardev.write != NULL);
}

static void
console_out(virtio_console_t *dev, const uint8_t *p, uint32_t len)
{
    if (console_has_backend(dev)) {
        /* The backends take what they can; a few tries, then drop. */
        for (int tries = 0; (len > 0) && (tries < 16); tries++) {
            size_t n = dev->port.chardev.write((uint8_t *) p, len, dev->port.chardev.priv);

            p += n;
            len -= (uint32_t) n;
        }
        return;
    }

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

/* Input: fill receive buffers with what the backend has, one buffer per
   poll at most per available buffer, and only take from the backend what
   a buffer can hold, so nothing is read and then lost. */
static void
console_rx(virtio_console_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;
    int           done = 0;

    if (!dev->port.attached || (dev->port.chardev.read == NULL))
        return;

    while (virtio_queue_pop(vdev, 0, dev->elem)) {
        uint32_t room = dev->elem->in_len;
        uint32_t got  = 0;

        if (room > sizeof(dev->buf))
            room = sizeof(dev->buf);

        while (got < room) {
            size_t n = dev->port.chardev.read(dev->buf + got, room - got, dev->port.chardev.priv);

            if (n == 0)
                break;
            got += (uint32_t) n;
        }

        if (got == 0) {
            virtio_queue_unpop(vdev, 0);
            break;
        }

        virtio_elem_write(dev->elem, 0, dev->buf, got);
        virtio_queue_push(vdev, 0, dev->elem, got);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, 0);
}

static void
console_timer(void *priv)
{
    virtio_console_t *dev = (virtio_console_t *) priv;

    console_rx(dev);
    timer_on_auto(&dev->timer, CON_POLL_US);
}

/* Multiport control (only when the driver took VIRTIO_CONSOLE_F_MULTIPORT):
   one port, port 0, announced when the driver says it is ready, named,
   opened on the host's side, and marked as the console port, so that
   Linux makes it hvc0 as without multiport; the Windows driver needs
   multiport to create its port at all. */
static void
console_ctrl_queue(virtio_console_t *dev, uint16_t event, uint16_t value)
{
    if (dev->ctrl_count < CON_CTRL_MAX) {
        dev->ctrl[dev->ctrl_count].event = event;
        dev->ctrl[dev->ctrl_count].value = value;
        dev->ctrl_count++;
    }
}

static void
console_ctrl_send(virtio_console_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;
    int           sent = 0;

    while (dev->ctrl_count && virtio_queue_pop(vdev, CON_Q_C_RX, dev->elem)) {
        uint8_t  m[8 + sizeof(CON_PORT_NAME_STR)];
        uint32_t len = 8;
        uint16_t ev  = dev->ctrl[0].event;
        uint16_t val = dev->ctrl[0].value;

        memset(m, 0, sizeof(m));
        m[4] = ev & 0xff;
        m[5] = ev >> 8;
        m[6] = val & 0xff;
        m[7] = val >> 8;
        if (ev == CON_PORT_NAME) {
            /* The name follows the header, NUL-terminated. */
            memcpy(m + 8, CON_PORT_NAME_STR, sizeof(CON_PORT_NAME_STR));
            len += sizeof(CON_PORT_NAME_STR);
        }

        virtio_queue_push(vdev, CON_Q_C_RX, dev->elem, virtio_elem_write(dev->elem, 0, m, len));
        memmove(&dev->ctrl[0], &dev->ctrl[1], (dev->ctrl_count - 1) * sizeof(dev->ctrl[0]));
        dev->ctrl_count--;
        sent++;
    }

    if (sent)
        virtio_queue_notify(vdev, CON_Q_C_RX);
}

static void
console_ctrl_in(virtio_console_t *dev)
{
    virtio_dev_t *vdev = &dev->vdev;
    int           done = 0;

    while (virtio_queue_pop(vdev, CON_Q_C_TX, dev->elem)) {
        uint8_t  m[8];
        uint32_t id;
        uint16_t ev;
        uint16_t val;

        if (virtio_elem_read(dev->elem, 0, m, 8) == 8) {
            id  = m[0] | (m[1] << 8) | (m[2] << 16) | ((uint32_t) m[3] << 24);
            ev  = m[4] | (m[5] << 8);
            val = m[6] | (m[7] << 8);

            if ((ev == CON_DEVICE_READY) && val)
                console_ctrl_queue(dev, CON_DEVICE_ADD, 0);
            else if ((ev == CON_PORT_READY) && (id == 0) && val) {
                console_ctrl_queue(dev, CON_CONSOLE_PORT, 1);
                console_ctrl_queue(dev, CON_PORT_NAME, 1);
                console_ctrl_queue(dev, CON_PORT_OPEN, 1); /* the host is there */
            } else if ((ev == CON_PORT_OPEN) && (id == 0))
                dev->guest_open = !!val;
        }

        virtio_queue_push(vdev, CON_Q_C_TX, dev->elem, 0);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, CON_Q_C_TX);
    console_ctrl_send(dev);
}

static void
virtio_console_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_console_t *dev  = (virtio_console_t *) vdev->priv;
    int               done = 0;

    if (q == CON_Q_C_TX) {
        console_ctrl_in(dev);
        return;
    }
    if (q == CON_Q_C_RX) {
        console_ctrl_send(dev);
        return;
    }

    if (q == 0) {
        /* New receive buffers: hand over anything waiting right away. */
        console_rx(dev);
        return;
    }

    if (q != 1)
        return;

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

static void
virtio_console_dev_reset(virtio_dev_t *vdev)
{
    virtio_console_t *dev = (virtio_console_t *) vdev->priv;

    dev->ctrl_count = 0;
    dev->guest_open = 0;
}

static const virtio_ops_t virtio_console_ops = {
    .queue_notify = virtio_console_queue_notify,
    .reset        = virtio_console_dev_reset,
    .config_write = virtio_console_config_write
};

/* Attach the backend: a COM port character device, with its settings in
   its own section ("<device name> #<SERIAL_MAX + 1>"); "path", when given
   here, is copied there for the backends that take one. */
static void
console_attach_backend(virtio_console_t *dev, int backend, const char *path)
{
    const device_t *cdev;
    int             id;
    char            section[256];

    if ((backend <= 0) || (backend >= CON_BACKENDS))
        return;

    id = char_get_from_internal_name(console_backends[backend], DEVICE_COM);
    if (id <= 0) {
        warning("VirtIO console: backend \"%s\" is not available in this build\n", console_backends[backend]);
        return;
    }
    cdev = char_get_device(id);

    if ((path != NULL) && (path[0] != '\0')) {
        snprintf(section, sizeof(section), "%s #%i", cdev->name, SERIAL_MAX + 1);
        config_set_string(section, "path", path);
    }

    dev->port.type = CHAR_PORT_COM;
    snprintf(dev->port.name, sizeof(dev->port.name), "VirtIO console");
    /* Line settings for the backends that look at them: 8N1, no baud rate
       (the automation socket then gives input at once). */
    dev->port.com.baud      = 0; /* no pacing */
    dev->port.com.data_bits = 8;
    dev->port.com.parity    = 0;
    dev->port.com.stop_bits = 1;
    char_init(&dev->port, cdev, SERIAL_MAX + 1);

    if (dev->port.attached && dev->port.chardev.control)
        dev->port.chardev.control(CHAR_COM_DTR | CHAR_COM_RTS, dev->port.chardev.priv);
}

static void *
virtio_console_init(const device_t *info)
{
    virtio_console_t *dev = calloc(1, sizeof(virtio_console_t));
    const char       *fn  = device_get_config_string("output");

    dev->elem = calloc(1, sizeof(virtio_elem_t));

    console_attach_backend(dev, device_get_config_int("backend"), device_get_config_string("path"));

    if (!console_has_backend(dev) && (fn != NULL) && (fn[0] != '\0')) {
        dev->fp = plat_fopen(fn, "ab");
        if (dev->fp == NULL)
            warning("VirtIO console: could not open \"%s\"\n", fn);
    }

    dev->vdev.name          = info->name;
    dev->vdev.type          = VIRTIO_ID_CONSOLE;
    dev->vdev.legacy        = 1;
    dev->vdev.class_code    = 0x078000; /* other communications controller */
    dev->vdev.host_features = VIRTIO_BIT(VIRTIO_CONSOLE_F_SIZE) | VIRTIO_BIT(VIRTIO_CONSOLE_F_MULTIPORT) |
                              VIRTIO_BIT(VIRTIO_CONSOLE_F_EMERG_WRITE);
    dev->vdev.config        = dev->config;
    dev->vdev.config_len    = CON_CFG_LEN;
    dev->vdev.ops           = &virtio_console_ops;
    dev->vdev.priv          = dev;

    virtio_config_set16(&dev->vdev, CON_CFG_COLS, 80);
    virtio_config_set16(&dev->vdev, CON_CFG_ROWS, 25);
    virtio_config_set32(&dev->vdev, CON_CFG_MAXPORTS, 1);

    virtio_add_queue(&dev->vdev, CON_Q_RX, 64);
    virtio_add_queue(&dev->vdev, CON_Q_TX, 64);
    virtio_add_queue(&dev->vdev, CON_Q_C_RX, 32);
    virtio_add_queue(&dev->vdev, CON_Q_C_TX, 32);
    virtio_pci_init(&dev->vdev, PCI_ADD_NORMAL, 1);

    if (dev->port.attached) {
        timer_add(&dev->timer, console_timer, dev, 0);
        timer_on_auto(&dev->timer, CON_POLL_US);
    }

    return dev;
}

static void
virtio_console_close(void *priv)
{
    virtio_console_t *dev = (virtio_console_t *) priv;

    if (dev->line_len && !console_has_backend(dev) && (dev->fp == NULL))
        console_out(dev, (const uint8_t *) "\n", 1);
    if (dev->port.attached)
        timer_stop(&dev->timer);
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
    {
        .name           = "backend",
        .description    = "Host connection",
        .type           = CONFIG_SELECTION,
        .default_string = NULL,
        .default_int    = 0,
        .file_filter    = NULL,
        .spinner        = { 0 },
        .selection      = {
            { .description = "None (output to the file or the log)", .value = 0 },
            { .description = "Virtual console",                       .value = 1 },
            { .description = "Named pipe",                            .value = 2 },
            { .description = "Host serial port",                      .value = 3 },
#ifdef USE_AUTOMATION
            { .description = "Automation socket",                     .value = 4 },
#endif
            { .description = ""                                                  }
        },
        .bios           = { { 0 } }
    },
    {
        .name           = "path",
        .description    = "Pipe or host serial port path",
        .type           = CONFIG_STRING,
        .default_string = "",
        .default_int    = 0,
        .file_filter    = NULL,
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
