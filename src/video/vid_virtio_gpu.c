/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          VirtIO GPU device (VirtIO 1.2, section 5.7), 2D and 3D.
 *
 *          This is the virtio-gpu half of the VirtIO VGA card: the VGA /
 *          Bochs VBE half (vid_bochs_vbe.c) owns the PCI function and the
 *          SVGA core, and forwards the VirtIO registers here. One scanout.
 *          While the driver has a resource on the scanout, the SVGA core
 *          shows a 32 bpp linear mode of the scanout size, and resource
 *          flushes copy the resource into video memory; otherwise the
 *          card is an ordinary VGA / VBE adapter.
 *
 *          Queue 0 is the control queue, queue 1 the cursor queue; the
 *          cursor is drawn as an SVGA hardware cursor (64x64, alpha).
 *          No EDID, no blob resources.
 *
 *          3D (VIRTIO_GPU_F_VIRGL), in builds with virglrenderer (USE_VIRGL)
 *          and with the option on: the guest's Gallium command streams run
 *          on the host GPU through virglrenderer, which keeps all the
 *          resources (the 2D ones too) as GL objects. It is started on the
 *          emulation thread on the first command, with its own EGL context
 *          (a DRM render node, so it also works headless); if it can't be,
 *          the device goes on in 2D and refuses the 3D commands. Guest
 *          backing memory reaches virglrenderer through a host copy of each
 *          resource's backing, refreshed only for the range a transfer
 *          covers. Fenced commands complete when virglrenderer signals the
 *          fence. Scanout and cursor resources are read back for display.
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
#include <86box/dma.h>
#include <86box/pci.h>
#include <86box/timer.h>
#include <86box/device.h>
#include <86box/video.h>
#include <86box/vid_svga.h>
#include <86box/plat_unused.h>
#include <86box/virtio.h>
#ifdef USE_VIRGL
#    include <sys/uio.h>
#    include <virgl/virglrenderer.h>

/* Declared, not defined, by virglrenderer.h: the layout is part of its ABI. */
struct virgl_box {
    uint32_t x, y, z;
    uint32_t w, h, d;
};
#endif

#define GPU_CTRLQ   0
#define GPU_CURSORQ 1

/* Commands. */
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO        0x0100
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      0x0101
#define VIRTIO_GPU_CMD_RESOURCE_UNREF          0x0102
#define VIRTIO_GPU_CMD_SET_SCANOUT             0x0103
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH          0x0104
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     0x0105
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106
#define VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING 0x0107
#define VIRTIO_GPU_CMD_GET_CAPSET_INFO         0x0108
#define VIRTIO_GPU_CMD_GET_CAPSET              0x0109
#define VIRTIO_GPU_CMD_GET_EDID                0x010a
#define VIRTIO_GPU_CMD_CTX_CREATE              0x0200
#define VIRTIO_GPU_CMD_CTX_DESTROY             0x0201
#define VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE     0x0202
#define VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE     0x0203
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_3D      0x0204
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D     0x0205
#define VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D   0x0206
#define VIRTIO_GPU_CMD_SUBMIT_3D               0x0207
#define VIRTIO_GPU_CMD_UPDATE_CURSOR           0x0300
#define VIRTIO_GPU_CMD_MOVE_CURSOR             0x0301

/* Responses. */
#define VIRTIO_GPU_RESP_OK_NODATA              0x1100
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO        0x1101
#define VIRTIO_GPU_RESP_OK_CAPSET_INFO         0x1102
#define VIRTIO_GPU_RESP_OK_CAPSET              0x1103
#define VIRTIO_GPU_RESP_ERR_UNSPEC             0x1200
#define VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY      0x1201
#define VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID 0x1202
#define VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID 0x1203
#define VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER  0x1205

#define VIRTIO_GPU_F_VIRGL       0
#define VIRTIO_GPU_FLAG_FENCE    1
#define VIRTIO_GPU_EVENT_DISPLAY 1
#define VIRTIO_GPU_MAX_SCANOUTS  16

/* Formats. */
#define FMT_B8G8R8A8 1
#define FMT_B8G8R8X8 2
#define FMT_A8R8G8B8 3
#define FMT_X8R8G8B8 4
#define FMT_R8G8B8A8 67
#define FMT_X8B8G8R8 68
#define FMT_A8B8G8R8 121
#define FMT_R8G8B8X8 134

#define GPU_HDR_LEN      24
#define GPU_MAX_RES      1024
#define GPU_MAX_DIM      8192
#define GPU_MAX_PIXELS   (4096 * 4096)
#define GPU_MAX_ENTRIES  (1 << 20)
#define GPU_SCANOUT_MAX  2048
#define GPU_CURSOR_SIZE  64

typedef struct gpu_res_t {
    uint32_t     id; /* 0 = free slot */
    uint32_t     format;
    uint32_t     width;
    uint32_t     height;
    uint32_t    *data;
    uint32_t     nents;
    virtio_sg_t *ents;
    uint64_t    *cum; /* start offset of each entry */
    uint64_t     backing_len;
    uint8_t     *shadow; /* 3D: host copy of the backing */
#ifdef USE_VIRGL
    struct iovec iov;
#endif
} gpu_res_t;

/* A fenced 3D command waiting for its fence to signal. */
typedef struct gpu_fence_t {
    uint64_t    fence_id;
    uint16_t    head;
    uint8_t     in_num;
    uint8_t     resp[24];
    virtio_sg_t in[4];
} gpu_fence_t;

#define GPU_FENCES_MAX 256

struct virtio_gpu_t {
    virtio_dev_t   vdev;
    uint8_t        config[16];
    svga_t        *svga;
    virtio_elem_t *elem;

    gpu_res_t      res[GPU_MAX_RES];

    int            scanout_on;
    uint32_t       scanout_res;
    uint32_t       sx, sy, sw, sh;
    uint32_t       pref_w, pref_h;

    uint32_t       cursor[GPU_CURSOR_SIZE * GPU_CURSOR_SIZE]; /* ARGB */
    int            cursor_on;
    int32_t        cursor_x, cursor_y;
    int32_t        hot_x, hot_y;

    /* 3D. */
    int            virgl_want; /* offered to the guest */
    int            virgl_tried;
    int            virgl_on;   /* virglrenderer is up */
    gpu_fence_t    fences[GPU_FENCES_MAX];
    int            fence_count;
    pc_timer_t     fence_timer;
    uint32_t      *readback;
    uint32_t       readback_size;
};

#ifdef ENABLE_VIRTIO_GPU_LOG
int virtio_gpu_do_log = ENABLE_VIRTIO_GPU_LOG;

