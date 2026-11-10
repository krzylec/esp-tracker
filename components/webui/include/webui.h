#pragma once
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Startuje serwer HTTP (port 80) z panelem ustawien. Wymaga settings_init() i wifi_mgr_start(). */
esp_err_t webui_start(void);

#ifdef __cplusplus
}
#endif
