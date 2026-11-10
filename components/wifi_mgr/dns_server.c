// Minimal DNS server for the captive portal: every name -> 192.168.4.1
#include <string.h>
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char *TAG = "dns";
static bool s_running;

static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (sock < 0 || bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind failed");
        if (sock >= 0) close(sock);
        s_running = false;
        vTaskDelete(NULL);
    }
    uint8_t buf[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12) continue;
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

void dns_server_start(void)
{
    if (s_running) return;
    s_running = true;
    xTaskCreate(dns_task, "dns", 4096, NULL, 3, NULL);
}
