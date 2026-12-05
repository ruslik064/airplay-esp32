#include "dsp_bridge.h"
#include "esp_log.h"
#include "esp_err.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include <string.h>
#include <stdlib.h>

#define TAG "sigma_tcp"
#define CMD_WRITE 0x09
#define CMD_READ  0x0A
#define CMD_RESP  0x0B

#define MAX_SIGMA_PKT_SIZE 0x20000

static volatile int  s_listen_fd = -1;
static volatile int  s_client_fd = -1;
static volatile bool s_stop_requested = false;

static void *alloc_buf(size_t size)
{
    if (size == 0) size = 1;
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = malloc(size);
    }
    return p;
}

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

static int send_exact(int s, const uint8_t *b, int n)
{
    int sent = 0;
    while (sent < n) {
        int r = send(s, b + sent, n - sent, 0);
        if (r <= 0) return -1;
        sent += r;
    }
    return 0;
}

static int recv_cmd(int s, uint8_t *cmd_out)
{
    for (int i = 0; i < 16; i++) {
        uint8_t b;
        if (recv_exact(s, &b, 1) < 0) return -1;
        if (b == CMD_WRITE || b == CMD_READ || b == CMD_RESP) {
            *cmd_out = b;
            return 0;
        }
        ESP_LOGW(TAG, "sync skip 0x%02X", b);
    }
    ESP_LOGE(TAG, "sync lost");
    return -1;
}

static void handle(int s)
{
    while (!s_stop_requested) {
        uint8_t cmd;
        if (recv_cmd(s, &cmd) < 0) return;

        /* Заголовок как для WRITE (0x09), так и для READ (0x0A) составляет 14 байт */
        uint8_t hdr[14];
        hdr[0] = cmd;
        if (recv_exact(s, hdr + 1, 13) < 0) return;

        if (cmd == CMD_WRITE) {
            uint8_t  safeload = hdr[1];
            uint8_t  channel  = hdr[2];
            uint32_t totalLen = be32(hdr + 3);
            uint8_t  chip     = hdr[7];
            uint32_t dataLen  = be32(hdr + 8);
            uint16_t addr     = be16(hdr + 12);

            ESP_LOGI(TAG, "WRITE: sl=%d ch=%d tl=%u chip=0x%02X dl=%u a=0x%04X",
                     safeload, channel, totalLen, chip, dataLen, addr);

            if (totalLen < 14 || totalLen > MAX_SIGMA_PKT_SIZE) {
                ESP_LOGE(TAG, "Invalid WRITE totalLen: %u", totalLen);
                return;
            }

            uint32_t bodyLen = totalLen - 14;
            uint8_t *buf = alloc_buf(bodyLen);
            if (!buf) {
                ESP_LOGE(TAG, "Out of memory for WRITE: %u bytes", bodyLen);
                return;
            }

            if (bodyLen > 0 && recv_exact(s, buf, bodyLen) < 0) {
                free(buf);
                return;
            }

            uint32_t writeLen = (dataLen <= bodyLen) ? dataLen : bodyLen;

#if CONFIG_DSP_BRIDGE_SAFELOAD
            if (safeload && writeLen >= 4 && writeLen <= 20 && (writeLen % 4) == 0) {
                ESP_LOGI(TAG, "SAFELOAD: a=0x%04X words=%u", addr, writeLen / 4);
                esp_err_t serr = adau1467_safeload(addr, writeLen / 4, buf);
                if (serr != ESP_OK) {
                    ESP_LOGE(TAG, "SAFELOAD failed: %s", esp_err_to_name(serr));
                    free(buf);
                    return;
                }
            } else
#endif
            if (writeLen > 0) {
                esp_err_t werr = adau1467_write_burst(addr, writeLen, buf);
                if (werr != ESP_OK) {
                    ESP_LOGE(TAG, "WRITE burst failed: %s", esp_err_to_name(werr));
                    free(buf);
                    return;
                }
            }
            free(buf);
        }
        else if (cmd == CMD_READ) {
            uint32_t totalLen = be32(hdr + 1);
            uint8_t  chip     = hdr[5];
            uint32_t dataLen  = be32(hdr + 6);
            uint16_t addr     = be16(hdr + 10);

            ESP_LOGI(TAG, "READ: tl=%u chip=0x%02X dl=%u a=0x%04X",
                     totalLen, chip, dataLen, addr);

            if (totalLen > 14) {
                if (totalLen > MAX_SIGMA_PKT_SIZE) {
                    ESP_LOGE(TAG, "Invalid READ totalLen: %u", totalLen);
                    return;
                }
                uint8_t dummy[64];
                uint32_t rem = totalLen - 14;
                while (rem > 0) {
                    int c = rem > sizeof(dummy) ? (int)sizeof(dummy) : (int)rem;
                    if (recv_exact(s, dummy, c) < 0) return;
                    rem -= c;
                }
            }

            if (dataLen > MAX_SIGMA_PKT_SIZE) {
                ESP_LOGE(TAG, "READ dataLen too big: %u", dataLen);
                return;
            }

            size_t pktLen = 14 + dataLen;
            uint8_t *outbuf = alloc_buf(pktLen);
            if (!outbuf) {
                ESP_LOGE(TAG, "Out of memory for READ: %u bytes", (unsigned)pktLen);
                return;
            }

            esp_err_t rerr = ESP_OK;
            if (dataLen > 0) {
                rerr = adau1467_read_burst(addr, dataLen, outbuf + 14);
            }

            outbuf[0]  = CMD_RESP;
            put32(outbuf + 1, pktLen);
            outbuf[5]  = chip;
            put32(outbuf + 6, dataLen);
            outbuf[10] = (uint8_t)(addr >> 8);
            outbuf[11] = (uint8_t)addr;
            outbuf[12] = (rerr == ESP_OK) ? 0 : 1;
            outbuf[13] = 0;

            if (rerr != ESP_OK) {
                ESP_LOGE(TAG, "READ burst failed: %s", esp_err_to_name(rerr));
            } else if (dataLen > 0 && dataLen <= 16) {
                ESP_LOG_BUFFER_HEX_LEVEL(TAG, outbuf + 14, dataLen, ESP_LOG_INFO);
            }

            if (send_exact(s, outbuf, pktLen) < 0) {
                free(outbuf);
                return;
            }
            free(outbuf);
        }
        else {
            ESP_LOGW(TAG, "unexpected CMD_RESP");
        }
    }
}

