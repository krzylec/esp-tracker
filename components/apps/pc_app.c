// PC monitor: CPU / RAM / GPU gauges and a few numbers streamed by tools/pc_agent.py over the USB cable (see components/pcmon).
#include <stdio.h>
#include <string.h>
#include "apps_internal.h"
#include "pcmon.h"
#include "ui_geom.h"

#define NHIST PCMON_HIST

static lv_timer_t *s_timer;
static lv_obj_t *s_title, *s_host;
static lv_obj_t *s_arc_cpu, *s_arc_ram, *s_arc_gpu;
static lv_obj_t *s_big, *s_big_cap;
static lv_obj_t *s_l1, *s_l2, *s_l3, *s_l4;
static lv_obj_t *s_spark;
static lv_obj_t *s_wait1, *s_wait2, *s_wait3;
static lv_point_precise_t s_pts[NHIST];
static int s_shown_live = -1;  // visibility state of the live widgets (-1 = not applied yet)
static int s_gpu_vis = -1;

static uint32_t load_color(int pct)
{
    return pct < 60 ? 0x3ddc84 : pct < 85 ? 0xffa030 : 0xff5252;
}

static void set_text(lv_obj_t *l, const char *t)
{
    if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

static void set_vis(lv_obj_t *o, bool v)
{
    if (v) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *mk_label(lv_obj_t *scr, const lv_font_t *f, uint32_t col, int y, int w)
{
    lv_obj_t *l = lv_label_create(scr);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(l, w);
    lv_label_set_text(l, "");
    lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
    return l;
}

// gauge ring: radius `r` (outer), 14 px wide, 270 degrees open at the bottom
static lv_obj_t *mk_arc(lv_obj_t *scr, int r, uint32_t col)
{
    lv_obj_t *a = lv_arc_create(scr);
    lv_obj_set_size(a, 2 * r, 2 * r);
    lv_obj_center(a);
    lv_arc_set_rotation(a, 135);
    lv_arc_set_bg_angles(a, 0, 270);
    lv_arc_set_range(a, 0, 100);
    lv_arc_set_value(a, 0);
    lv_obj_remove_style(a, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(a, 14, LV_PART_MAIN);
    lv_obj_set_style_arc_width(a, 14, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(a, lv_color_hex(0x20252c), LV_PART_MAIN);
    lv_obj_set_style_arc_color(a, lv_color_hex(col), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(a, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(a, 0, 0);
    lv_obj_set_style_pad_all(a, 0, 0);
    return a;
}

static void fmt_rate(char *b, size_t n, float kbs)
{
    if (kbs < 0) snprintf(b, n, "--");
    else if (kbs >= 1024) snprintf(b, n, "%.1f MB/s", kbs / 1024.0f);
    else snprintf(b, n, "%.0f KB/s", kbs);
}

static void refresh(lv_timer_t *t)
{
    pcmon_data_t d;
    pcmon_get(&d);
    bool live = d.connected;
    if ((int)live != s_shown_live) {
        s_shown_live = live;
        s_gpu_vis = -1;
        lv_obj_t *liveobj[] = {s_arc_cpu, s_arc_ram, s_arc_gpu, s_big, s_big_cap, s_l1, s_l2, s_l3, s_l4, s_spark, s_host};
        for (unsigned i = 0; i < sizeof(liveobj) / sizeof(liveobj[0]); i++) set_vis(liveobj[i], live);
        set_vis(s_wait1, !live);
        set_vis(s_wait2, !live);
        set_vis(s_wait3, !live);
    }
    if (!live) return;

    char b[64], c[24], e[24];
    set_text(s_host, d.host[0] ? d.host : "PC");

    if (d.cpu >= 0) {
        lv_arc_set_value(s_arc_cpu, d.cpu);
        lv_obj_set_style_arc_color(s_arc_cpu, lv_color_hex(load_color(d.cpu)), LV_PART_INDICATOR);
        snprintf(b, sizeof(b), "%d%%", d.cpu);
        lv_obj_set_style_text_color(s_big, lv_color_hex(load_color(d.cpu)), 0);
    } else {
        lv_arc_set_value(s_arc_cpu, 0);
        snprintf(b, sizeof(b), "--");
    }
    set_text(s_big, b);

    lv_arc_set_value(s_arc_ram, d.ram >= 0 ? d.ram : 0);
    lv_obj_set_style_arc_color(s_arc_ram, lv_color_hex(load_color(d.ram >= 0 ? d.ram : 0)), LV_PART_INDICATOR);
    if ((int)(d.gpu >= 0) != s_gpu_vis) { s_gpu_vis = d.gpu >= 0; set_vis(s_arc_gpu, d.gpu >= 0); }
    if (d.gpu >= 0) {
        lv_arc_set_value(s_arc_gpu, d.gpu);
        lv_obj_set_style_arc_color(s_arc_gpu, lv_color_hex(load_color(d.gpu)), LV_PART_INDICATOR);
    }

    // line 1: RAM
    if (d.ram_total_gb > 0 && d.ram_used_gb >= 0) snprintf(b, sizeof(b), "RAM %d%%  %.1f/%.0f GB", d.ram, d.ram_used_gb, d.ram_total_gb);
    else if (d.ram >= 0) snprintf(b, sizeof(b), "RAM %d%%", d.ram);
    else snprintf(b, sizeof(b), "RAM --");
    set_text(s_l1, b);
    // line 2: GPU
    if (d.gpu >= 0) {
        int n = snprintf(b, sizeof(b), "GPU %d%%", d.gpu);
        if (d.gpu_temp >= 0) n += snprintf(b + n, sizeof(b) - n, "  %d C", d.gpu_temp);
        if (d.vram >= 0) snprintf(b + n, sizeof(b) - n, "  VR %d%%", d.vram);
    } else {
        snprintf(b, sizeof(b), "GPU --");
    }
    set_text(s_l2, b);
    // line 3: CPU temperature and disk
    int n = 0;
    b[0] = 0;
    if (d.cpu_temp >= 0) n += snprintf(b + n, sizeof(b) - n, "CPU %d C  ", d.cpu_temp);
    if (d.disk >= 0) n += snprintf(b + n, sizeof(b) - n, TR("Disk %d%%", "Dysk %d%%"), d.disk);
    if (!n) snprintf(b, sizeof(b), TR("Temps: not available", "Brak temperatur"));
    set_text(s_l3, b);
    // line 4: network
    fmt_rate(c, sizeof(c), d.net_up_kbs);
    fmt_rate(e, sizeof(e), d.net_dn_kbs);
    snprintf(b, sizeof(b), TR("Up %s  Dn %s", "Wys. %s  Odb. %s"), c, e);
    set_text(s_l4, b);

    // sparkline of the CPU history (60 s), 130 x 26 px
    for (int i = 0; i < NHIST; i++) {
        s_pts[i].x = i * 130 / (NHIST - 1);
        s_pts[i].y = 26 - d.cpu_hist[i] * 26 / 100;
    }
    lv_line_set_points(s_spark, s_pts, NHIST);
}

static void pc_create(lv_obj_t *scr)
{
    pcmon_start();  // idempotent: normally already started at boot
    s_title = mk_label(scr, UI_FONT_M, 0xffffff, -208, ui_chord_w(25, 20));
    lv_obj_add_flag(s_title, LV_OBJ_FLAG_HIDDEN);  // the rings use the whole screen: no title

    s_arc_cpu = mk_arc(scr, 205, 0x3ddc84);
    s_arc_ram = mk_arc(scr, 177, 0x4dd0ff);
    s_arc_gpu = mk_arc(scr, 149, 0xb388ff);

    s_host = mk_label(scr, UI_FONT_S, 0x8b929c, -100, 190);  // inside the rings, under the title
    s_big_cap = mk_label(scr, UI_FONT_S, 0x8b929c, -64, 120);
    lv_label_set_text(s_big_cap, "CPU");
    s_big = mk_label(scr, UI_FONT_XL, 0xffffff, -28, 160);
    s_l1 = mk_label(scr, UI_FONT_S, 0x4dd0ff, 18, 210);
    s_l2 = mk_label(scr, UI_FONT_S, 0xb388ff, 40, 210);
    s_l3 = mk_label(scr, UI_FONT_S, 0xe8eaed, 62, 200);
    s_l4 = mk_label(scr, UI_FONT_S, 0x8b929c, 84, 190);

    s_spark = lv_line_create(scr);
    lv_obj_set_style_line_width(s_spark, 2, 0);
    lv_obj_set_style_line_color(s_spark, lv_color_hex(0x3ddc84), 0);
    lv_obj_set_style_line_opa(s_spark, LV_OPA_70, 0);
    lv_obj_align(s_spark, LV_ALIGN_CENTER, 0, 118);
    for (int i = 0; i < NHIST; i++) { s_pts[i].x = i * 130 / (NHIST - 1); s_pts[i].y = 26; }
    lv_line_set_points(s_spark, s_pts, NHIST);

    s_wait1 = mk_label(scr, UI_FONT_M, 0xe8eaed, -40, 260);
    lv_label_set_text(s_wait1, TR("Waiting for\nthe PC agent", "Czekam na\nagenta PC"));
    s_wait2 = mk_label(scr, UI_FONT_S, 0x3ddc84, 30, 300);
    lv_label_set_text(s_wait2, "python tools/pc_agent.py");
    s_wait3 = mk_label(scr, UI_FONT_S, 0x8b929c, 70, 280);
    lv_label_set_text(s_wait3, TR("Connect the USB cable to the PC\n(needs psutil and pyserial)", "Podłącz kabel USB do PC\n(wymaga psutil i pyserial)"));

    s_shown_live = -1;  // forces the first refresh to apply the visibility
    s_gpu_vis = -1;
    s_timer = lv_timer_create(refresh, 1000, NULL);
    refresh(s_timer);
}

static void pc_destroy(void)
{
    if (s_timer) { lv_timer_delete(s_timer); s_timer = NULL; }
    s_wait1 = s_wait2 = s_wait3 = NULL;
}

// monitor icon: screen with a stand and a small load graph
static void icon_pc(lv_layer_t *layer, const lv_area_t *area, uint32_t color)
{
    int cx = (area->x1 + area->x2) / 2, cy = (area->y1 + area->y2) / 2;
    lv_draw_rect_dsc_t r;
    lv_draw_rect_dsc_init(&r);
    r.bg_opa = LV_OPA_TRANSP;
    r.border_color = lv_color_hex(color);
    r.border_width = 3;
    r.radius = 4;
    lv_area_t a = {cx - 22, cy - 18, cx + 22, cy + 10};
    lv_draw_rect(layer, &r, &a);
    lv_draw_line_dsc_t l;
    lv_draw_line_dsc_init(&l);
    l.color = lv_color_hex(color);
    l.width = 3;
    l.round_start = l.round_end = 1;
    l.p1.x = cx; l.p1.y = cy + 10; l.p2.x = cx; l.p2.y = cy + 18;
    lv_draw_line(layer, &l);
    l.p1.x = cx - 10; l.p1.y = cy + 19; l.p2.x = cx + 10; l.p2.y = cy + 19;
    lv_draw_line(layer, &l);
    l.width = 2;  // load graph inside the screen
    l.p1.x = cx - 14; l.p1.y = cy + 3; l.p2.x = cx - 6; l.p2.y = cy - 6;
    lv_draw_line(layer, &l);
    l.p1.x = cx - 6; l.p1.y = cy - 6; l.p2.x = cx + 2; l.p2.y = cy + 1;
    lv_draw_line(layer, &l);
    l.p1.x = cx + 2; l.p1.y = cy + 1; l.p2.x = cx + 12; l.p2.y = cy - 10;
    lv_draw_line(layer, &l);
}

const app_t APP_PC = {.name = "PC", .name_pl = "PC", .icon = LV_SYMBOL_HOME, .color = 0x4dd0ff, .create = pc_create, .destroy = pc_destroy,
                      .draw_icon = icon_pc, .auto_hide = true, .visible = pcmon_seen};
