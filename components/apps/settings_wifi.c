// Settings, Wi-Fi part: saved networks, scan, password entry, connect and forget.
// Blocking Wi-Fi calls and flash writes run in one-shot tasks with an internal-RAM stack; the tasks only write the state below,
// the LVGL timer reads it.
#include <stdio.h>
#include <string.h>
#include "settings_internal.h"
#include "wifi_mgr.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define SCAN_MAX 16
#define JOB_STACK 4096
#define JOB_PRIO 4
#define CONNECT_TIMEOUT_US 30000000LL
#define PASS_MIN 8

typedef enum { JOB_CONNECT, JOB_FORGET } job_kind_t;
typedef enum { SCAN_IDLE, SCAN_RUNNING, SCAN_DONE } scan_state_t;

static wifi_saved_t s_saved[WIFI_MGR_MAX_NETWORKS];
static int s_saved_n;
static wifi_scan_entry_t s_scan_res[SCAN_MAX];
static volatile int s_scan_n;
static volatile int s_scan_state;
static int s_scan_built;  // scan state the current page was built for
static char s_sel_ssid[33];
static bool s_sel_open;
static int64_t s_conn_t0;

static struct {
    job_kind_t kind;
    char ssid[33];
    char pass[65];
    bool has_pass;
} s_job;
static volatile bool s_job_busy;

void set_wifi_reset(void)
{
    s_scan_built = -1;
}

// ---------- one-shot background jobs ----------
static void job_task(void *arg)
{
    if (s_job.kind == JOB_CONNECT) wifi_mgr_add_network(s_job.ssid, s_job.has_pass ? s_job.pass : NULL);
    else wifi_mgr_forget(s_job.ssid);
    memset(s_job.pass, 0, sizeof(s_job.pass));  // do not keep the Wi-Fi password in RAM
    s_job_busy = false;
    vTaskDelete(NULL);
}

static bool start_job(job_kind_t kind, const char *ssid, const char *pass)
{
    if (s_job_busy) return false;
    s_job_busy = true;
    s_job.kind = kind;
    strlcpy(s_job.ssid, ssid, sizeof(s_job.ssid));
    s_job.has_pass = pass != NULL;
    strlcpy(s_job.pass, pass ? pass : "", sizeof(s_job.pass));
    if (xTaskCreate(job_task, "set_job", JOB_STACK, NULL, JOB_PRIO, NULL) != pdPASS) { s_job_busy = false; return false; }
    return true;
}

static void scan_task(void *arg)
{
    s_scan_n = wifi_mgr_scan(s_scan_res, SCAN_MAX);
    s_scan_state = SCAN_DONE;
    vTaskDelete(NULL);
}

static void start_scan(void)
{
    if (s_scan_state == SCAN_RUNNING) return;
    s_scan_state = SCAN_RUNNING;
    s_scan_n = 0;
    if (xTaskCreate(scan_task, "set_scan", JOB_STACK, NULL, JOB_PRIO, NULL) != pdPASS) s_scan_state = SCAN_IDLE;
}

static void connect_to(const char *ssid, const char *pass)
{
    if (s_job_busy) return;  // a previous job is still running: ignore the tap
    strlcpy(s_sel_ssid, ssid, sizeof(s_sel_ssid));
    s_conn_t0 = esp_timer_get_time();
    if (!start_job(JOB_CONNECT, ssid, pass)) return;
    set_push(P_CONNECT);
}

// ---------- password page ----------
static void pass_connect_cb(lv_event_t *e)
{
    const char *t = g_set.ta ? lv_textarea_get_text(g_set.ta) : "";
    if (strlen(t) < PASS_MIN) { set_title(TR("Min 8 characters", "Min. 8 znaków"), UI_COL_AMBER); return; }
    if (s_job_busy) return;
    char pw[65];
    strlcpy(pw, t, sizeof(pw));
    set_nav_drop();  // replace the password page: back from the result goes to the scan list
    connect_to(s_sel_ssid, pw);
    memset(pw, 0, sizeof(pw));
}