static void task(void *arg)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) {
        ESP_LOGE(TAG, "socket() failed");
        vTaskDelete(NULL);
        return;
    }

    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(CONFIG_DSP_BRIDGE_TCP_PORT);

    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(ls, 1) < 0) {
        ESP_LOGE(TAG, "bind/listen failed on port %d", CONFIG_DSP_BRIDGE_TCP_PORT);
        close(ls);
        vTaskDelete(NULL);
        return;
    }

    s_listen_fd = ls;
    ESP_LOGI(TAG, "listening on :%d", CONFIG_DSP_BRIDGE_TCP_PORT);

    while (!s_stop_requested) {
        int cs = accept(ls, NULL, NULL);
        if (cs < 0) break;

        s_client_fd = cs;
        setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        ESP_LOGI(TAG, "SigmaStudio connected");

        handle(cs);

        s_client_fd = -1;
        close(cs);
        ESP_LOGI(TAG, "SigmaStudio disconnected");
    }

    s_listen_fd = -1;
    close(ls);
    ESP_LOGI(TAG, "task exit");
    vTaskDelete(NULL);
}

esp_err_t sigma_tcp_start(void)
{
    if (s_listen_fd >= 0) return ESP_OK;
    s_stop_requested = false;
    xTaskCreatePinnedToCore(task, "sigma_tcp", 8192, NULL, 5, NULL,
                            CONFIG_DSP_BRIDGE_TASK_CORE);
    return ESP_OK;
}

void sigma_tcp_stop(void)
{
    s_stop_requested = true;

    int cfd = s_client_fd;
    if (cfd >= 0) {
        shutdown(cfd, SHUT_RDWR);
    }

    int lfd = s_listen_fd;
    if (lfd >= 0) {
        shutdown(lfd, SHUT_RDWR);
    }
}
