#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include "gps.h"
#include "settings.h"
#include "driver/uart.h"
#include "driver/i2c_master.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nvs.h"

static const char *TAG = "gps";

#define GPS_UART UART_NUM_1
// External UART GPS pins (GPIO17/18 per the schematic, direction unconfirmed),
// so autodetect tries both orientations and 115200 / 9600 baud.
#define PIN_A 18
#define PIN_B 17

static const struct { int rx, tx; uint32_t baud; } COMBOS[] = {
    {PIN_A, PIN_B, 115200}, {PIN_B, PIN_A, 115200}, {PIN_A, PIN_B, 9600}, {PIN_B, PIN_A, 9600},
};
#define NCOMBOS (sizeof(COMBOS) / sizeof(COMBOS[0]))

static SemaphoreHandle_t s_mx;
static gps_status_t s_st;
static char s_recent[GPS_RECENT_LINES][GPS_LINE_MAX];
static int s_recent_n;
static int64_t s_last_frame_us;  // 64-bit: read and written only with s_mx held
static int64_t s_last_ack_us;    // same
static volatile bool s_sim;
static int s_gsa_fix;
static bool s_have_pos;          // a position was parsed (s_mx): without one lat / lon are the (0,0) of the zeroed status, not a fix

static int64_t last_frame_us(void)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    const int64_t t = s_last_frame_us;
    xSemaphoreGive(s_mx);
    return t;
}

// ---------- NMEA ----------
static bool nmea_checksum_ok(const char *s)
{
    if (s[0] != '$') return false;
    uint8_t c = 0;
    const char *p = s + 1;
    while (*p && *p != '*') c ^= (uint8_t)*p++;
    if (*p != '*') return false;
    return strtol(p + 1, NULL, 16) == c;
}

// ddmm.mmmm / dddmm.mmmm + hemisphere -> degrees; NAN when the field is empty or not a coordinate (range, minutes >= 60, hemisphere)
static double nmea_coord(const char *f, const char *hemi, int max_deg)
{
    if (!f[0]) return NAN;
    const double v = atof(f);
    if (!(v >= 0.0 && v < (max_deg + 1) * 100.0)) return NAN;  // also NaN / inf
    const int deg = (int)(v / 100);
    const double min = v - deg * 100;
    if (min >= 60.0 || deg > max_deg) return NAN;
    double r = deg + min / 60.0;
    if (r > max_deg) return NAN;  // e.g. 90 deg 30 min
    const char h = hemi[0];
    if (h == 'S' || h == 'W') r = -r;
    else if (h != 'N' && h != 'E') return NAN;
    return r;
}

// Both coordinates valid -> stored in s_st (s_mx held). A sentence that claims a fix with a bad position is counted and ignored.
static bool store_pos(const char *lat, const char *lat_h, const char *lon, const char *lon_h)
{
    const double la = nmea_coord(lat, lat_h, 90), lo = nmea_coord(lon, lon_h, 180);
    if (isnan(la) || isnan(lo)) { s_st.pos_rejected++; return false; }
    s_st.lat = la;
    s_st.lon = lo;
    s_have_pos = true;
    return true;
}

static int split(char *s, char **f, int max)
{
    int n = 0;
    f[n++] = s;
    for (; *s && n < max; s++) {
        if (*s == ',' || *s == '*') {
            *s = 0;
            f[n++] = s + 1;
        }
    }
    return n;
}

static void fmt_utc(const char *t, char *out)
{
    if (strlen(t) >= 6) snprintf(out, 12, "%.2s:%.2s:%.2s", t, t + 2, t + 4);
}