static void pass_cancel_cb(lv_event_t *e) { set_pop(); }

void set_page_pass(void)
{
    lv_obj_set_hidden(g_set.list, true);
    lv_label_set_text(g_set.title, s_sel_ssid);  // verbatim: network names are case sensitive
    lv_obj_t *ta = lv_textarea_create(g_set.scr);
    lv_obj_set_size(ta, 300, 46);
    lv_obj_align(ta, LV_ALIGN_CENTER, 0, -108);
    lv_textarea_set_one_line(ta, true);
    lv_textarea_set_password_mode(ta, true);
    lv_textarea_set_max_length(ta, 63);
    lv_textarea_set_placeholder_text(ta, TR("Password", "Hasło"));
    lv_obj_set_style_text_font(ta, UI_FONT_S, 0);
    ui_theme_textarea(ta);
    set_extra_add(ta);
    g_set.ta = ta;
    lv_obj_t *kb = lv_keyboard_create(g_set.scr);
    lv_obj_set_size(kb, 380, 170);
    lv_obj_align(kb, LV_ALIGN_CENTER, 0, 27);
    lv_obj_set_style_text_font(kb, UI_FONT_S, 0);
    ui_theme_keyboard(kb);
    lv_keyboard_set_textarea(kb, ta);
    lv_obj_add_event_cb(kb, pass_connect_cb, LV_EVENT_READY, NULL);
    set_extra_add(kb);
    set_button(TR("Cancel", "Anuluj"), -70, 148, pass_cancel_cb, false);
    set_button(TR("Connect", "Połącz"), 70, 148, pass_connect_cb, true);
}

// ---------- pages ----------
void set_page_wifi(void)
{
    row_back();
    set_add_live(UI_COL_PHOSPHOR);
    row_text(TR("Scan for networks", "Szukaj sieci"), ">", A_SCAN);
    row_text(TR("Phone setup (QR code)", "Konfiguracja z telefonu (QR)"), ">", A_PHONE);
    s_saved_n = wifi_mgr_list_saved(s_saved, WIFI_MGR_MAX_NETWORKS);
    if (s_saved_n > 0) row_heading(TR("Saved networks", "Zapisane sieci"));
    for (int i = 0; i < s_saved_n; i++)
        row_text(s_saved[i].ssid, s_saved[i].current ? TR("connected", "połączono") : s_saved[i].visible ? TR("in range", "w zasięgu") : "", NAV(P_NET, i));
}

void set_page_scan(void)
{
    row_back();
    s_scan_built = s_scan_state;
    if (s_scan_state == SCAN_RUNNING) { row_info(TR("Scanning...", "Szukam..."), UI_COL_MUTED); return; }
    row_text(TR("Scan again", "Szukaj ponownie"), "", A_SCAN);
    if (s_scan_n == 0) { row_info(TR("No networks found", "Nie znaleziono sieci"), UI_COL_MUTED); return; }
    for (int i = 0; i < s_scan_n; i++) {
        char v[24];
        snprintf(v, sizeof(v), "%s%s %d", s_scan_res[i].open ? "" : LV_SYMBOL_EYE_CLOSE " ", s_scan_res[i].saved ? TR("saved", "zapisana") : "",
                 s_scan_res[i].rssi);
        row_text(s_scan_res[i].ssid[0] ? s_scan_res[i].ssid : TR("(hidden)", "(ukryta)"), v, A_PICK + (i << 8));
    }
}

void set_page_net(void)
{
    row_back();
    row_info(g_set.ctx >= 0 && g_set.ctx < s_saved_n ? s_saved[g_set.ctx].ssid : "", UI_COL_TEXT);
    row_text(TR("Connect", "Połącz"), "", A_CONNECT_SAVED);
    row_text(TR("Forget", "Zapomnij"), "", A_FORGET);
}

