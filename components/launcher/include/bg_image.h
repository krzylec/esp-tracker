#pragma once
// Background pictures (PNG, animated GIF) for the radar and the home screen. Four slots (BG_SLOT_* in settings.h): radar awake,
// radar screensaver, home awake, home screensaver (the clock screensaver counts as the home look).
//   bg_image.c  slot manager: the LVGL image object under everything else, loader task, GIF playback, status
//   bg_store.c  picture files in the "storage" flash partition (mounted by maptiles at /tiles) and the upload sink
//   bg_png.c    PNG header check and decoding (libpng)       bg_gif.c  GIF header check and frame decoding (AnimatedGIF of LVGL)
//   bg_comp.c   the radar canvas composed over a GIF by the CPU (one opaque image for LVGL to copy)
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"
#include "settings.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BG_ERR_LEN 80  // size of the error text buffers below

// Limits (checked on the file header before anything is decoded; the web panel shrinks pictures to fit them)
#define BG_PNG_MAX_DIM 466             // the screen
#define BG_GIF_MAX_DIM 240             // the screen refresh of a frame (~110 ms at 320 x 320) is the fps limit, not the decode: 240 plays about twice as smooth
#define BG_GIF_MAX_FRAMES 60
#define BG_FILE_MAX (1024u * 1024u)    // one file
#define BG_QUOTA_BYTES (1536u * 1024u) // all pictures together: the rest of the 3.9 MB partition stays with the map tile cache

typedef enum { BG_SCENE_RADAR = 0, BG_SCENE_HOME = 1 } bg_scene_t;

typedef struct {
    bool present;          // a file is stored for the slot
    const char *kind;      // "png", "gif" or "" (string literal)
    uint16_t w, h;         // picture size (0 when not known)
    uint32_t bytes;        // file size
    uint16_t frames;       // 1 for a PNG; GIF frames (0 = not read yet since boot)
    bool ok;               // the last upload check / load of the picture worked
    char err[BG_ERR_LEN];  // reason when !ok
} bg_info_t;

typedef struct {
    uint32_t quota;        // bytes the pictures may use together
    uint32_t used;         // bytes used by the stored pictures
    uint32_t free_bytes;   // bytes that can still be uploaded (quota and the flash partition considered)
} bg_quota_t;

typedef struct {
    uint32_t loads;        // successful picture loads since boot
    uint32_t decode_fail;  // loads / frames that failed (damaged file, no memory)
    uint32_t rejected;     // uploads refused (size, type, quota)
    uint32_t gif_fps_x10;  // GIF frame rate actually achieved, frames per second x 10 (0 = no GIF playing)
    uint32_t gif_target_fps_x10;  // rate asked for: the slower of the mode's cap and the file's own frame delays
    uint32_t gif_decode_ms;       // average decode time of one frame (LVGL thread)
    uint32_t gif_frame_ms;        // average time between two shown frames
    uint32_t gif_refr_ms;         // average LVGL refresh time (render + flush) while a GIF plays
    uint32_t gif_dropped;         // frame slots missed since boot: the previous frame was not done in time
    const char *radar_composite;  // how the radar canvas meets the picture: "none" (no picture), "additive" (LVGL blends the canvas on
                                  // every refresh: PNG, or no memory for the composite), "precomposed" (CPU composite, see bg_comp.c)
    uint32_t gif_area_px;         // average area refreshed per GIF frame (the changed rectangle of the frame), pixels
    uint32_t gif_comp_us;         // average composite time of a GIF frame (0 unless precomposed), microseconds
    uint32_t radar_comp_us;       // average composite time of one radar redraw rectangle inside the picture (precomposed), microseconds
    int8_t active_slot;    // slot on the screen, -1 = none
} bg_diag_t;

// ---------- LVGL thread ----------
/** Puts the background of `scene` at the bottom of `scr` (replaces the previous instance, one picture lives at a time). The picture
 *  shows when its slot is switched on; it is read and decoded by a short-lived task, so it appears a moment later. */
void bg_image_show(lv_obj_t *scr, bg_scene_t scene);
/** Frees the picture and its object (called before another screen is built). */
void bg_image_release(void);
/** The object drawn right above the picture (the radar canvas): its black stays transparent and the picture is seen under the
 *  radar. Over a PNG the canvas blends additively (set on the image itself: a style blend mode would make LVGL render the object
 *  through a temporary layer for every refreshed strip). Over a GIF, when the canvas is an RGB565 lv_canvas, an opaque image with the
 *  finished result lies above it instead (bg_comp.c) and the canvas stays plain; the owner then has to report every change of the
 *  canvas with bg_image_overlay_changed(). Cleared when either object is deleted. */
void bg_image_overlay(lv_obj_t *over);
/** The overlay canvas changed inside `rect` (canvas pixels, inclusive; NULL = everything) or was hidden / shown. Call it after the
 *  pixels are final and next to the invalidation of the same area (LVGL thread). Cheap and harmless without a GIF. */
void bg_image_overlay_changed(const lv_area_t *rect);
/** The screensaver started / ended: the screen switches to the other slot of its scene. */
void bg_image_set_saver(bool saver);

// ---------- any thread ----------
/** Re-evaluates what shows. `files` = a picture file changed (reload it); false = only the on/off or dim settings changed. */
void bg_image_changed(bool files);
/** Status of a slot (file, last check / load). */
void bg_image_info(int slot, bg_info_t *out);
void bg_image_quota(bg_quota_t *out);
void bg_image_diag(bg_diag_t *out);
/** Deletes the slot's picture. */
void bg_image_remove(int slot);

// ---------- upload (HTTP handler: begin, write chunks, end) ----------
typedef struct bg_upload bg_upload_t;
/** Starts storing `content_len` bytes into `slot` (replaces its picture once the header has been checked). NULL + text on refusal. */
bg_upload_t *bg_upload_begin(int slot, size_t content_len, char err[BG_ERR_LEN]);
/** Appends a chunk; the first chunk(s) are checked (type, dimensions). False + text on refusal: call bg_upload_abort(). */
bool bg_upload_write(bg_upload_t *u, const void *data, size_t n, char err[BG_ERR_LEN]);
/** All bytes received: checks the stored file (full decode of a PNG, frames of a GIF), keeps it and refreshes the screen. Frees `u`
 *  in every case; on failure the file is deleted. */
bool bg_upload_end(bg_upload_t *u, bg_info_t *info, char err[BG_ERR_LEN]);
/** Gives up (error, disconnect): deletes the partial file, frees `u`. */
void bg_upload_abort(bg_upload_t *u);

#ifdef __cplusplus
}
#endif
