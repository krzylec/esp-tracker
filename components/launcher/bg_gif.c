// GIF backgrounds: header check and frame-by-frame decoding with the AnimatedGIF library bundled in LVGL (CONFIG_LV_USE_GIF).
// The LVGL gif widget is not used because its timer follows the file's frame delays: here the caller paces the frames. The
// decoder reads the whole file from PSRAM, draws into one RGB565 canvas (GIF transparency leaves the previous content, a
// disposal to background gives black, which is transparent for the radar's additive blending and black on the AMOLED).
#include <stdio.h>
#include <string.h>
#include "bg_internal.h"
#include "libs/gif/AnimatedGIF.h"
#include "esp_heap_caps.h"

struct bg_gif {
    GIFIMAGE gif;           // ~24 KB: lives in PSRAM with the rest of the object
    uint8_t *data;          // the file (owned)
    size_t len;
    uint8_t *pix;           // canvas, RGB565 (owned)
    lv_image_dsc_t canvas;
    uint16_t w, h, frames;
    bool wrap;              // the last frame was shown: clear the canvas before the first one of the next loop
    lv_area_t dirty;        // canvas area changed since bg_gif_take_dirty (x2 < x1 = nothing)
};

// Adds a rectangle (canvas pixels, inclusive, clipped here) to the changed area.
static void dirty_add(bg_gif_t *g, int x1, int y1, int x2, int y2)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= g->w) x2 = g->w - 1;
    if (y2 >= g->h) y2 = g->h - 1;
    if (x2 < x1 || y2 < y1) return;
    lv_area_t *d = &g->dirty;
    if (d->x2 < d->x1) {
        d->x1 = x1; d->y1 = y1; d->x2 = x2; d->y2 = y2;
        return;
    }
    if (x1 < d->x1) d->x1 = x1;
    if (y1 < d->y1) d->y1 = y1;
    if (x2 > d->x2) d->x2 = x2;
    if (y2 > d->y2) d->y2 = y2;
}

static void dirty_clear(bg_gif_t *g)
{
    g->dirty.x1 = 0;
    g->dirty.x2 = -1;
}

bool bg_gif_take_dirty(bg_gif_t *g, lv_area_t *area)
{
    if (g->dirty.x2 < g->dirty.x1) return false;
    *area = g->dirty;
    dirty_clear(g);
    return true;
}

bool bg_gif_check_header(const uint8_t *hdr, uint16_t *w, uint16_t *h, char err[BG_ERR_LEN])
{
    if (memcmp(hdr, "GIF87a", 6) != 0 && memcmp(hdr, "GIF89a", 6) != 0) {
        snprintf(err, BG_ERR_LEN, "not a valid GIF file");
        return false;
    }
    const unsigned gw = hdr[6] | (hdr[7] << 8), gh = hdr[8] | (hdr[9] << 8);
    if (gw == 0 || gh == 0 || gw > BG_GIF_MAX_DIM || gh > BG_GIF_MAX_DIM) {
        snprintf(err, BG_ERR_LEN, "GIF is %ux%u, the limit is %dx%d", gw, gh, BG_GIF_MAX_DIM, BG_GIF_MAX_DIM);
        return false;
    }
    *w = (uint16_t)gw;
    *h = (uint16_t)gh;
    return true;
}

// One decoded line of a frame, straight into the canvas. A transparent pixel keeps what the previous frame left there.
static void draw_line(GIFDRAW *d)
{
    bg_gif_t *g = d->pUser;
    const int y = d->iY + d->y;
    int n = d->iWidth;
    if (y < 0 || y >= g->h || d->iX < 0 || d->iX >= g->w) return;
    if (d->iX + n > g->w) n = g->w - d->iX;
    uint16_t *dst = (uint16_t *)(g->pix + (size_t)y * g->canvas.header.stride) + d->iX;
    const uint8_t *src = d->pPixels;
    const uint16_t *pal = d->pPalette;
    if (d->ucHasTransparency) {
        for (int i = 0; i < n; i++)
            if (src[i] != d->ucTransparent) dst[i] = pal[src[i]];
    } else {
        for (int i = 0; i < n; i++) dst[i] = pal[src[i]];
    }
}

// Disposal method 2 of the frame drawn last: its area goes back to the background (black when the GIF has transparency).
static void dispose_last(bg_gif_t *g)
{
    const GIFIMAGE *gi = &g->gif;
    const int x = gi->iX, y = gi->iY, w = gi->iWidth, h = gi->iHeight;
    if (((gi->ucGIFBits & 0x1c) >> 2) != 2) return;
    if (w <= 0 || h <= 0 || x + w > g->w || y + h > g->h) return;
    dirty_add(g, x, y, x + w - 1, y + h - 1);
    const uint16_t *pal = (const uint16_t *)(gi->bUseLocalPalette ? gi->pLocalPalette : gi->pPalette);
    const uint16_t color = (gi->ucGIFBits & 1) ? 0 : pal[gi->ucBackground];
    for (int row = y; row < y + h; row++) {
        uint16_t *dst = (uint16_t *)(g->pix + (size_t)row * g->canvas.header.stride) + x;
        for (int i = 0; i < w; i++) dst[i] = color;
    }
}