void set_page_connect(void)
{
    row_back();
    set_add_live(UI_COL_PHOSPHOR);
}

bool set_wifi_live_text(page_t page, char *b, size_t n)
{
    wifi_status_t w;
    if (page == P_WIFI) {
        wifi_mgr_get_status(&w);
        if (w.sta_connected) snprintf(b, n, TR("Connected to %s\n%s  %d dBm", "Połączono z %s\n%s  %d dBm"), w.ssid, w.ip, w.rssi);
        else if (w.setup_mode) snprintf(b, n, TR("Not connected. Setup network\n%s is on", "Brak połączenia. Sieć konfiguracyjna\n%s jest włączona"), WIFI_MGR_AP_SSID);
        else if (w.target[0]) snprintf(b, n, TR("Connecting to %s...", "Łączenie z %s..."), w.target);
        else snprintf(b, n, "%s", TR("Not connected", "Brak połączenia"));
        return true;
    }
    if (page == P_CONNECT) {
        wifi_mgr_get_status(&w);
        bool mine = w.sta_connected && !strcmp(w.ssid, s_sel_ssid);
        if (mine) snprintf(b, n, TR("Connected\n%s\nhttp://%s", "Połączono\n%s\nhttp://%s"), w.ssid, w.ip);
        else if (w.failed && !s_job_busy) snprintf(b, n, TR("Could not join %s\nWrong password or out of range", "Nie udało się połączyć z %s\nZłe hasło lub brak zasięgu"), s_sel_ssid);
        else if (esp_timer_get_time() - s_conn_t0 > CONNECT_TIMEOUT_US) snprintf(b, n, TR("Timed out joining %s", "Łączenie z %s trwało za długo"), s_sel_ssid);
        else snprintf(b, n, TR("Connecting to %s...", "Łączenie z %s..."), s_sel_ssid);
        return true;
    }
    return false;
}

// ---------- actions ----------
static void pick_scanned(int i)
{
    if (i < 0 || i >= s_scan_n || !s_scan_res[i].ssid[0]) return;  // hidden networks (empty name) cannot be picked
    strlcpy(s_sel_ssid, s_scan_res[i].ssid, sizeof(s_sel_ssid));
    s_sel_open = s_scan_res[i].open;
    if (s_scan_res[i].saved) connect_to(s_sel_ssid, NULL);
    else if (s_sel_open) connect_to(s_sel_ssid, "");
    else set_push(P_PASS);
}

bool set_wifi_action(int id, int arg)
{
    const int ctx = g_set.ctx;
    switch (id) {
    case A_SCAN:
        start_scan();
        if (g_set.page == P_SCAN) set_rebuild_async(); else set_push(P_SCAN);
        return true;
    case A_PHONE:  // the setup screen is otherwise shown once per no-network episode, so ask for it explicitly
        wifi_mgr_request_setup();
        launcher_show_setup();
        return true;
    case A_PICK: pick_scanned(arg); return true;
    case A_CONNECT_SAVED:
        if (ctx >= 0 && ctx < s_saved_n && !s_job_busy) {
            set_nav_drop();  // back from the result returns to the Wi-Fi page
            connect_to(s_saved[ctx].ssid, NULL);
        }
        return true;
    case A_FORGET:
        if (ctx >= 0 && ctx < s_saved_n && start_job(JOB_FORGET, s_saved[ctx].ssid, NULL)) set_pop();
        return true;
    default: return false;
    }
}

void set_wifi_tick(void)
{
    if (g_set.page == P_SCAN && s_scan_state != s_scan_built) set_rebuild_async();
    static bool job_was_busy;  // rebuild the Wi-Fi page once a forget/connect job has finished, so the list shows the new state
    if (job_was_busy && !s_job_busy && (g_set.page == P_WIFI || g_set.page == P_SCAN)) set_rebuild_async();
    job_was_busy = s_job_busy;
}