static void parse_line(const char *line)
{
    char buf[GPS_LINE_MAX];
    strlcpy(buf, line, sizeof(buf));
    char *f[20] = {0};
    for (int i = 0; i < 20; i++) f[i] = (char *)"";
    int n = split(buf, f, 20);
    if (n < 3 || strlen(f[0]) < 6) return;
    const char *type = f[0] + 3;  // skip "$GP"/"$GN"...
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (!strncmp(type, "GGA", 3) && n >= 10) {
        int q = atoi(f[6]);
        s_st.sats = atoi(f[7]);
        s_st.hdop = atof(f[8]);
        s_st.alt_m = atof(f[9]);
        fmt_utc(f[1], s_st.utc);
        if (q > 0) {
            s_st.fix = store_pos(f[2], f[3], f[4], f[5]) ? (s_gsa_fix >= 2 ? s_gsa_fix : 3) : 0;  // no position, no fix
        } else {
            s_st.fix = 0;
        }
    } else if (!strncmp(type, "RMC", 3) && n >= 10) {
        fmt_utc(f[1], s_st.utc);
        if (f[2][0] == 'A') {
            s_st.speed_kn = atof(f[7]);
            s_st.course = atof(f[8]);
            if (store_pos(f[3], f[4], f[5], f[6])) { if (!s_st.fix) s_st.fix = 2; }
            else s_st.fix = 0;
        } else {
            s_st.fix = 0;
        }
    } else if (!strncmp(type, "GSA", 3) && n >= 3) {
        s_gsa_fix = atoi(f[2]);
    }
    xSemaphoreGive(s_mx);
}

static void record_line(const char *line, bool ok)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (ok) { s_st.frames_ok++; s_last_frame_us = esp_timer_get_time(); }
    else s_st.frames_bad++;
    if (s_recent_n == GPS_RECENT_LINES) {
        memmove(s_recent[0], s_recent[1], sizeof(s_recent[0]) * (GPS_RECENT_LINES - 1));
        s_recent_n--;
    }
    strlcpy(s_recent[s_recent_n++], line, GPS_LINE_MAX);
    xSemaphoreGive(s_mx);
}

// returns true if the line is a valid NMEA sentence
static bool handle_line(const char *line)
{
    if (line[0] != '$') return false;
    bool ok = nmea_checksum_ok(line);
    record_line(line, ok);
    if (ok) parse_line(line);
    return ok;
}

// ---------- last known position ----------
static bool lastpos_load(double *lat, double *lon)
{
    nvs_handle_t h;
    double v[2];
    size_t len = sizeof(v);
    bool ok = false;
    if (nvs_open("tracker", NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_blob(h, "lastpos", v, &len) == ESP_OK && len == sizeof(v);
        nvs_close(h);
    }
    // NVS content is untrusted too: a damaged blob must not become the radar center
    if (ok && !(isfinite(v[0]) && isfinite(v[1]) && fabs(v[0]) <= 90.0 && fabs(v[1]) <= 180.0)) {
        ESP_LOGW(TAG, "stored last position is out of range: ignored");
        ok = false;
    }
    if (ok) { *lat = v[0]; *lon = v[1]; }
    return ok;
}

static void lastpos_save(double lat, double lon)
{
    // flash wear: write only after the position moved more than ~200 m, and at most every 10 minutes
    static double s_lat, s_lon;
    static int64_t s_t;
    static bool s_have;
    int64_t now = esp_timer_get_time();
    double dlat = (lat - s_lat) * 111000.0, dlon = (lon - s_lon) * 111000.0 * cos(lat * M_PI / 180.0);
    if (s_have && (now - s_t < 600000000LL || dlat * dlat + dlon * dlon < 200.0 * 200.0)) return;
    s_t = now;  // also after a failure: the retry comes with the next 10 minute window, not every minute
    nvs_handle_t h;
    double v[2] = {lat, lon};
    esp_err_t err = nvs_open("tracker", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, "lastpos", v, sizeof(v));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) { ESP_LOGW(TAG, "saving the last position failed: %s", esp_err_to_name(err)); return; }
    s_have = true; s_lat = lat; s_lon = lon;
}

void location_get(double *lat, double *lon, const char **src)
{
    settings_t s;
    settings_get(&s);
    if (s.loc_source == LOC_GPS) {
        gps_status_t g;
        gps_get_status(&g);
        if (g.fix > 0) { *lat = g.lat; *lon = g.lon; *src = "gps"; return; }
        double la, lo;
        if (lastpos_load(&la, &lo)) { *lat = la; *lon = lo; *src = "gps-last"; return; }
    }
    *lat = s.lat; *lon = s.lon; *src = "manual";
}

