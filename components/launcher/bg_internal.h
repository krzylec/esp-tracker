#pragma once
// Internal interface of the background picture code (bg_*.c), see bg_image.h for the public part.
#include "bg_image.h"
#include "esp_err.h"

#define BG_MOUNT "/tiles"              // the "storage" partition is mounted here by maptiles (which owns the mount)
#define BG_PARTITION "storage"
#define BG_HDR_LEN 33                  // PNG signature + IHDR chunk; covers the 13 byte GIF header as well

typedef enum { BG_KIND_NONE = 0, BG_KIND_PNG, BG_KIND_GIF } bg_kind_t;

// ---------- bg_store.c ----------
bool bg_store_ready(void);
/** Which file the slot has; `bytes` (optional) gets its size. */
bg_kind_t bg_store_find(int slot, size_t *bytes);
/** Reads the slot's file into a new PSRAM buffer (caller frees with heap_caps_free). */
esp_err_t bg_store_read(int slot, bg_kind_t *kind, uint8_t **data, size_t *len, char err[BG_ERR_LEN]);
/** First BG_HDR_LEN bytes of the slot's file; false when there is none. */
bool bg_store_peek(int slot, uint8_t hdr[BG_HDR_LEN]);
void bg_store_remove(int slot);
void bg_store_usage(bg_quota_t *q);
/** Upload sink: closes the file after the last chunk. False + text when the upload is incomplete. */
bool bg_store_upload_close(bg_upload_t *u, int *slot, bg_kind_t *kind, char err[BG_ERR_LEN]);
/** Frees a closed upload context and lets the next upload start. */
void bg_store_upload_free(bg_upload_t *u);

// ---------- bg_png.c / bg_gif.c ----------
/** Header checks on the first BG_HDR_LEN bytes: signature and size limits. Fill `w`, `h`; false + text when refused. */
bool bg_png_check_header(const uint8_t *hdr, uint16_t *w, uint16_t *h, char err[BG_ERR_LEN]);
bool bg_gif_check_header(const uint8_t *hdr, uint16_t *w, uint16_t *h, char err[BG_ERR_LEN]);

/** Decodes a PNG into PSRAM pixels: RGB565 when it has no transparency, ARGB8888 otherwise. `out` describes them for lv_image
 *  (free with heap_caps_free((void *)out->data)). */
bool bg_png_decode(const uint8_t *data, size_t len, lv_image_dsc_t *out, char err[BG_ERR_LEN]);

typedef struct bg_gif bg_gif_t;
/** Opens a GIF held in `data` (PSRAM): checks size and frame count, decodes the first frame. On success the object owns `data`
 *  (freed by bg_gif_free); on failure the caller still owns it. */
bg_gif_t *bg_gif_open(uint8_t *data, size_t len, char err[BG_ERR_LEN]);
/** Decodes the next frame (wraps around at the end) into the canvas; `delay_ms` = the frame's own delay. False on a decode error. */
bool bg_gif_next(bg_gif_t *g, uint32_t *delay_ms);
/** The RGB565 canvas the frames are drawn into (valid until bg_gif_free). */
const lv_image_dsc_t *bg_gif_canvas(const bg_gif_t *g);
uint16_t bg_gif_frames(const bg_gif_t *g);
/** The canvas area (pixels, inclusive) the frames decoded since the last call changed; false = nothing changed. */
bool bg_gif_take_dirty(bg_gif_t *g, lv_area_t *area);
void bg_gif_free(bg_gif_t *g);

// ---------- bg_comp.c: the radar over a GIF, composed by the CPU ----------
/** Puts an opaque RGB565 image (GIF picture + radar canvas, black = see-through added up with saturation, the same result LVGL's
 *  additive blend gives) right above `canvas`, over the area of `gif_obj`, and composes it. `gif` is the GIF's canvas (kept by the
 *  caller until bg_comp_close / bg_comp_detach), `opa` the picture's dimming. False (nothing created) when it cannot be done: the
 *  caller falls back to the additive blend of the canvas. */
bool bg_comp_open(lv_obj_t *parent, lv_obj_t *gif_obj, lv_obj_t *canvas, const lv_image_dsc_t *gif, uint8_t opa);
bool bg_comp_active(void);
/** Deletes the image (LVGL thread, the screen is alive). */
void bg_comp_close(void);
/** The GIF canvas or the radar canvas is going away (screen deletion): stop reading them. The image itself dies with its screen. */
void bg_comp_detach(void);
void bg_comp_set_dim(uint8_t opa);
/** A GIF frame changed `rect` (GIF pixels, inclusive): composes it. The caller invalidates the screen area. */
void bg_comp_gif_changed(const lv_area_t *rect);
/** The radar canvas changed `rect` (canvas pixels, inclusive; NULL = all) or was shown / hidden: composes it. */
void bg_comp_canvas_changed(const lv_area_t *rect);
/** Radar-side composes since the last call (count, total microseconds); resets them. */
void bg_comp_take_radar_stats(uint32_t *calls, uint32_t *us);
