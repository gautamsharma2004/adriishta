/*
 * csi_rx_hub_main.c
 * Flash this onto Hub RX #0 (the ESP32 connected to your Laptop via USB/UART).
 * Responsibilities:
 *   1. Captures its own local CSI (rx_id = 0) when packets arrive from TX_MAC.
 *   2. Receives forwarded CSI frames (magic == 0xC51A) from Satellite RX #1 and RX #2 via ESP-NOW.
 *   3. Streams unified CSV lines over UART to the Website (Web Serial API) or Python app:
 *      CSI_DATA,<rx_id>,<ms>,<rssi>,<sc0>,<sc1>,...,<sc51>
 *   4. Reads incoming UART commands from the Website (e.g. "MAC_FILTER:0", "MAC_FILTER:1", "STATUS").
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/uart.h"
#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "nvs_flash.h"

#define N_SUB          52
#define WIFI_CHANNEL   11
#define CSI_MAGIC_WORD 0xC51A

static const uint8_t TX_MAC[6] = {0x64, 0xE8, 0x33, 0x57, 0xF9, 0x20};
static volatile int filter_by_mac = 1; // Can be toggled live from the website via UART!

typedef struct {
    uint8_t  rx_id;        // 0 = Hub RX (local), 1 = Satellite RX 1, 2 = Satellite RX 2
    uint32_t ms;
    int8_t   rssi;
    uint8_t  amp[N_SUB];
} csi_pkt_t;

typedef struct __attribute__((packed)) {
    uint16_t magic;        // 0xC51A
    uint8_t  rx_id;        // 1 or 2
    uint8_t  seq;
    uint32_t ms;
    int8_t   rssi;
    uint8_t  amp[N_SUB];
} csi_espnow_frame_t;

static QueueHandle_t csi_q;

static volatile uint32_t dbg_total = 0, dbg_matched = 0, dbg_short = 0, dbg_qfull = 0;
static volatile uint32_t dbg_sat1 = 0, dbg_sat2 = 0;
static volatile uint16_t dbg_len = 0;
static volatile uint8_t  dbg_src[6] = {0};

static inline uint8_t amp8(int8_t im, int8_t re) {
    return (uint8_t)lroundf(sqrtf((float)(im * im + re * re)));
}

// ESP-NOW receive callback: intercepts forwarded CSI packets from Satellite RX #1 & #2
static void espnow_recv_cb(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len) {
    if (len == (int)sizeof(csi_espnow_frame_t) && data != NULL) {
        const csi_espnow_frame_t *f = (const csi_espnow_frame_t *)data;
        if (f->magic == CSI_MAGIC_WORD && (f->rx_id == 1 || f->rx_id == 2)) {
            if (f->rx_id == 1) dbg_sat1++;
            else dbg_sat2++;

            csi_pkt_t p;
            p.rx_id = f->rx_id;
            p.ms    = (uint32_t)(esp_timer_get_time() / 100); 
            p.rssi  = f->rssi;
            memcpy(p.amp, f->amp, N_SUB);

            if (xQueueSend(csi_q, &p, 0) != pdTRUE) dbg_qfull++;
        }
    }
}

// Local CSI callback for Hub RX #0
void wifi_csi_rx_cb(void *ctx, wifi_csi_info_t *info) {
    if (!info || !info->buf) return;
    dbg_total++;
    dbg_len = info->len;
    memcpy((void *)dbg_src, info->mac, 6);

    if (info->len < 128) { dbg_short++; return; }
    if (filter_by_mac && memcmp(info->mac, TX_MAC, 6) != 0) return;
    dbg_matched++;

    csi_pkt_t p;
    p.rx_id = 0; // Hub RX is Node 0
    p.ms    = (uint32_t)(esp_timer_get_time() / 1000);
    p.rssi  = info->rx_ctrl.rssi;

    const int8_t *b = info->buf; // LLTF: 64 x (imag, real)
    int k = 0;
    for (int i = 38; i <= 63; i++) p.amp[k++] = amp8(b[2 * i], b[2 * i + 1]); // -26..-1
    for (int i = 1;  i <= 26; i++) p.amp[k++] = amp8(b[2 * i], b[2 * i + 1]); // +1..+26

    if (xQueueSend(csi_q, &p, 0) != pdTRUE) dbg_qfull++;
}

static void print_task(void *arg) {
    csi_pkt_t p;
    char line[N_SUB * 4 + 64];
    while (1) {
        if (xQueueReceive(csi_q, &p, portMAX_DELAY)) {
            int n = snprintf(line, sizeof(line), "CSI_DATA,%u,%lu,%d",
                             (unsigned)p.rx_id, (unsigned long)p.ms, p.rssi);
            for (int i = 0; i < N_SUB; i++) {
                n += snprintf(line + n, sizeof(line) - n, ",%u", p.amp[i]);
            }
            line[n++] = '\n';
            line[n] = 0;
            fputs(line, stdout);
        }
    }
}

// Bidirectional UART listener so the Website can send commands back to Hub RX
static void uart_cmd_task(void *arg) {
    char buf[64];
    int idx = 0;
    while (1) {
        int c = fgetc(stdin);
        if (c == '\n' || c == '\r') {
            if (idx > 0) {
                buf[idx] = 0;
                if (strcmp(buf, "MAC_FILTER:0") == 0) {
                    filter_by_mac = 0;
                    printf("ACK,MAC_FILTER=0\n");
                } else if (strcmp(buf, "MAC_FILTER:1") == 0) {
                    filter_by_mac = 1;
                    
                } else if (strcmp(buf, "STATUS") == 0) {
                    printf("ACK,STATUS,rx0=%lu,sat1=%lu,sat2=%lu,filter=%d\n",
                           (unsigned long)dbg_matched, (unsigned long)dbg_sat1,
                           (unsigned long)dbg_sat2, filter_by_mac);
                }
                idx = 0;
            }
        } else if (idx < (int)sizeof(buf) - 1) {
            buf[idx++] = (char)c;
        }
    }
}

static void dbg_task(void *arg) {
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        printf("DBG,csi=%lu,rx0=%lu,sat1=%lu,sat2=%lu,short=%lu,qfull=%lu,src=%02x:%02x:%02x:%02x:%02x:%02x\n",
               (unsigned long)dbg_total, (unsigned long)dbg_matched,
               (unsigned long)dbg_sat1, (unsigned long)dbg_sat2,
               (unsigned long)dbg_short, (unsigned long)dbg_qfull,
               dbg_src[0], dbg_src[1], dbg_src[2], dbg_src[3], dbg_src[4], dbg_src[5]);
    }
}

void app_main(void) {
    esp_log_level_set("*", ESP_LOG_NONE);
    nvs_flash_init();
    esp_netif_init();
    esp_event_loop_create_default();

    csi_q = xQueueCreate(128, sizeof(csi_pkt_t));
    xTaskCreate(print_task, "csi_print", 4096, NULL, 5, NULL);
    xTaskCreate(uart_cmd_task, "uart_cmd", 3072, NULL, 4, NULL);
    xTaskCreate(dbg_task, "csi_dbg", 3072, NULL, 3, NULL);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);

    esp_now_init();
    esp_now_register_recv_cb(espnow_recv_cb);

    wifi_csi_config_t csi_config = {
        .lltf_en = true, .htltf_en = true, .stbc_htltf2_en = true,
        .ltf_merge_en = true, .channel_filter_en = true,
        .manu_scale = false, .shift = false
    };
    esp_wifi_set_csi_config(&csi_config);
    esp_wifi_set_csi_rx_cb(&wifi_csi_rx_cb, NULL);
    esp_wifi_set_csi(true);
}