// ---------- simulation ----------
static void sim_step(int t)
{
    settings_t s;
    settings_get(&s);
    double lat = s.lat + 0.0005 * sin(t / 20.0), lon = s.lon + 0.0005 * cos(t / 20.0);
    char line[GPS_LINE_MAX], body[GPS_LINE_MAX - 8];
    int la = (int)fabs(lat), lo = (int)fabs(lon);
    snprintf(body, sizeof(body), "GPGGA,%02d%02d%02d.00,%02d%07.4f,%c,%03d%07.4f,%c,1,09,0.9,110.0,M,34.0,M,,",
             (t / 3600) % 24, (t / 60) % 60, t % 60, la, (fabs(lat) - la) * 60, lat >= 0 ? 'N' : 'S',
             lo, (fabs(lon) - lo) * 60, lon >= 0 ? 'E' : 'W');
    uint8_t c = 0;
    for (char *p = body; *p; p++) c ^= (uint8_t)*p;
    snprintf(line, sizeof(line), "$%s*%02X", body, c);
    handle_line(line);
    snprintf(body, sizeof(body), "GPGSA,A,3,01,03,05,07,09,11,13,15,17,,,,1.5,0.9,1.2");
    c = 0;
    for (char *p = body; *p; p++) c ^= (uint8_t)*p;
    snprintf(line, sizeof(line), "$%s*%02X", body, c);
    handle_line(line);
}

// ---------- task ----------
static void set_combo(int i)
{
    uart_set_pin(GPS_UART, COMBOS[i].tx, COMBOS[i].rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    uart_set_baudrate(GPS_UART, COMBOS[i].baud);
    uart_flush_input(GPS_UART);
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_st.rx_pin = COMBOS[i].rx; s_st.tx_pin = COMBOS[i].tx; s_st.baud = COMBOS[i].baud;
    snprintf(s_st.link, sizeof(s_st.link), "UART RX%d TX%d %u", COMBOS[i].rx, COMBOS[i].tx, (unsigned)COMBOS[i].baud);
    xSemaphoreGive(s_mx);
}

// ---------- I2C (LC76G on the -G board: write 0x50, read 0x54, protocol as in the Waveshare example) ----------
#define LC76G_ADDR_W 0x50
#define LC76G_ADDR_R 0x54
static i2c_master_dev_handle_t s_dev_w, s_dev_r;
static bool s_i2c;
#define I2C_LEN_MAX 4096  // a module buffer is never this full: a larger "length" is line noise (also what answers on 0x50/0x54 when no GPS is fitted)
#define I2C_REPROBE_US (30 * 1000000LL)
static char s_line[GPS_LINE_MAX];
static int s_ll;

// feeds bytes to the parser; true if a valid sentence was completed
static bool feed(const uint8_t *b, int n)
{
    bool any = false;
    for (int i = 0; i < n; i++) {
        char ch = (char)b[i];
        if (ch == '$') s_ll = 0;
        if (ch == '\n' || ch == '\r') {
            if (s_ll > 6) {
                s_line[s_ll] = 0;
                if (handle_line(s_line)) any = true;
            }
            s_ll = 0;
        } else if (s_ll < GPS_LINE_MAX - 1) {
            s_line[s_ll++] = ch;
        }
    }
    return any;
}

static void set_link(const char *s, int rx, int tx, uint32_t baud)
{
    xSemaphoreTake(s_mx, portMAX_DELAY);
    strlcpy(s_st.link, s, sizeof(s_st.link));
    s_st.rx_pin = rx; s_st.tx_pin = tx; s_st.baud = baud;
    xSemaphoreGive(s_mx);
}

static bool i2c_init_dev(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus || i2c_master_probe(bus, LC76G_ADDR_W, 100) != ESP_OK) return false;
    i2c_device_config_t c = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .scl_speed_hz = 100000};
    c.device_address = LC76G_ADDR_W;
    if (i2c_master_bus_add_device(bus, &c, &s_dev_w) != ESP_OK) { s_dev_w = NULL; return false; }
    c.device_address = LC76G_ADDR_R;
    if (i2c_master_bus_add_device(bus, &c, &s_dev_r) != ESP_OK) {
        i2c_master_bus_rm_device(s_dev_w);  // do not leak the first handle: this is retried periodically
        s_dev_w = s_dev_r = NULL;
        return false;
    }
    return true;
}

