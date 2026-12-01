#include "dsp_bridge.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

#define TAG "sigma_tcp"
#define CMD_WRITE 0x09
#define CMD_READ  0x0A
#define CMD_RESP  0x0B

static uint32_t be32(const uint8_t *p){return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3];}
static uint16_t be16(const uint8_t *p){return (uint16_t)((p[0]<<8)|p[1]);}
static void put32(uint8_t *p, uint32_t v){p[0]=v>>24;p[1]=v>>16;p[2]=v>>8;p[3]=v;}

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
    for (;;) {
        uint8_t cmd;
        if (recv_exact(s, &cmd, 1) < 0) return;

        if (cmd == CMD_WRITE) {
            uint8_t h[13];
            if (recv_exact(s, h, 13) < 0) return;
            uint8_t  safeload = h[0];
            uint32_t dataLen  = be32(h + 7);
            uint16_t addr     = be16(h + 11);
            if (dataLen > 0x20000) return;

#if CONFIG_DSP_BRIDGE_SAFELOAD
            if (safeload && dataLen <= 20 && (dataLen % 4) == 0) {
                uint8_t d[20];
                if (recv_exact(s, d, dataLen) < 0) return;
                adau1467_safeload(addr, dataLen / 4, d);
            } else
#endif
            {
                uint32_t off = 0;
                while (off < dataLen) {
                    int c = (dataLen - off) > sizeof(chunk) ? sizeof(chunk) : (int)(dataLen - off);
                    if (recv_exact(s, chunk, c) < 0) return;
                    adau1467_write(addr + off / 4, c, chunk);
                    off += c;
                }
            }
            /* на запись ответа нет */
        }
        else if (cmd == CMD_READ) {
            uint8_t h[11];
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
            resp[12] = 0;                 /* success */
            resp[13] = 0;
            send(s, resp, 14, 0);

            uint32_t off = 0;
            while (off < dataLen) {
                int c = (dataLen - off) > sizeof(chunk) ? sizeof(chunk) : (int)(dataLen - off);
                adau1467_read(addr + off / 4, c, chunk);
                send(s, chunk, c, 0);
                off += c;
            }
        }
        else {
            ESP_LOGW(TAG, "unknown cmd 0x%02X", cmd);
            return;
        }
    }
}

static void task(void *arg)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(CONFIG_DSP_BRIDGE_TCP_PORT);
    bind(ls, (struct sockaddr *)&a, sizeof(a));
    listen(ls, 1);
    ESP_LOGI(TAG, "SigmaStudio bridge listening on :%d", CONFIG_DSP_BRIDGE_TCP_PORT);
    for (;;) {
        int cs = accept(ls, NULL, NULL);
        if (cs < 0) continue;
        setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        ESP_LOGI(TAG, "SigmaStudio connected");
        handle(cs);
        close(cs);
        ESP_LOGI(TAG, "SigmaStudio disconnected");
    }
}

void sigma_tcp_start(void)
{
    xTaskCreate(task, "sigma_tcp", 6144, NULL, 5, NULL);
}