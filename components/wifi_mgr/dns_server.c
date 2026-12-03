// Minimal DNS server for the captive portal: every name -> 192.168.4.1, served on the access point address only.
#include <string.h>
#include <errno.h>
#include "lwip/sockets.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "wifi_mgr_internal.h"

#define DNS_PORT 53
#define DNS_TASK_STACK 4096
#define DNS_TASK_PRIO 3
#define DNS_RECV_TIMEOUT_MS 500   // lets the task notice a stop request
#define DNS_RETRY_STEP_MS 500     // pause after a failed open: step * streak, capped at step * max steps
#define DNS_RETRY_MAX_STEPS 6

static const char *TAG = "dns";
static TaskHandle_t s_task;
static volatile bool s_stop;
static SemaphoreHandle_t s_mx;    // guards s_task / s_stop (start and stop come from different tasks)

static int open_socket(void)
{
    // bind to the AP address only: the station side must not answer DNS for the home network
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ip;
    if (!ap || esp_netif_get_ip_info(ap, &ip) != ESP_OK || ip.ip.addr == 0) {
        ESP_LOGD(TAG, "AP interface has no address yet");
        return -1;
    }
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGD(TAG, "socket failed (errno %d)", errno);
        return -1;
    }
    struct timeval tv = {.tv_sec = 0, .tv_usec = DNS_RECV_TIMEOUT_MS * 1000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(DNS_PORT), .sin_addr.s_addr = ip.ip.addr};
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGD(TAG, "bind failed (errno %d)", errno);
        close(sock);
        return -1;
    }
    return sock;
}

static void serve(int sock)
{
    uint8_t buf[512];
    while (!s_stop) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12) continue;  // timeout (stop check) or runt packet
        // response: header + question + one A answer
        int qend = 12;
        while (qend < n && buf[qend]) qend += buf[qend] + 1;
        qend += 5;  // zero + QTYPE + QCLASS
        if (qend > n) continue;
        buf[2] = 0x81; buf[3] = 0x80;       // response, no error
        buf[6] = 0; buf[7] = 1;             // ANCOUNT = 1
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        static const uint8_t ans[] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, 192, 168, 4, 1};
        memcpy(buf + qend, ans, sizeof(ans));
        sendto(sock, buf, qend + sizeof(ans), 0, (struct sockaddr *)&from, fl);
    }
}

static void dns_task(void *arg)
{
    int fail_streak = 0;
    for (;;) {
        int sock = open_socket();
        if (sock >= 0) {
            fail_streak = 0;
            serve(sock);
            close(sock);
        } else if (!s_stop) {
            // retry with a growing but bounded pause (the AP address may appear a moment after the mode switch); log once per streak
            if (fail_streak == 0) ESP_LOGW(TAG, "DNS socket not available (errno %d), retrying", errno);
            if (fail_streak < DNS_RETRY_MAX_STEPS) fail_streak++;
            vTaskDelay(pdMS_TO_TICKS(DNS_RETRY_STEP_MS * fail_streak));
        }
        xSemaphoreTake(s_mx, portMAX_DELAY);
        // a stop that a quick start() cancelled while we were leaving: serve again instead of exiting
        if (s_stop) {
            s_task = NULL;
            xSemaphoreGive(s_mx);
            vTaskDelete(NULL);
        }
        xSemaphoreGive(s_mx);
    }
}

void dns_server_start(void)
{
    if (!s_mx) {  // first call comes from the single Wi-Fi start path, before any concurrent use
        s_mx = xSemaphoreCreateMutex();
        if (!s_mx) {
            ESP_LOGE(TAG, "mutex allocation failed");
            return;
        }
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_stop = false;  // also cancels a stop whose task has not left yet
    if (!s_task && xTaskCreate(dns_task, "dns", DNS_TASK_STACK, NULL, DNS_TASK_PRIO, &s_task) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "task creation failed: captive portal DNS is off");
    }
    xSemaphoreGive(s_mx);
}

void dns_server_stop(void)
{
    if (!s_mx) return;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    if (s_task) s_stop = true;  // the task leaves within DNS_RECV_TIMEOUT_MS and frees its stack
    xSemaphoreGive(s_mx);
}