// one module poll (drains the module buffer in chunks); true if the module answered on I2C
static bool i2c_poll(void)
{
    static const uint8_t q[8] = {0x08, 0x00, 0x51, 0xAA, 0x04, 0x00, 0x00, 0x00};
    static uint8_t buf[1024];
    bool acked = false;
    for (int iter = 0; iter < 12; iter++) {
        uint8_t lenb[4];
        if (i2c_master_transmit(s_dev_w, q, sizeof(q), 200) != ESP_OK) return acked;
        vTaskDelay(pdMS_TO_TICKS(30));
        if (i2c_master_receive(s_dev_r, lenb, 4, 200) != ESP_OK) return acked;
        acked = true;
        xSemaphoreTake(s_mx, portMAX_DELAY);
        s_last_ack_us = esp_timer_get_time();
        xSemaphoreGive(s_mx);
        uint32_t len = lenb[0] | lenb[1] << 8 | lenb[2] << 16 | (uint32_t)lenb[3] << 24;
        static int dbg;
        if (dbg++ % 20 == 0) ESP_LOGD(TAG, "i2c poll: len=%u", (unsigned)len);
        if (len == 0) return true;
        if (len > I2C_LEN_MAX) {
            xSemaphoreTake(s_mx, portMAX_DELAY);
            const uint32_t bad = ++s_st.i2c_bad_len;
            xSemaphoreGive(s_mx);
            if (bad == 1 || bad % 100 == 0) ESP_LOGW(TAG, "i2c length %u rejected (limit %d), %u so far", (unsigned)len, I2C_LEN_MAX, (unsigned)bad);
            return true;
        }
        uint32_t n = len > sizeof(buf) ? sizeof(buf) : len;
        uint8_t cmd[8] = {0x00, 0x20, 0x51, 0xAA, n & 0xFF, (n >> 8) & 0xFF, (n >> 16) & 0xFF, (n >> 24) & 0xFF};
        if (i2c_master_transmit(s_dev_w, cmd, sizeof(cmd), 200) != ESP_OK) return true;
        vTaskDelay(pdMS_TO_TICKS(30));
        if (i2c_master_receive(s_dev_r, buf, n, 500) != ESP_OK) return true;
        static bool shown;
        if (!shown) { shown = true; ESP_LOGD(TAG, "i2c first data: %.70s", (char *)buf); }
        feed(buf, (int)n);
        if (len <= sizeof(buf)) return true;  // buffer drained
    }
    return acked;
}