static void
virtio_gpu_log(const char *fmt, ...)
{
    va_list ap;

    if (virtio_gpu_do_log) {
        va_start(ap, fmt);
        pclog_ex(fmt, ap);
        va_end(ap);
    }
}
#else
#    define virtio_gpu_log(fmt, ...)
#endif

/* svga_t -> GPU, for the hardware cursor callback. */
#define GPU_INST_MAX 4
static virtio_gpu_t *gpu_inst[GPU_INST_MAX];

static uint32_t
le32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t) p[3] << 24);
}

static uint64_t
le64(const uint8_t *p)
{
    return le32(p) | ((uint64_t) le32(p + 4) << 32);
}

static void
put32(uint8_t *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff;
    p[3] = v >> 24;
}

static int
fmt_valid(uint32_t f)
{
    switch (f) {
        case FMT_B8G8R8A8:
        case FMT_B8G8R8X8:
        case FMT_A8R8G8B8:
        case FMT_X8R8G8B8:
        case FMT_R8G8B8A8:
        case FMT_X8B8G8R8:
        case FMT_A8B8G8R8:
        case FMT_R8G8B8X8:
            return 1;
        default:
            return 0;
    }
}

/* A pixel as stored (the guest's bytes, read little-endian) to ARGB. */
static uint32_t
to_argb(uint32_t u, uint32_t f)
{
    uint32_t a;
    uint32_t r;
    uint32_t g;
    uint32_t b;

    switch (f) {
        default:
        case FMT_B8G8R8A8:
        case FMT_B8G8R8X8: /* bytes B G R A */
            return u;
        case FMT_A8R8G8B8:
        case FMT_X8R8G8B8: /* bytes A R G B */
            a = u & 0xff;
            r = (u >> 8) & 0xff;
            g = (u >> 16) & 0xff;
            b = u >> 24;
            break;
        case FMT_R8G8B8A8:
        case FMT_R8G8B8X8: /* bytes R G B A */
            r = u & 0xff;
            g = (u >> 8) & 0xff;
            b = (u >> 16) & 0xff;
            a = u >> 24;
            break;
        case FMT_A8B8G8R8:
        case FMT_X8B8G8R8: /* bytes A B G R */
            a = u & 0xff;
            b = (u >> 8) & 0xff;
            g = (u >> 16) & 0xff;
            r = u >> 24;
            break;
    }

    return (a << 24) | (r << 16) | (g << 8) | b;
}

static int
fmt_has_alpha(uint32_t f)
{
    return (f == FMT_B8G8R8A8) || (f == FMT_A8R8G8B8) || (f == FMT_R8G8B8A8) || (f == FMT_A8B8G8R8);
}

/* ---------------------------------------------------------------------------
 * Resources.
 * ------------------------------------------------------------------------- */

static gpu_res_t *
res_find(virtio_gpu_t *gpu, uint32_t id)
{
    if (id == 0)
        return NULL;

    for (int i = 0; i < GPU_MAX_RES; i++) {
        if (gpu->res[i].id == id)
            return &gpu->res[i];
    }

    return NULL;
}

static void
res_detach(gpu_res_t *r)
{
    free(r->shadow);
    r->shadow = NULL;
    free(r->ents);
    free(r->cum);
    r->ents        = NULL;
    r->cum         = NULL;
    r->nents       = 0;
    r->backing_len = 0;
}

static void
res_free(gpu_res_t *r)
{
    res_detach(r);
    free(r->data);
    memset(r, 0x00, sizeof(gpu_res_t));
}

/* Read from the guest backing of a resource at a byte offset. */
static void
res_backing_read(const gpu_res_t *r, uint64_t off, uint8_t *dst, uint32_t len)
{
    uint32_t lo = 0;
    uint32_t hi = r->nents;

    if ((r->nents == 0) || (off >= r->backing_len)) {
        memset(dst, 0x00, len);
        return;
    }

    /* The last entry starting at or before off. */
    while ((hi - lo) > 1) {
        uint32_t mid = (lo + hi) / 2;

        if (r->cum[mid] <= off)
            lo = mid;
        else
            hi = mid;
    }

    for (uint32_t i = lo; (i < r->nents) && len; i++) {
        uint64_t in  = off - r->cum[i];
        uint32_t n;

        if (in >= r->ents[i].len)
            continue;

        n = r->ents[i].len - (uint32_t) in;
        if (n > len)
            n = len;
        dma_bm_read(r->ents[i].addr + (uint32_t) in, dst, n, 1);
        dst += n;
        off += n;
        len -= n;
    }

    if (len)
        memset(dst, 0x00, len);
}

/* ---------------------------------------------------------------------------
 * Scanout.
 * ------------------------------------------------------------------------- */

int
virtio_gpu_scanout_active(virtio_gpu_t *gpu, int *w, int *h)
{
    if ((gpu == NULL) || !gpu->scanout_on)
        return 0;

    *w = gpu->sw;
    *h = gpu->sh;

    return 1;
}

static void
gpu_flush_rect(virtio_gpu_t *gpu, const gpu_res_t *r, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    svga_t  *svga = gpu->svga;
    uint32_t x0   = (x > gpu->sx) ? x : gpu->sx;
    uint32_t y0   = (y > gpu->sy) ? y : gpu->sy;
    uint32_t x1   = x + w;
    uint32_t y1   = y + h;

    if (x1 > (gpu->sx + gpu->sw))
        x1 = gpu->sx + gpu->sw;
    if (y1 > (gpu->sy + gpu->sh))
        y1 = gpu->sy + gpu->sh;
    if (x1 > r->width)
        x1 = r->width;
    if (y1 > r->height)
        y1 = r->height;

    if ((x0 >= x1) || (y0 >= y1))
        return;

    for (uint32_t yy = y0; yy < y1; yy++) {
        uint32_t        dst = ((yy - gpu->sy) * gpu->sw + (x0 - gpu->sx)) * 4;
        const uint32_t *src = &r->data[yy * r->width + x0];

        if ((dst + (x1 - x0) * 4) > svga->vram_max)
            break;

        for (uint32_t xx = 0; xx < (x1 - x0); xx++) {
            uint32_t v = to_argb(src[xx], r->format) & 0x00ffffff;

            svga->vram[dst++] = v & 0xff;
            svga->vram[dst++] = (v >> 8) & 0xff;
            svga->vram[dst++] = (v >> 16) & 0xff;
            svga->vram[dst++] = 0x00;
        }
    }

    svga->fullchange = svga->monitor->mon_changeframecount;
}

static void
gpu_scanout_set(virtio_gpu_t *gpu, int on)
{
    if (gpu->scanout_on != on) {
        gpu->scanout_on = on;
        svga_recalctimings(gpu->svga);
    }
}

/* ---------------------------------------------------------------------------
 * Cursor.
 * ------------------------------------------------------------------------- */

