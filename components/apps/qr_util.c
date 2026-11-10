// Shared QR code helper: black modules on a white square (reliable to scan even on an AMOLED screen).
#include "apps_internal.h"

lv_obj_t *app_make_qr(lv_obj_t *parent, int size)
{
    lv_obj_t *q = lv_qrcode_create(parent);
    lv_qrcode_set_size(q, size);
    lv_qrcode_set_dark_color(q, lv_color_black());
    lv_qrcode_set_light_color(q, lv_color_white());
    lv_obj_set_style_border_color(q, lv_color_white(), 0);
    lv_obj_set_style_border_width(q, 6, 0);  // quiet zone
    lv_obj_set_style_radius(q, 4, 0);
    return q;
}