static void gps_task(void *arg)
{
    s_i2c = i2c_init_dev();
    int idx = 0;
    bool locked = false;
    int64_t probe_start = 0, last_save = 0;
    int simt = 0;
    int64_t next_i2c_probe_us = esp_timer_get_time();
    if (s_i2c) {
        set_link("I2C 0x50/0x54 (LC76G)", -1, -1, 0);
        ESP_LOGI(TAG, "LC76G found on I2C (0x50/0x54)");
    } else {
        uart_config_t cfg = {.baud_rate = 115200, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
                             .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
                             .source_clk = UART_SCLK_DEFAULT};
        uart_driver_install(GPS_UART, 2048, 0, 0, NULL, 0);
        uart_param_config(GPS_UART, &cfg);
        set_combo(idx);
        ESP_LOGW(TAG, "no LC76G on I2C, probing UART module");
    }

    for (;;) {
        if (s_sim) {
            sim_step(simt++);
            xSemaphoreTake(s_mx, portMAX_DELAY);
            s_st.sim = true;
            xSemaphoreGive(s_mx);
            vTaskDelay(pdMS_TO_TICKS(1000));
        } else {
            xSemaphoreTake(s_mx, portMAX_DELAY);
            bool was_sim = s_st.sim;
            s_st.sim = false;
            xSemaphoreGive(s_mx);
            if (was_sim) {
                locked = false;
                xSemaphoreTake(s_mx, portMAX_DELAY);
                s_last_frame_us = 0;
                xSemaphoreGive(s_mx);
            }

            if (s_i2c) {
                i2c_poll();
                vTaskDelay(pdMS_TO_TICKS(400));
            } else {
                uint8_t b[128];
                int n = uart_read_bytes(GPS_UART, b, sizeof(b), pdMS_TO_TICKS(100));
                if (feed(b, n) && !locked) {
                    locked = true;
                    ESP_LOGI(TAG, "GPS module detected: RX=%d TX=%d %u baud", COMBOS[idx].rx, COMBOS[idx].tx,
                             (unsigned)COMBOS[idx].baud);
                }
                int64_t now = esp_timer_get_time();
                if (!locked) {
                    if (now - next_i2c_probe_us > I2C_REPROBE_US) {  // the module may only have been slow to start on the first look
                        next_i2c_probe_us = now;
                        xSemaphoreTake(s_mx, portMAX_DELAY);
                        s_st.i2c_reprobes++;
                        xSemaphoreGive(s_mx);
                        if (i2c_init_dev()) {
                            s_i2c = true;
                            set_link("I2C 0x50/0x54 (LC76G)", -1, -1, 0);
                            ESP_LOGI(TAG, "LC76G found on I2C (0x50/0x54) on a later probe");
                            continue;
                        }
                    }
                    if (now - probe_start > 2500000) {  // next combination
                        idx = (idx + 1) % NCOMBOS;
                        set_combo(idx);
                        probe_start = now;
                    }
                } else if (now - last_frame_us() > 10000000) {
                    locked = false;
                    probe_start = now;
                    ESP_LOGW(TAG, "lost data from GPS module");
                }
            }
        }

        // save last known position (every 60 s while fixed)
        int64_t now = esp_timer_get_time();
        if (now - last_save > 60000000) {
            gps_status_t g;
            gps_get_status(&g);
            if (g.fix > 0 && !g.sim) { lastpos_save(g.lat, g.lon); last_save = now; }
        }
    }
}

void gps_get_status(gps_status_t *out)
{
    if (!s_mx) { memset(out, 0, sizeof(*out)); out->last_frame_age_ms = UINT32_MAX; return; }  // gps_start failed
    xSemaphoreTake(s_mx, portMAX_DELAY);
    *out = s_st;
    int64_t now = esp_timer_get_time();
    out->last_frame_age_ms = s_last_frame_us ? (uint32_t)((now - s_last_frame_us) / 1000) : UINT32_MAX;
    out->module_present = (s_last_frame_us && (now - s_last_frame_us) < 10000000) ||
                          (s_last_ack_us && (now - s_last_ack_us) < 5000000);
    out->frames_recent = s_last_frame_us && (now - s_last_frame_us) < 10000000;
    if (!out->frames_recent || !s_have_pos) out->fix = 0;
    xSemaphoreGive(s_mx);
}

int gps_get_recent(char out[][GPS_LINE_MAX], int max)
{
    if (!s_mx) return 0;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    int n = s_recent_n < max ? s_recent_n : max;
    for (int i = 0; i < n; i++) strlcpy(out[i], s_recent[s_recent_n - n + i], GPS_LINE_MAX);
    xSemaphoreGive(s_mx);
    return n;
}

void gps_set_sim(bool on)
{
    s_sim = on;
}

esp_err_t gps_start(void)
{
    s_mx = xSemaphoreCreateMutex();
    if (!s_mx) { ESP_LOGE(TAG, "no memory for the mutex"); return ESP_ERR_NO_MEM; }
    memset(&s_st, 0, sizeof(s_st));
    strcpy(s_st.utc, "--:--:--");
    if (xTaskCreate(gps_task, "gps", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the task");
        vSemaphoreDelete(s_mx);
        s_mx = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
