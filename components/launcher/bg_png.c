// PNG backgrounds: header check (untrusted upload) and decoding with libpng's simplified API (PSRAM allocations, see
// CONFIG_LIBPNG_PREFER_PSRAM). Palette images with a tRNS chunk, gray+alpha and RGBA all come out as straight-alpha ARGB8888.
#include <stdio.h>
#include <string.h>
#include "bg_internal.h"
#include "png.h"
#include "esp_heap_caps.h"

static const uint8_t PNG_SIG[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};

static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

bool bg_png_check_header(const uint8_t *hdr, uint16_t *w, uint16_t *h, char err[BG_ERR_LEN])
{
    if (memcmp(hdr, PNG_SIG, sizeof(PNG_SIG)) != 0 || be32(hdr + 8) != 13 || memcmp(hdr + 12, "IHDR", 4) != 0) {
        snprintf(err, BG_ERR_LEN, "not a valid PNG file");
        return false;
    }
    const uint32_t pw = be32(hdr + 16), ph = be32(hdr + 20);
    if (pw == 0 || ph == 0 || pw > BG_PNG_MAX_DIM || ph > BG_PNG_MAX_DIM) {
        snprintf(err, BG_ERR_LEN, "PNG is %ux%u, the limit is %dx%d", (unsigned)pw, (unsigned)ph, BG_PNG_MAX_DIM, BG_PNG_MAX_DIM);
        return false;
    }
    *w = (uint16_t)pw;
    *h = (uint16_t)ph;
    return true;
}

// RGB888 -> RGB565 into `dst` (rows `stride` bytes apart)
static void rgb_to_565(const uint8_t *rgb, uint8_t *dst, uint32_t w, uint32_t h, uint32_t stride)
{
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *s = rgb + (size_t)y * w * 3;
        uint16_t *d = (uint16_t *)(dst + (size_t)y * stride);
        for (uint32_t x = 0; x < w; x++, s += 3) d[x] = (uint16_t)(((s[0] & 0xF8) << 8) | ((s[1] & 0xFC) << 3) | (s[2] >> 3));
    }
}

bool bg_png_decode(const uint8_t *data, size_t len, lv_image_dsc_t *out, char err[BG_ERR_LEN])
{
    png_image img;
    memset(&img, 0, sizeof(img));
    img.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&img, data, len)) {
        snprintf(err, BG_ERR_LEN, "damaged PNG (%.40s)", img.message);
        png_image_free(&img);
        return false;
    }
    const uint32_t w = img.width, h = img.height;
    if (w == 0 || h == 0 || w > BG_PNG_MAX_DIM || h > BG_PNG_MAX_DIM) {
        snprintf(err, BG_ERR_LEN, "PNG is %ux%u, the limit is %dx%d", (unsigned)w, (unsigned)h, BG_PNG_MAX_DIM, BG_PNG_MAX_DIM);
        png_image_free(&img);
        return false;
    }
    // the format flag says "alpha" for alpha channels and for tRNS chunks (palette, gray and RGB images alike)
    const bool alpha = (img.format & PNG_FORMAT_FLAG_ALPHA) != 0;
    img.format = alpha ? PNG_FORMAT_BGRA : PNG_FORMAT_RGB;  // BGRA bytes = LVGL ARGB8888 in memory (little endian), straight alpha
    const lv_color_format_t cf = alpha ? LV_COLOR_FORMAT_ARGB8888 : LV_COLOR_FORMAT_RGB565;
    const uint32_t stride = lv_draw_buf_width_to_stride(w, cf);
    const uint32_t src_stride = w * (alpha ? 4u : 3u);
    const size_t src_size = (size_t)src_stride * h;
    uint8_t *pix = heap_caps_aligned_alloc(64, src_size, MALLOC_CAP_SPIRAM);
    if (!pix) {
        snprintf(err, BG_ERR_LEN, "out of memory for a %ux%u picture", (unsigned)w, (unsigned)h);
        png_image_free(&img);
        return false;
    }
    if (!png_image_finish_read(&img, NULL, pix, (png_int_32)src_stride, NULL)) {  // frees the png state itself on failure
        snprintf(err, BG_ERR_LEN, "damaged PNG (%.40s)", img.message);
        heap_caps_free(pix);
        png_image_free(&img);
        return false;
    }
    png_image_free(&img);
    uint8_t *final = pix;
    size_t final_size = src_size;
    if (!alpha) {  // opaque: keep half the memory
        final_size = (size_t)stride * h;
        final = heap_caps_aligned_alloc(64, final_size, MALLOC_CAP_SPIRAM);
        if (!final) {
            snprintf(err, BG_ERR_LEN, "out of memory for a %ux%u picture", (unsigned)w, (unsigned)h);
            heap_caps_free(pix);
            return false;
        }
        rgb_to_565(pix, final, w, h, stride);
        heap_caps_free(pix);
    } else if (stride != src_stride) {  // never with the default LVGL stride alignment; refuse rather than draw skewed
        snprintf(err, BG_ERR_LEN, "unsupported picture stride");
        heap_caps_free(pix);
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->header.magic = LV_IMAGE_HEADER_MAGIC;
    out->header.cf = cf;
    out->header.w = w;
    out->header.h = h;
    out->header.stride = stride;
    out->data_size = (uint32_t)final_size;
    out->data = final;
    return true;
}
