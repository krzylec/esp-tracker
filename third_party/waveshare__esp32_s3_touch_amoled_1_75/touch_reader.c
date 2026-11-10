/*
 * Local addition: reliable touch input (replaces esp_lv_adapter's touch reader).
 *
 * The adapter reads the CST9217 only from LVGL's input timer (every 33 ms, later while a frame renders), and only after an INT
 * pulse. A short tap that starts and ends between two of those reads was lost, and a failed read (the chip answers without its
 * ACK byte now and then) was ignored, which could swallow the release, so the next tap looked like a drag. Here a small task reads
 * the chip as soon as INT fires and keeps polling while a finger is down, so the release is always seen. Every press, move and
 * release goes into a queue; the LVGL read callback hands them over one by one with continue_reading, so a tap that came and went
 * between two LVGL reads still arrives as press + release.
 */
#include "bsp_touch_reader.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "touch";

#define TR_QUEUE_LEN 24          // events between two LVGL reads (a long frame plus a fast swipe)
#define TR_POLL_MS 10            // poll period while a finger is down (the chip reports at ~100 Hz)
#define TR_IDLE_POLL_MS 30       // without the INT line: poll at LVGL's own pace
#define TR_MAX_MISSES 12         // failed reads in a row while down (~120 ms without a valid report) count as a release
#define TR_STACK 3072            // internal RAM, like the other I2C tasks (gps, imu): the I2C driver fills buffers on this stack
#define TR_START_DELAY_MS 300    // first read only after the boot-time I2C setup (IMU, GPS, PMU) is done
#define TR_ERR_LOG_EVERY 200     // failed reads are normal now and then: log only every N-th
#define TR_PRIO 7                // above the LVGL task (6) on the same core: a long frame must not delay a touch read
#define TR_CORE 1                // next to LVGL: core 0 carries Wi-Fi, TLS and the flights task

typedef struct {
    int16_t x, y;
    bool pressed;
} tr_event_t;

static esp_lcd_touch_handle_t s_tp;
static QueueHandle_t s_queue;
static TaskHandle_t s_task;
static bool s_irq;         // INT callback registered: sleep until it fires while no finger is down
static tr_event_t s_last;  // what LVGL saw last (only touched from the LVGL read callback)

static void IRAM_ATTR tr_isr(esp_lcd_touch_handle_t tp)
{
    BaseType_t woken = pdFALSE;
    if (s_task) vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

// moves may be dropped when the queue is full, presses and releases never (the oldest event makes room)
static void tr_push(const tr_event_t *ev, bool edge)
{
    if (xQueueSend(s_queue, ev, 0) == pdTRUE || !edge) return;
    tr_event_t old;
    xQueueReceive(s_queue, &old, 0);
    xQueueSend(s_queue, ev, 0);
}

// true with the first touch point after a valid report; false when the read failed (keep the previous state)
static bool tr_read_chip(bool *down, int16_t *x, int16_t *y)
{
    if (esp_lcd_touch_read_data(s_tp) != ESP_OK) return false;
    esp_lcd_touch_point_data_t pt[1];
    uint8_t n = 0;
    if (esp_lcd_touch_get_data(s_tp, pt, &n, 1) != ESP_OK) return false;
    *down = n > 0;
    if (n > 0) {
        *x = (int16_t)pt[0].x;
        *y = (int16_t)pt[0].y;
    }
    return true;
}

static void tr_task(void *arg)
{
    bool down = false;
    int misses = 0;
    uint32_t errors = 0;
    tr_event_t cur = {0};
    vTaskDelay(pdMS_TO_TICKS(TR_START_DELAY_MS));
    ulTaskNotifyTake(pdTRUE, 0);  // the first read below also clears a report pending since boot (it holds INT low)
    for (bool first = true;; first = false) {
        if (!first) ulTaskNotifyTake(pdTRUE, down ? pdMS_TO_TICKS(TR_POLL_MS) : s_irq ? portMAX_DELAY : pdMS_TO_TICKS(TR_IDLE_POLL_MS));
        bool now_down;
        int16_t x = cur.x, y = cur.y;
        if (!tr_read_chip(&now_down, &x, &y)) {
            if (errors++ % TR_ERR_LOG_EVERY == 0) ESP_LOGW(TAG, "touch read failed (%lu so far)", (unsigned long)errors);
            if (down && ++misses >= TR_MAX_MISSES) now_down = false;  // the chip went quiet: the finger is gone
            else continue;
        } else {
            misses = 0;
        }
        if (now_down) {
            const bool edge = !down;
            if (edge || x != cur.x || y != cur.y) {
                cur = (tr_event_t){.x = x, .y = y, .pressed = true};
                tr_push(&cur, edge);
            }
            down = true;
        } else if (down) {
            cur.pressed = false;
            tr_push(&cur, true);
            down = false;
        }
    }
}

static void tr_lvgl_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    tr_event_t ev;
    if (xQueueReceive(s_queue, &ev, 0) == pdTRUE) {
        s_last = ev;
        data->continue_reading = uxQueueMessagesWaiting(s_queue) > 0;  // hand over the rest in this same LVGL cycle
    }
    data->point.x = s_last.x;
    data->point.y = s_last.y;
    data->state = s_last.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

lv_indev_t *bsp_touch_reader_start(esp_lcd_touch_handle_t tp, lv_display_t *disp)
{
    ESP_RETURN_ON_FALSE(tp && disp && !s_task, NULL, TAG, "bad args or already started");
    s_tp = tp;
    s_queue = xQueueCreate(TR_QUEUE_LEN, sizeof(tr_event_t));
    ESP_RETURN_ON_FALSE(s_queue, NULL, TAG, "no memory for the touch queue");
    // The CST9217 driver pulses its reset line after a few failed reads, and that line also resets the AMOLED panel: a busy I2C
    // bus could blank the screen and stall the LVGL flush. It was needed only for the init above, so take it away from the driver.
    tp->config.rst_gpio_num = GPIO_NUM_NC;
    if (xTaskCreatePinnedToCore(tr_task, "touch", TR_STACK, NULL, TR_PRIO, &s_task, TR_CORE) != pdPASS) {
        ESP_LOGE(TAG, "touch task not started");
        vQueueDelete(s_queue);
        s_queue = NULL;
        return NULL;
    }
    s_irq = esp_lcd_touch_register_interrupt_callback(tp, tr_isr) == ESP_OK;
    if (!s_irq) ESP_LOGW(TAG, "no touch interrupt: polling every %d ms", TR_IDLE_POLL_MS);

    if (esp_lv_adapter_lock((uint32_t)-1) != ESP_OK) {
        ESP_LOGE(TAG, "LVGL lock failed");
        return NULL;
    }
    lv_indev_t *indev = lv_indev_create();
    if (indev) {
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, tr_lvgl_read);
        lv_indev_set_display(indev, disp);
    }
    esp_lv_adapter_unlock();
    if (!indev) ESP_LOGE(TAG, "no memory for the LVGL input device");
    return indev;
}
