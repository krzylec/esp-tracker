#pragma once
#include "launcher.h"
#include "ui_theme.h"
#include "i18n.h"

extern const app_t APP_FLIGHTS, APP_CALC, APP_TILT,APP_SETUP, APP_SETTINGS, APP_CLOCK, APP_HOME, APP_PC, APP_CALENDAR, APP_WEATHER, APP_RADIO;

/** Creates a QR code widget (size in px, without border). Set its content with lv_qrcode_update(). */
lv_obj_t *app_make_qr(lv_obj_t *parent, int size);