static void
gpu_cursor_update_hw(virtio_gpu_t *gpu)
{
    svga_t *svga = gpu->svga;
    int     x    = gpu->cursor_x - gpu->hot_x;
    int     y    = gpu->cursor_y - gpu->hot_y;

    svga->hwcursor.ena       = gpu->cursor_on && gpu->scanout_on;
    svga->hwcursor.cur_xsize = GPU_CURSOR_SIZE;
    svga->hwcursor.cur_ysize = GPU_CURSOR_SIZE;
    svga->hwcursor.xoff      = (x < 0) ? -x : 0;
    svga->hwcursor.yoff      = (y < 0) ? -y : 0;
    svga->hwcursor.x         = (x < 0) ? 0 : x;
    svga->hwcursor.y         = (y < 0) ? 0 : y;
}

void
virtio_gpu_hwcursor_draw(svga_t *svga, int displine)
{
    virtio_gpu_t *gpu = NULL;
    int           row;
    uint32_t     *line;

    for (int i = 0; i < GPU_INST_MAX; i++) {
        if (gpu_inst[i] && (gpu_inst[i]->svga == svga))
            gpu = gpu_inst[i];
    }

    if (gpu == NULL)
        return;

    row = svga->hwcursor_latch.cur_ysize - svga->hwcursor_on;
    if ((row < 0) || (row >= GPU_CURSOR_SIZE))
        return;

    line = svga->monitor->target_buffer->line[displine];

    for (int xx = svga->hwcursor_latch.xoff; xx < GPU_CURSOR_SIZE; xx++) {
        uint32_t c = gpu->cursor[row * GPU_CURSOR_SIZE + xx];
        uint32_t a = c >> 24;
        int      px;

        if (a == 0)
            continue;

        px = (svga->hwcursor_latch.x + (xx - svga->hwcursor_latch.xoff) + svga->x_add) & 2047;

        if (a == 0xff)
            line[px] = c & 0x00ffffff;
        else {
            uint32_t d  = line[px];
            uint32_t rb = ((((c & 0xff00ff) * a) + ((d & 0xff00ff) * (255 - a))) >> 8) & 0xff00ff;
            uint32_t g  = ((((c & 0x00ff00) * a) + ((d & 0x00ff00) * (255 - a))) >> 8) & 0x00ff00;

            line[px] = rb | g;
        }
    }
}

static void
gpu_cursor_cmd(virtio_gpu_t *gpu)
{
    uint8_t  req[56] = { 0 };
    uint32_t type;
    uint32_t res_id;

    virtio_elem_read(gpu->elem, 0, req, sizeof(req));
    type   = le32(req);
    /* cursor_pos: scanout_id, x, y at 24; then resource_id, hot_x, hot_y. */
    gpu->cursor_x = (int32_t) le32(req + 28);
    gpu->cursor_y = (int32_t) le32(req + 32);

    if (type == VIRTIO_GPU_CMD_UPDATE_CURSOR) {
        gpu_res_t *r;

        res_id     = le32(req + 40);
        gpu->hot_x = (int32_t) le32(req + 44);
        gpu->hot_y = (int32_t) le32(req + 48);
        r          = res_find(gpu, res_id);

#ifdef USE_VIRGL
        if (gpu->virgl_on) {
            uint32_t  w    = 0;
            uint32_t  h    = 0;
            uint32_t *data = (res_id && r) ? virgl_renderer_get_cursor_data(res_id, &w, &h) : NULL;

            if (data == NULL)
                gpu->cursor_on = 0;
            else {
                for (int y = 0; y < GPU_CURSOR_SIZE; y++)
                    for (int x = 0; x < GPU_CURSOR_SIZE; x++)
                        gpu->cursor[y * GPU_CURSOR_SIZE + x] = (((uint32_t) x < w) && ((uint32_t) y < h)) ? data[y * w + x] : 0;
                free(data);
                gpu->cursor_on = 1;
            }
            gpu_cursor_update_hw(gpu);
            return;
        }
#endif

        if ((res_id == 0) || (r == NULL) || (r->data == NULL))
            gpu->cursor_on = 0;
        else {
            int alpha = fmt_has_alpha(r->format);

            for (int y = 0; y < GPU_CURSOR_SIZE; y++) {
                for (int x = 0; x < GPU_CURSOR_SIZE; x++) {
                    uint32_t c = 0;

                    if (((uint32_t) x < r->width) && ((uint32_t) y < r->height)) {
                        c = to_argb(r->data[y * r->width + x], r->format);
                        if (!alpha)
                            c |= 0xff000000;
                    }
                    gpu->cursor[y * GPU_CURSOR_SIZE + x] = c;
                }
            }
            gpu->cursor_on = 1;
        }
    }

    gpu_cursor_update_hw(gpu);
}

/* ---------------------------------------------------------------------------
 * Control queue.
 * ------------------------------------------------------------------------- */

