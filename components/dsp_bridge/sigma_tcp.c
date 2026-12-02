#include "dsp_bridge.h"
#include "esp_log.h"
#include "esp_err.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

#define TAG "sigma_tcp"
#define CMD_WRITE 0x09
#define CMD_READ  0x0A
#define CMD_RESP  0x0B

static volatile int  s_listen_fd = -1;
static volatile bool s_stop_requested = false;

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static uint16_t be16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static int recv_exact(int s, uint8_t *b, int n)
{
    int got = 0;
    while (got < n) {
        int r = recv(s, b + got, n - got, 0);
        if (r <= 0) return -1;
        got += r;
    }
    return 0;
}

static void handle(int s)
{
    uint8_t chunk[512];

    while (!s_stop_requested) {
        uint8_t cmd;
        if (recv_exact(s, &cmd, 1) < 0) return;

        if (cmd == CMD_WRITE) {
            uint8_t h[13];
            if (recv_exact(s, h, 13) < 0) return;

            uint8_t  safeload = h[0];
            uint32_t totalLen = be32(h + 1);
            uint32_t dataLen  = be32(h + 6);
            uint16_t addr     = be16(h + 10);

            if (dataLen > 0x20000) return;

#if CONFIG_DSP_BRIDGE_SAFELOAD
            if (safeload && dataLen >= 4 && dataLen <= 20 && (dataLen % 4) == 0) {
                uint8_t d[20];
                if (recv_exact(s, d, dataLen) < 0) return;
                if (adau1467_safeload(addr, dataLen / 4, d) != ESP_OK) return;
            } else
#endif
            {
                /* Читаем всё в буфер, затем одна атомарная burst-запись */
                uint8_t *buf = heap_caps_malloc(dataLen, MALLOC_CAP_SPIRAM);
                if (!buf) {
                    ESP_LOGE(TAG, "WRITE: no mem for %u bytes", dataLen);
                    return;
                }
                uint32_t off = 0;
                bool ok = true;
                while (off < dataLen) {
                    int c = (dataLen - off) > sizeof(chunk) ? (int)sizeof(chunk) : (int)(dataLen - off);
                    if (recv_exact(s, chunk, c) < 0) { ok = false; break; }
                    memcpy(buf + off, chunk, c);
                    off += c;
                }
                if (ok) {
                    if (adau1467_write_burst(addr, dataLen, buf) != ESP_OK) ok = false;
                }
                free(buf);
                if (!ok) return;
            }
        }
        else if (cmd == CMD_READ) {
            uint8_t h[12];
            if (recv_exact(s, h, 11) < 0) return;

            uint32_t dataLen = be32(h + 5);
            uint16_t addr    = be16(h + 9);

            if (dataLen > 0x20000) return;

            uint8_t resp[14];
            resp[0] = CMD_RESP;
            put32(resp + 1, 14 + dataLen);
            resp[5] = 0;
            put32(resp + 6, dataLen);
            resp[10] = (uint8_t)(addr >> 8);
            resp[11] = (uint8_t)addr;
            resp[12] = 0;
            resp[13] = 0;

            if (send(s, resp, 14, 0) < 0) return;

            /* Читаем всё в буфер, затем атомарная burst-чтение */
            uint8_t *buf = heap_caps_malloc(dataLen, MALLOC_CAP_SPIRAM);
            if (!buf) return;
            if (adau1467_read_burst(addr, dataLen, buf) != ESP_OK) {
                free(buf);
                return;
            }
            uint32_t off = 0;
            while (off < dataLen) {
                int c = (dataLen - off) > 512 ? 512 : (int)(dataLen - off);
                if (send(s, buf + off, c, 0) < 0) { free(buf); return; }
                off += c;
            }
            free(buf);
        }
        else {
            ESP_LOGW(TAG, "unknown cmd 0x%02X", cmd);
            uint8_t dump[32];
            int n = recv(s, dump, sizeof(dump), MSG_DONTWAIT);
            if (n > 0) ESP_LOG_BUFFER_HEX_LEVEL(TAG, dump, n, ESP_LOG_WARN);
        }
    }
}

static void task(void *arg)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) { vTaskDelete(NULL); return; }

    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(CONFIG_DSP_BRIDGE_TCP_PORT);

    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(ls, 1) < 0) {
        close(ls);
        vTaskDelete(NULL);
        return;
    }

    s_listen_fd = ls;
    ESP_LOGI(TAG, "listening on :%d", CONFIG_DSP_BRIDGE_TCP_PORT);

    while (!s_stop_requested) {
        int cs = accept(ls, NULL, NULL);
        if (cs < 0) break;
        setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        ESP_LOGI(TAG, "SigmaStudio connected");
        handle(cs);
        close(cs);
        ESP_LOGI(TAG, "SigmaStudio disconnected");
    }

    close(ls);
    s_listen_fd = -1;
    ESP_LOGI(TAG, "task exit");
    vTaskDelete(NULL);
}

esp_err_t sigma_tcp_start(void)
{
    if (s_listen_fd >= 0) return ESP_OK;  /* уже запущен */
    s_stop_requested = false;
    xTaskCreatePinnedToCore(task, "sigma_tcp", 8192, NULL, 5, NULL,
                            CONFIG_DSP_BRIDGE_TASK_CORE);
    return ESP_OK;
}

void sigma_tcp_stop(void)
{
    s_stop_requested = true;
    int fd = s_listen_fd;
    if (fd >= 0) {
        shutdown(fd, SHUT_RDWR);
        close(fd);
        s_listen_fd = -1;
    }
}