static bool open_ram(bg_gif_t *g)
{
    GIF_begin(&g->gif, GIF_PALETTE_RGB565_LE);
    if (!GIF_openRAM(&g->gif, g->data, (int)g->len, draw_line)) return false;
    g->gif.ucDrawType = GIF_DRAW_RAW;
    return true;
}

bg_gif_t *bg_gif_open(uint8_t *data, size_t len, char err[BG_ERR_LEN])
{
    bg_gif_t *g = heap_caps_calloc(1, sizeof(*g), MALLOC_CAP_SPIRAM);
    if (!g) {
        snprintf(err, BG_ERR_LEN, "out of memory");
        return NULL;
    }
    g->data = data;
    g->len = len;
    dirty_clear(g);
    if (!open_ram(g)) {
        snprintf(err, BG_ERR_LEN, "damaged GIF (decoder error %d)", GIF_getLastError(&g->gif));
        goto fail;
    }
    g->w = (uint16_t)GIF_getCanvasWidth(&g->gif);
    g->h = (uint16_t)GIF_getCanvasHeight(&g->gif);
    if (g->w == 0 || g->h == 0 || g->w > BG_GIF_MAX_DIM || g->h > BG_GIF_MAX_DIM) {
        snprintf(err, BG_ERR_LEN, "GIF is %ux%u, the limit is %dx%d", g->w, g->h, BG_GIF_MAX_DIM, BG_GIF_MAX_DIM);
        goto fail;
    }
    GIFINFO info;
    if (!GIF_getInfo(&g->gif, &info) || info.iFrameCount < 1) {  // walks the blocks only: no pixel decoding
        snprintf(err, BG_ERR_LEN, "damaged GIF (no frames)");
        goto fail;
    }
    if (info.iFrameCount > BG_GIF_MAX_FRAMES) {
        snprintf(err, BG_ERR_LEN, "GIF has %d frames, the limit is %d", (int)info.iFrameCount, BG_GIF_MAX_FRAMES);
        goto fail;
    }
    g->frames = (uint16_t)info.iFrameCount;
    if (!open_ram(g)) {  // getInfo used the decoder's buffers: start again from the first frame
        snprintf(err, BG_ERR_LEN, "damaged GIF (decoder error %d)", GIF_getLastError(&g->gif));
        goto fail;
    }
    const uint32_t stride = lv_draw_buf_width_to_stride(g->w, LV_COLOR_FORMAT_RGB565);
    const size_t size = (size_t)stride * g->h;
    g->pix = heap_caps_aligned_calloc(64, 1, size, MALLOC_CAP_SPIRAM);
    if (!g->pix) {
        snprintf(err, BG_ERR_LEN, "out of memory for a %ux%u GIF", g->w, g->h);
        goto fail;
    }
    g->canvas.header.magic = LV_IMAGE_HEADER_MAGIC;
    g->canvas.header.cf = LV_COLOR_FORMAT_RGB565;
    g->canvas.header.w = g->w;
    g->canvas.header.h = g->h;
    g->canvas.header.stride = stride;
    g->canvas.data_size = (uint32_t)size;
    g->canvas.data = g->pix;
    uint32_t delay;
    if (!bg_gif_next(g, &delay)) {  // the first frame proves the data decodes; it is on the canvas when the picture appears
        snprintf(err, BG_ERR_LEN, "damaged GIF (first frame, error %d)", GIF_getLastError(&g->gif));
        goto fail;
    }
    dirty_clear(g);  // the picture is drawn whole when it appears: only later frames report their area
    return g;
fail:
    g->data = NULL;  // the caller keeps its buffer on failure
    bg_gif_free(g);
    return NULL;
}

bool bg_gif_next(bg_gif_t *g, uint32_t *delay_ms)
{
    if (g->wrap) {
        memset(g->pix, 0, (size_t)g->canvas.header.stride * g->h);
        g->gif.iWidth = g->gif.iHeight = 0;  // nothing of the previous loop's last frame left to dispose
        g->wrap = false;
        dirty_add(g, 0, 0, g->w - 1, g->h - 1);
    } else {
        dispose_last(g);
    }
    int ms = 0;
    const int rc = GIF_playFrame(&g->gif, &ms, g);
    const int e = GIF_getLastError(&g->gif);
    // a frame only draws inside its own rectangle (a failed one may have drawn part of it): that is all the screen has to refresh
    dirty_add(g, g->gif.iX, g->gif.iY, g->gif.iX + g->gif.iWidth - 1, g->gif.iY + g->gif.iHeight - 1);
    if (rc < 0 || (rc == 0 && e != GIF_SUCCESS && e != GIF_EMPTY_FRAME)) return false;
    if (rc == 0) g->wrap = true;  // that was the last frame: the next call starts the file again
    *delay_ms = ms > 0 ? (uint32_t)ms : 0;
    return true;
}

const lv_image_dsc_t *bg_gif_canvas(const bg_gif_t *g) { return &g->canvas; }

uint16_t bg_gif_frames(const bg_gif_t *g) { return g->frames; }

void bg_gif_free(bg_gif_t *g)
{
    if (!g) return;
    heap_caps_free(g->pix);
    heap_caps_free(g->data);
    heap_caps_free(g);
}