static uint32_t
gpu_cmd_create_2d(virtio_gpu_t *gpu, const uint8_t *req)
{
    uint32_t   id     = le32(req + 24);
    uint32_t   format = le32(req + 28);
    uint32_t   width  = le32(req + 32);
    uint32_t   height = le32(req + 36);
    gpu_res_t *r      = NULL;

    if ((id == 0) || res_find(gpu, id))
        return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;

    if (!fmt_valid(format) || (width == 0) || (height == 0) || (width > GPU_MAX_DIM) ||
        (height > GPU_MAX_DIM) || (((uint64_t) width * height) > GPU_MAX_PIXELS))
        return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;

    for (int i = 0; i < GPU_MAX_RES; i++) {
        if (gpu->res[i].id == 0) {
            r = &gpu->res[i];
            break;
        }
    }

    if (r == NULL)
        return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;

    r->data = calloc((size_t) width * height, 4);
    if (r->data == NULL)
        return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;

    r->id     = id;
    r->format = format;
    r->width  = width;
    r->height = height;

    virtio_gpu_log("VirtIO-GPU: resource %u: %ux%u format %u\n", id, width, height, format);

    return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t
gpu_cmd_unref(virtio_gpu_t *gpu, const uint8_t *req)
{
    uint32_t   id = le32(req + 24);
    gpu_res_t *r  = res_find(gpu, id);

    if (r == NULL)
        return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;

    if (gpu->scanout_on && (gpu->scanout_res == id)) {
        gpu->scanout_res = 0;
        gpu_scanout_set(gpu, 0);
    }

    res_free(r);

    return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t
gpu_cmd_set_scanout(virtio_gpu_t *gpu, const uint8_t *req)
{
    uint32_t   x       = le32(req + 24);
    uint32_t   y       = le32(req + 28);
    uint32_t   w       = le32(req + 32);
    uint32_t   h       = le32(req + 36);
    uint32_t   scanout = le32(req + 40);
    uint32_t   id      = le32(req + 44);
    gpu_res_t *r;

    if (scanout != 0)
        return VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;

    if (id == 0) {
        /* Scanout disabled: back to VGA. */
        gpu->scanout_res = 0;
        gpu_scanout_set(gpu, 0);
        gpu_cursor_update_hw(gpu);
        return VIRTIO_GPU_RESP_OK_NODATA;
    }

    r = res_find(gpu, id);
    if (r == NULL)
        return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;

    if ((w == 0) || (h == 0) || (x > r->width) || (y > r->height) || (w > (r->width - x)) ||
        (h > (r->height - y)) || (w > GPU_SCANOUT_MAX) || (h > GPU_SCANOUT_MAX) ||
        (((uint64_t) w * h * 4) > gpu->svga->vram_max))
        return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;

    w &= ~7; /* the SVGA core wants a multiple of 8 */
    if (w == 0)
        return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;

    gpu->scanout_res = id;
    gpu->sx          = x;
    gpu->sy          = y;

    if (!gpu->scanout_on || (gpu->sw != w) || (gpu->sh != h)) {
        gpu->sw         = w;
        gpu->sh         = h;
        gpu->scanout_on = 1;
        svga_recalctimings(gpu->svga);
    }

    gpu_flush_rect(gpu, r, x, y, w, h);
    gpu_cursor_update_hw(gpu);

    virtio_gpu_log("VirtIO-GPU: scanout %ux%u+%u+%u from resource %u\n", w, h, x, y, id);

    return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t
gpu_cmd_flush(virtio_gpu_t *gpu, const uint8_t *req)
{
    uint32_t   x  = le32(req + 24);
    uint32_t   y  = le32(req + 28);
    uint32_t   w  = le32(req + 32);
    uint32_t   h  = le32(req + 36);
    uint32_t   id = le32(req + 40);
    gpu_res_t *r  = res_find(gpu, id);

    if (r == NULL)
        return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;

    if (gpu->scanout_on && (gpu->scanout_res == id))
        gpu_flush_rect(gpu, r, x, y, w, h);

    return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t
gpu_cmd_transfer(virtio_gpu_t *gpu, const uint8_t *req)
{
    uint32_t   x      = le32(req + 24);
    uint32_t   y      = le32(req + 28);
    uint32_t   w      = le32(req + 32);
    uint32_t   h      = le32(req + 36);
    uint64_t   offset = le64(req + 40);
    uint32_t   id     = le32(req + 48);
    gpu_res_t *r      = res_find(gpu, id);
    uint32_t   stride;

    if (r == NULL)
        return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;

    if (r->ents == NULL)
        return VIRTIO_GPU_RESP_ERR_UNSPEC;

    if ((x > r->width) || (y > r->height) || (w > (r->width - x)) || (h > (r->height - y)))
        return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;

    stride = r->width * 4;

    /* As the reference implementation: row n of the rectangle comes from
       offset + n * stride in the backing. */
    if ((x == 0) && (w == r->width))
        res_backing_read(r, offset, (uint8_t *) &r->data[y * r->width], h * stride);
    else for (uint32_t n = 0; n < h; n++)
        res_backing_read(r, offset + (uint64_t) n * stride, (uint8_t *) &r->data[(y + n) * r->width + x], w * 4);

    return VIRTIO_GPU_RESP_OK_NODATA;
}

static uint32_t
gpu_cmd_attach(virtio_gpu_t *gpu, const uint8_t *req)
{
    uint32_t   id    = le32(req + 24);
    uint32_t   nents = le32(req + 28);
    gpu_res_t *r     = res_find(gpu, id);
    uint64_t   total = 0;

    if (r == NULL)
        return VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;

    if ((nents == 0) || (nents > GPU_MAX_ENTRIES) || (gpu->elem->out_len < (32 + (uint64_t) nents * 16)))
        return VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;

    res_detach(r);
    r->ents = calloc(nents, sizeof(virtio_sg_t));
    r->cum  = calloc(nents, sizeof(uint64_t));
    if ((r->ents == NULL) || (r->cum == NULL)) {
        res_detach(r);
        return VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
    }

    for (uint32_t i = 0; i < nents; i++) {
        uint8_t ent[16];

        virtio_elem_read(gpu->elem, 32 + i * 16, ent, 16);
        r->ents[i].addr = (uint32_t) le64(ent);
        r->ents[i].len  = le32(ent + 8);
        r->cum[i]       = total;
        total += r->ents[i].len;
    }

    r->nents       = nents;
    r->backing_len = total;

    return VIRTIO_GPU_RESP_OK_NODATA;
}

#ifdef USE_VIRGL
/* ---------------------------------------------------------------------------
 * 3D through virglrenderer. Every call is made on the emulation thread,
 * where virglrenderer's GL context is current.
 * ------------------------------------------------------------------------- */

#define VIRGL_TARGET_TEXTURE_2D     2
#define VIRGL_BIND_RENDER_TARGET    (1 << 1)
#define VIRTIO_GPU_RESOURCE_Y_0_TOP 1
#define GPU_MAX_BACKING             (256 << 20)
#define GPU_MAX_SUBMIT              (16 << 20)

static virtio_gpu_t *virgl_gpu; /* the instance virglrenderer reports to */
static int           virgl_inited;
static int           virgl_cookie; /* must not be NULL */

/* Write part of a resource's backing in guest memory. */
static void
res_backing_write(const gpu_res_t *r, uint64_t off, const uint8_t *src, uint32_t len)
{
    for (uint32_t i = 0; (i < r->nents) && len; i++) {
        uint64_t in;
        uint32_t n;

        if ((off < r->cum[i]) || ((off - r->cum[i]) >= r->ents[i].len))
            continue;

        in = off - r->cum[i];
        n  = r->ents[i].len - (uint32_t) in;
        if (n > len)
            n = len;
        dma_bm_write(r->ents[i].addr + (uint32_t) in, src, n, 1);
        src += n;
        off += n;
        len -= n;
    }
}

/* The part of the backing a transfer touches, clamped to it. */
static void
virgl_xfer_range(const gpu_res_t *r, uint64_t offset, uint32_t stride, uint32_t layer_stride,
                 uint32_t h, uint32_t d, uint64_t *start, uint64_t *len)
{
    uint64_t end;

    if (stride == 0)
        end = r->backing_len; /* unknown row size: all of it */
    else if (layer_stride != 0)
        end = offset + (uint64_t) layer_stride * (d ? d : 1);
    else
        end = offset + (uint64_t) stride * (h ? h : 1);

    if (stride == 0)
        offset = 0;
    if (end > r->backing_len)
        end = r->backing_len;
    if (offset > end)
        offset = end;

    *start = offset;
    *len   = end - offset;
}

static void
gpu_fence_complete(virtio_gpu_t *gpu, uint32_t fence)
{
    int done = 0;
    int i    = 0;

    while (i < gpu->fence_count) {
        gpu_fence_t *f = &gpu->fences[i];

        if ((uint32_t) f->fence_id <= fence) {
            virtio_sg_write(f->in, f->in_num, 0, f->resp, 24);
            virtio_queue_push_head(&gpu->vdev, GPU_CTRLQ, f->head, 24);
            memmove(f, f + 1, (gpu->fence_count - i - 1) * sizeof(gpu_fence_t));
            gpu->fence_count--;
            done++;
        } else
            i++;
    }

    if (done)
        virtio_queue_notify(&gpu->vdev, GPU_CTRLQ);
}

static void
virgl_write_fence(UNUSED(void *cookie), uint32_t fence)
{
    if (virgl_gpu != NULL)
        gpu_fence_complete(virgl_gpu, fence);
}

static void
gpu_fence_poll(void *priv)
{
    virtio_gpu_t *gpu = (virtio_gpu_t *) priv;

    if (!gpu->virgl_on)
        return;

    virgl_renderer_poll();

    if (gpu->fence_count)
        timer_on_auto(&gpu->fence_timer, 1000.0);
}

/* Hold the reply of a fenced command until its fence signals. */
static int
gpu_virgl_fence(virtio_gpu_t *gpu, const uint8_t *resp, uint32_t type)
{
    gpu_fence_t *f;

    if ((gpu->fence_count >= GPU_FENCES_MAX) || (gpu->elem->in_num > 4))
        return 0;

    f           = &gpu->fences[gpu->fence_count++];
    f->fence_id = le64(resp + 8);
    f->head     = gpu->elem->head;
    f->in_num   = gpu->elem->in_num;
    memcpy(f->in, gpu->elem->in, f->in_num * sizeof(virtio_sg_t));
    memcpy(f->resp, resp, 24);

    virgl_renderer_create_fence((int) f->fence_id, type);

    if (gpu->fence_count && !timer_is_enabled(&gpu->fence_timer))
        timer_on_auto(&gpu->fence_timer, 1000.0);

    return 1;
}

static void
gpu_virgl_start(virtio_gpu_t *gpu)
{
    static struct virgl_renderer_callbacks cbs = {
        .version     = 1,
        .write_fence = virgl_write_fence
    };

    gpu->virgl_tried = 1;

    if (!virgl_inited) {
        if ((virgl_renderer_init(&virgl_cookie, VIRGL_RENDERER_USE_EGL, &cbs) != 0) &&
            (virgl_renderer_init(&virgl_cookie, VIRGL_RENDERER_USE_EGL | VIRGL_RENDERER_USE_SURFACELESS, &cbs) != 0)) {
            warning("VirtIO GPU: virglrenderer could not start, 3D acceleration is off\n");
            return;
        }
        virgl_inited = 1;
    } else
        virgl_renderer_reset(); /* left over from an earlier machine */

    virgl_gpu     = gpu;
    gpu->virgl_on = 1;
    pclog("VirtIO GPU: 3D acceleration through virglrenderer\n");
}

static void
gpu_virgl_reset(virtio_gpu_t *gpu)
{
    if (!gpu->virgl_on)
        return;

    gpu->fence_count = 0;
    timer_disable(&gpu->fence_timer);
    virgl_renderer_reset();
}

/* Read the scanout rectangle back from the GPU into video memory. */
static void
gpu_virgl_flush(virtio_gpu_t *gpu, const gpu_res_t *r, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    svga_t          *svga = gpu->svga;
    uint32_t         x0   = (x > gpu->sx) ? x : gpu->sx;
    uint32_t         y0   = (y > gpu->sy) ? y : gpu->sy;
    uint32_t         x1   = x + w;
    uint32_t         y1   = y + h;
    uint32_t         bw;
    uint32_t         bh;
    struct virgl_box box;
    struct iovec     iov;

    if (x1 > (gpu->sx + gpu->sw))
        x1 = gpu->sx + gpu->sw;
    if (y1 > (gpu->sy + gpu->sh))
        y1 = gpu->sy + gpu->sh;
    if (x1 > r->width)
        x1 = r->width;
    if (y1 > r->height)
        y1 = r->height;
    if ((x0 >= x1) || (y0 >= y1))
        return;

    bw = x1 - x0;
    bh = y1 - y0;
    if ((bw * bh) > gpu->readback_size) {
        free(gpu->readback);
        gpu->readback      = malloc((size_t) bw * bh * 4);
        gpu->readback_size = gpu->readback ? (bw * bh) : 0;
        if (gpu->readback == NULL)
            return;
    }

    box.x = x0;
    box.y = y0;
    box.z = 0;
    box.w = bw;
    box.h = bh;
    box.d = 1;
    iov.iov_base = gpu->readback;
    iov.iov_len  = (size_t) bw * bh * 4;

    if (virgl_renderer_transfer_read_iov(r->id, 0, 0, bw * 4, 0, &box, 0, &iov, 1) != 0)
        return;

    for (uint32_t yy = 0; yy < bh; yy++) {
        uint32_t        dst = ((y0 + yy - gpu->sy) * gpu->sw + (x0 - gpu->sx)) * 4;
        const uint32_t *src = &gpu->readback[yy * bw];

        if ((dst + bw * 4) > svga->vram_max)
            break;

        for (uint32_t xx = 0; xx < bw; xx++) {
            uint32_t v = to_argb(src[xx], r->format) & 0x00ffffff;

            svga->vram[dst++] = v & 0xff;
            svga->vram[dst++] = (v >> 8) & 0xff;
            svga->vram[dst++] = (v >> 16) & 0xff;
            svga->vram[dst++] = 0x00;
        }
    }

    svga->fullchange = svga->monitor->mon_changeframecount;
}

static gpu_res_t *
res_alloc(virtio_gpu_t *gpu, uint32_t id)
{
    if ((id == 0) || res_find(gpu, id))
        return NULL;

    for (int i = 0; i < GPU_MAX_RES; i++) {
        if (gpu->res[i].id == 0) {
            memset(&gpu->res[i], 0x00, sizeof(gpu_res_t));
            gpu->res[i].id = id;
            return &gpu->res[i];
        }
    }

    return NULL;
}

static void
gpu_virgl_res_free(virtio_gpu_t *gpu, gpu_res_t *r)
{
    if (gpu->scanout_on && (gpu->scanout_res == r->id)) {
        gpu->scanout_res = 0;
        gpu_scanout_set(gpu, 0);
    }

    if (r->shadow != NULL)
        virgl_renderer_resource_detach_iov(r->id, NULL, NULL);
    virgl_renderer_resource_unref(r->id);
    res_free(r);
}

/* Reply with a data response built here; returns 1. */
static int
gpu_virgl_reply(virtio_gpu_t *gpu, const uint8_t *resp, uint32_t len)
{
    if (len > gpu->elem->in_len)
        len = gpu->elem->in_len;
    virtio_elem_write(gpu->elem, 0, resp, len);
    virtio_queue_push(&gpu->vdev, GPU_CTRLQ, gpu->elem, len);

    return 1;
}

/* One control command in 3D mode. Returns 1 if the reply was sent here,
   0 if the caller should send `*ret` as a plain reply. */
static int
gpu_virgl_cmd(virtio_gpu_t *gpu, const uint8_t *req, uint32_t type, uint32_t *ret)
{
    uint32_t   ctx = le32(req + 16);
    uint32_t   id  = le32(req + 24);
    gpu_res_t *r;

    *ret = VIRTIO_GPU_RESP_OK_NODATA;

    switch (type) {
        case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D:
        case VIRTIO_GPU_CMD_RESOURCE_CREATE_3D: {
            struct virgl_renderer_resource_create_args a = { 0 };

            a.handle = id;
            if (type == VIRTIO_GPU_CMD_RESOURCE_CREATE_2D) {
                a.target     = VIRGL_TARGET_TEXTURE_2D;
                a.format     = le32(req + 28);
                a.bind       = VIRGL_BIND_RENDER_TARGET;
                a.width      = le32(req + 32);
                a.height     = le32(req + 36);
                a.depth      = 1;
                a.array_size = 1;
                a.flags      = VIRTIO_GPU_RESOURCE_Y_0_TOP;
            } else {
                a.target     = le32(req + 28);
                a.format     = le32(req + 32);
                a.bind       = le32(req + 36);
                a.width      = le32(req + 40);
                a.height     = le32(req + 44);
                a.depth      = le32(req + 48);
                a.array_size = le32(req + 52);
                a.last_level = le32(req + 56);
                a.nr_samples = le32(req + 60);
                a.flags      = le32(req + 64);
            }

            r = res_alloc(gpu, id);
            if (r == NULL) {
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
                break;
            }
            if (virgl_renderer_resource_create(&a, NULL, 0) != 0) {
                res_free(r);
                *ret = VIRTIO_GPU_RESP_ERR_UNSPEC;
                break;
            }
            r->format = a.format;
            r->width  = a.width;
            r->height = a.height;
            break;
        }

        case VIRTIO_GPU_CMD_RESOURCE_UNREF:
            r = res_find(gpu, id);
            if (r == NULL)
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
            else
                gpu_virgl_res_free(gpu, r);
            break;

        case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING:
            r = res_find(gpu, id);
            if (r == NULL) {
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
                break;
            }
            if (r->shadow != NULL)
                virgl_renderer_resource_detach_iov(id, NULL, NULL);
            *ret = gpu_cmd_attach(gpu, req); /* reads the entries */
            if (*ret != VIRTIO_GPU_RESP_OK_NODATA)
                break;
            if ((r->backing_len == 0) || (r->backing_len > GPU_MAX_BACKING) ||
                ((r->shadow = calloc(1, (size_t) r->backing_len)) == NULL)) {
                res_detach(r);
                *ret = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
                break;
            }
            res_backing_read(r, 0, r->shadow, (uint32_t) r->backing_len);
            r->iov.iov_base = r->shadow;
            r->iov.iov_len  = (size_t) r->backing_len;
            if (virgl_renderer_resource_attach_iov(id, &r->iov, 1) != 0) {
                res_detach(r);
                *ret = VIRTIO_GPU_RESP_ERR_UNSPEC;
            }
            break;

        case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING:
            r = res_find(gpu, id);
            if (r == NULL)
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
            else {
                if (r->shadow != NULL)
                    virgl_renderer_resource_detach_iov(id, NULL, NULL);
                res_detach(r);
            }
            break;

        case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D:
        case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D:
        case VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D: {
            struct virgl_box box;
            uint64_t         offset;
            uint32_t         level = 0, stride = 0, layer_stride = 0;
            uint64_t         start;
            uint64_t         len;

            if (type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D) {
                box.x  = le32(req + 24);
                box.y  = le32(req + 28);
                box.z  = 0;
                box.w  = le32(req + 32);
                box.h  = le32(req + 36);
                box.d  = 1;
                offset = le64(req + 40);
                id     = le32(req + 48);
                ctx    = 0;
            } else {
                box.x        = le32(req + 24);
                box.y        = le32(req + 28);
                box.z        = le32(req + 32);
                box.w        = le32(req + 36);
                box.h        = le32(req + 40);
                box.d        = le32(req + 44);
                offset       = le64(req + 48);
                id           = le32(req + 56);
                level        = le32(req + 60);
                stride       = le32(req + 64);
                layer_stride = le32(req + 68);
            }

            r = res_find(gpu, id);
            if (r == NULL) {
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
                break;
            }
            if (r->shadow == NULL) {
                *ret = VIRTIO_GPU_RESP_ERR_UNSPEC;
                break;
            }

            if (type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D)
                virgl_xfer_range(r, offset, r->width * 4, 0, box.h, 1, &start, &len);
            else
                virgl_xfer_range(r, offset, stride, layer_stride, box.h, box.d, &start, &len);

            if (type == VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D) {
                if (virgl_renderer_transfer_read_iov(id, ctx, level, stride, layer_stride, &box, offset, NULL, 0) != 0)
                    *ret = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
                else
                    res_backing_write(r, start, r->shadow + start, (uint32_t) len);
            } else {
                res_backing_read(r, start, r->shadow + start, (uint32_t) len);
                if (virgl_renderer_transfer_write_iov(id, ctx, level, stride, layer_stride, &box, offset, NULL, 0) != 0)
                    *ret = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            }
            break;
        }

        case VIRTIO_GPU_CMD_SET_SCANOUT: {
            uint32_t x  = le32(req + 24);
            uint32_t y  = le32(req + 28);
            uint32_t w  = le32(req + 32);
            uint32_t h  = le32(req + 36);
            uint32_t so = le32(req + 40);

            id = le32(req + 44);
            if (so != 0) {
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;
                break;
            }
            if (id == 0) {
                gpu->scanout_res = 0;
                gpu_scanout_set(gpu, 0);
                gpu_cursor_update_hw(gpu);
                break;
            }
            r = res_find(gpu, id);
            if (r == NULL) {
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
                break;
            }
            if ((w == 0) || (h == 0) || (x > r->width) || (y > r->height) || (w > (r->width - x)) ||
                (h > (r->height - y)) || (w > GPU_SCANOUT_MAX) || (h > GPU_SCANOUT_MAX) ||
                (((uint64_t) w * h * 4) > gpu->svga->vram_max) || !fmt_valid(r->format) || !(w & ~7)) {
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
                break;
            }
            w &= ~7;
            gpu->scanout_res = id;
            gpu->sx          = x;
            gpu->sy          = y;
            if (!gpu->scanout_on || (gpu->sw != w) || (gpu->sh != h)) {
                gpu->sw         = w;
                gpu->sh         = h;
                gpu->scanout_on = 1;
                svga_recalctimings(gpu->svga);
            }
            gpu_virgl_flush(gpu, r, x, y, w, h);
            gpu_cursor_update_hw(gpu);
            break;
        }

        case VIRTIO_GPU_CMD_RESOURCE_FLUSH:
            id = le32(req + 40);
            r  = res_find(gpu, id);
            if (r == NULL)
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
            else if (gpu->scanout_on && (gpu->scanout_res == id))
                gpu_virgl_flush(gpu, r, le32(req + 24), le32(req + 28), le32(req + 32), le32(req + 36));
            break;

        case VIRTIO_GPU_CMD_CTX_CREATE: {
            char     name[65] = { 0 };
            uint32_t nlen     = le32(req + 24);
            uint32_t cinit    = le32(req + 28);

            if (nlen > 64)
                nlen = 64;
            memcpy(name, req + 32, nlen);
            if (cinit & 0xff) {
                if (virgl_renderer_context_create_with_flags(ctx, cinit, nlen, name) != 0)
                    *ret = VIRTIO_GPU_RESP_ERR_UNSPEC;
            } else if (virgl_renderer_context_create(ctx, nlen, name) != 0)
                *ret = VIRTIO_GPU_RESP_ERR_UNSPEC;
            break;
        }

        case VIRTIO_GPU_CMD_CTX_DESTROY:
            virgl_renderer_context_destroy(ctx);
            break;

        case VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE:
            virgl_renderer_ctx_attach_resource(ctx, id);
            break;

        case VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE:
            virgl_renderer_ctx_detach_resource(ctx, id);
            break;

        case VIRTIO_GPU_CMD_SUBMIT_3D: {
            uint32_t  size = le32(req + 24);
            uint32_t *buf;

            if ((size > GPU_MAX_SUBMIT) || (size & 3) || (gpu->elem->out_len < (32 + size))) {
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
                break;
            }
            buf = malloc(size ? size : 4);
            if (buf == NULL) {
                *ret = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
                break;
            }
            virtio_elem_read(gpu->elem, 32, buf, size);
            if (virgl_renderer_submit_cmd(buf, ctx, size / 4) != 0)
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            free(buf);
            break;
        }

        case VIRTIO_GPU_CMD_GET_CAPSET_INFO: {
            uint8_t  resp[40] = { 0 };
            uint32_t max_ver  = 0;
            uint32_t max_size = 0;

            /* Index 0 is VIRGL (1), index 1 VIRGL2 (2). */
            if (id >= 2) {
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
                break;
            }
            virgl_renderer_get_cap_set(id + 1, &max_ver, &max_size);
            put32(resp, VIRTIO_GPU_RESP_OK_CAPSET_INFO);
            put32(resp + 24, id + 1);
            put32(resp + 28, max_ver);
            put32(resp + 32, max_size);
            return gpu_virgl_reply(gpu, resp, sizeof(resp));
        }

        case VIRTIO_GPU_CMD_GET_CAPSET: {
            uint32_t ver      = le32(req + 28);
            uint32_t max_ver  = 0;
            uint32_t max_size = 0;
            uint8_t *resp;
            int      sent;

            virgl_renderer_get_cap_set(id, &max_ver, &max_size);
            if ((max_size == 0) || (ver > max_ver) || ((resp = calloc(1, 24 + max_size)) == NULL)) {
                *ret = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
                break;
            }
            put32(resp, VIRTIO_GPU_RESP_OK_CAPSET);
            virgl_renderer_fill_caps(id, ver, resp + 24);
            sent = gpu_virgl_reply(gpu, resp, 24 + max_size);
            free(resp);
            return sent;
        }

        default:
            virtio_gpu_log("VirtIO-GPU: unsupported 3D-mode command %04X\n", type);
            *ret = VIRTIO_GPU_RESP_ERR_UNSPEC;
            break;
    }

    return 0;
}
#endif /* USE_VIRGL */

static void
gpu_process_ctrl(virtio_gpu_t *gpu)
{
    virtio_dev_t *vdev = &gpu->vdev;
    int           done = 0;

#ifdef USE_VIRGL
    if (gpu->virgl_want && !gpu->virgl_tried)
        gpu_virgl_start(gpu);
#endif

    while (virtio_queue_pop(vdev, GPU_CTRLQ, gpu->elem)) {
        uint8_t  req[128] = { 0 };
        uint8_t  resp[24 + 24 * VIRTIO_GPU_MAX_SCANOUTS] = { 0 };
        uint32_t resp_len = GPU_HDR_LEN;
        uint32_t type;
        uint32_t flags;
        uint32_t ret;

        virtio_elem_read(gpu->elem, 0, req, sizeof(req));
        type  = le32(req);
        flags = le32(req + 4);

        if (gpu->elem->out_len < GPU_HDR_LEN)
            ret = VIRTIO_GPU_RESP_ERR_UNSPEC;
#ifdef USE_VIRGL
        else if (gpu->virgl_on && (type != VIRTIO_GPU_CMD_GET_DISPLAY_INFO)) {
            if (gpu_virgl_cmd(gpu, req, type, &ret)) {
                done++;
                continue; /* answered already (data reply) */
            }
        }
#endif
        else switch (type) {
            case VIRTIO_GPU_CMD_GET_DISPLAY_INFO:
                put32(resp + 24 + 8, gpu->pref_w);
                put32(resp + 24 + 12, gpu->pref_h);
                put32(resp + 24 + 16, 1); /* enabled */
                resp_len = sizeof(resp);
                ret      = VIRTIO_GPU_RESP_OK_DISPLAY_INFO;
                break;
            case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D:
                ret = gpu_cmd_create_2d(gpu, req);
                break;
            case VIRTIO_GPU_CMD_RESOURCE_UNREF:
                ret = gpu_cmd_unref(gpu, req);
                break;
            case VIRTIO_GPU_CMD_SET_SCANOUT:
                ret = gpu_cmd_set_scanout(gpu, req);
                break;
            case VIRTIO_GPU_CMD_RESOURCE_FLUSH:
                ret = gpu_cmd_flush(gpu, req);
                break;
            case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D:
                ret = gpu_cmd_transfer(gpu, req);
                break;
            case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING:
                ret = gpu_cmd_attach(gpu, req);
                break;
            case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING: {
                gpu_res_t *r = res_find(gpu, le32(req + 24));

                if (r != NULL) {
                    res_detach(r);
                    ret = VIRTIO_GPU_RESP_OK_NODATA;
                } else
                    ret = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
                break;
            }
            default:
                virtio_gpu_log("VirtIO-GPU: unsupported command %04X\n", type);
                ret = VIRTIO_GPU_RESP_ERR_UNSPEC;
                break;
        }

        put32(resp, ret);
        if (flags & VIRTIO_GPU_FLAG_FENCE) {
            put32(resp + 4, VIRTIO_GPU_FLAG_FENCE);
            memcpy(resp + 8, req + 8, 12); /* fence_id, ctx_id */
            resp[20] = req[20];            /* ring_idx */
#ifdef USE_VIRGL
            /* 3D: the reply waits for the GPU to get there. */
            if (gpu->virgl_on && (ret == VIRTIO_GPU_RESP_OK_NODATA) && gpu_virgl_fence(gpu, resp, type))
                continue;
#endif
            /* 2D: everything completes synchronously, echo the fence. */
        }

        if (resp_len > gpu->elem->in_len)
            resp_len = gpu->elem->in_len;
        virtio_elem_write(gpu->elem, 0, resp, resp_len);
        virtio_queue_push(vdev, GPU_CTRLQ, gpu->elem, resp_len);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, GPU_CTRLQ);
}

static void
virtio_gpu_queue_notify(virtio_dev_t *vdev, int q)
{
    virtio_gpu_t *gpu  = (virtio_gpu_t *) vdev->priv;
    int           done = 0;

    if (q == GPU_CTRLQ) {
        gpu_process_ctrl(gpu);
        return;
    }

    while (virtio_queue_pop(vdev, GPU_CURSORQ, gpu->elem)) {
        gpu_cursor_cmd(gpu);
        virtio_queue_push(vdev, GPU_CURSORQ, gpu->elem, 0);
        done++;
    }

    if (done)
        virtio_queue_notify(vdev, GPU_CURSORQ);
}

static void
virtio_gpu_reset_cb(virtio_dev_t *vdev)
{
    virtio_gpu_t *gpu = (virtio_gpu_t *) vdev->priv;

#ifdef USE_VIRGL
    gpu_virgl_reset(gpu); /* drops every GL resource and context */
#endif

    for (int i = 0; i < GPU_MAX_RES; i++) {
        if (gpu->res[i].id)
            res_free(&gpu->res[i]);
    }

    gpu->scanout_res = 0;
    gpu->cursor_on   = 0;
    gpu_scanout_set(gpu, 0);
    gpu_cursor_update_hw(gpu);
}

static void
virtio_gpu_config_write(virtio_dev_t *vdev, uint32_t off, UNUSED(int len))
{
    virtio_gpu_t *gpu = (virtio_gpu_t *) vdev->priv;

    /* events_clear clears bits of events_read, and reads back as 0. */
    if ((off >= 4) && (off < 8)) {
        uint32_t clear = virtio_config_get32(vdev, 4);
        uint32_t read  = virtio_config_get32(vdev, 0);

        virtio_config_set32(vdev, 0, read & ~clear);
        virtio_config_set32(vdev, 4, 0);
    }

    (void) gpu;
}

static const virtio_ops_t virtio_gpu_ops = {
    .queue_notify   = virtio_gpu_queue_notify,
    .reset          = virtio_gpu_reset_cb,
    .config_read    = NULL,
    .config_write   = virtio_gpu_config_write,
    .status_changed = NULL
};

virtio_dev_t *
virtio_gpu_vdev(virtio_gpu_t *gpu)
{
    return &gpu->vdev;
}

virtio_gpu_t *
virtio_gpu_init(svga_t *svga, const char *name, int pref_w, int pref_h, int virgl)
{
    virtio_gpu_t *gpu = calloc(1, sizeof(virtio_gpu_t));

#ifdef USE_VIRGL
    gpu->virgl_want = virgl;
    timer_add(&gpu->fence_timer, gpu_fence_poll, gpu, 0);
#else
    if (virgl)
        warning("VirtIO GPU: this build has no 3D acceleration (virglrenderer)\n");
#endif

    gpu->svga   = svga;
    gpu->elem   = calloc(1, sizeof(virtio_elem_t));
    gpu->pref_w = pref_w;
    gpu->pref_h = pref_h;

    for (int i = 0; i < GPU_INST_MAX; i++) {
        if (gpu_inst[i] == NULL) {
            gpu_inst[i] = gpu;
            break;
        }
    }

    gpu->vdev.name       = name;
    gpu->vdev.type       = VIRTIO_ID_GPU;
    gpu->vdev.legacy     = 0;
    gpu->vdev.class_code = 0x030000; /* VGA compatible controller */
    gpu->vdev.config     = gpu->config;
    gpu->vdev.config_len = sizeof(gpu->config);
    gpu->vdev.ops        = &virtio_gpu_ops;
    gpu->vdev.priv       = gpu;

    virtio_config_set32(&gpu->vdev, 0, 0); /* events_read */
    virtio_config_set32(&gpu->vdev, 4, 0); /* events_clear */
    virtio_config_set32(&gpu->vdev, 8, 1); /* num_scanouts */
    virtio_config_set32(&gpu->vdev, 12, gpu->virgl_want ? 2 : 0); /* num_capsets */
    if (gpu->virgl_want)
        gpu->vdev.host_features |= VIRTIO_BIT(VIRTIO_GPU_F_VIRGL);

    virtio_add_queue(&gpu->vdev, GPU_CTRLQ, 256);
    virtio_add_queue(&gpu->vdev, GPU_CURSORQ, 16);

    /* The VGA half owns the PCI function. */
    virtio_pci_init(&gpu->vdev, 0, 0);

    svga->hwcursor_draw = virtio_gpu_hwcursor_draw;

    return gpu;
}

void
virtio_gpu_reset(virtio_gpu_t *gpu)
{
    virtio_pci_reset(&gpu->vdev);
}

void
virtio_gpu_close(virtio_gpu_t *gpu)
{
    for (int i = 0; i < GPU_INST_MAX; i++) {
        if (gpu_inst[i] == gpu)
            gpu_inst[i] = NULL;
    }

    for (int i = 0; i < GPU_MAX_RES; i++) {
        if (gpu->res[i].id)
            res_free(&gpu->res[i]);
    }

#ifdef USE_VIRGL
    timer_disable(&gpu->fence_timer);
    if (virgl_gpu == gpu)
        virgl_gpu = NULL;
#endif

    virtio_pci_close(&gpu->vdev);
    free(gpu->readback);
    free(gpu->elem);
    free(gpu);
}
