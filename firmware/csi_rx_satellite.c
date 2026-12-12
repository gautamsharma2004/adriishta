/*
 * csi_rx_satellite_main.c
 * Flash this onto Satellite RXs.
 * Placed around the room on USB power banks/wall adapters.
 * Captures CSI strictly from TX_MAC and forwards compact 60-byte CSI frames via ESP-NOW to the Hub RX.
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "nvs_flash.h"

#define SAT_NODE_ID    1      
#define N_SUB          52
#define WIFI_CHANNEL   11
#define FORWARD_DIV    2       // Forward every 2nd packet (50 Hz per satellite) to prevent RF congestion

// Replace with your TX ESP32's STA MAC address
static const uint8_t TX_MAC[6] = {0x64, 0xE8, 0x33, 0x57, 0xF9, 0x20};
// Broadcast address so Hub RX receives forwarded packets without hardcoding Hub MAC
static const uint8_t HUB_BCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

#define CSI_MAGIC_WORD 0xC51A

typedef struct __attribute__((packed)) {
    uint16_t magic;        // 0xC51A
    uint8_t  rx_id;        // 1 or 2
    uint8_t  seq;
    uint32_t ms;
    int8_t   rssi;
    uint8_t  amp[N_SUB];   // 52 subcarriers
} csi_espnow_frame_t;

static QueueHandle_t fwd_q;
static volatile uint32_t rx_cnt = 0, fwd_cnt = 0;

static inline uint8_t amp8(int8_t im, int8_t re) {
    return (uint8_t)lroundf(sqrtf((float)(im * im + re * re)));
}

static void espnow_recv_cb(const esp_now_recv_info_t *recv_info, const uint8_t *data, int len) {
    // Required so ESP-NOW stack processes incoming broadcast frames from TX
}

void wifi_csi_rx_cb(void *ctx, wifi_csi_info_t *info) {
    if (!info || !info->buf || info->len < 128) return;
    
    rx_cnt++;
    if ((rx_cnt % FORWARD_DIV) != 0) return;

    csi_espnow_frame_t frame;
    frame.magic = CSI_MAGIC_WORD;
    frame.rx_id = SAT_NODE_ID;
    frame.seq   = (uint8_t)(rx_cnt & 0xFF);
    frame.ms    = (uint32_t)(esp_timer_get_time() / 100);
    frame.rssi  = info->rx_ctrl.rssi;

    const int8_t *b = info->buf; // LLTF: 64 x (imag, real)
    int k = 0;
    for (int i = 38; i <= 63; i++) frame.amp[k++] = amp8(b[2 * i], b[2 * i + 1]); // -26..-1
    for (int i = 1;  i <= 26; i++) frame.amp[k++] = amp8(b[2 * i], b[2 * i + 1]); // +1..+26

    xQueueSend(fwd_q, &frame, 0);
}

static void forward_task(void *arg) {
    csi_espnow_frame_t frame;
    while (1) {
        if (xQueueReceive(fwd_q, &frame, portMAX_DELAY)) {
            // Small slot offset (2 ms for ID 1, 5 ms for ID 2) to avoid colliding with TX or other satellite
            vTaskDelay(pdMS_TO_TICKS(SAT_NODE_ID * 2));
            if (esp_now_send(HUB_BCAST_MAC, (const uint8_t *)&frame, sizeof(frame)) == ESP_OK) {
                fwd_cnt++;
            }
        }
    }
}

void app_main(void) {
    nvs_flash_init();
    esp_netif_init();
    esp_event_loop_create_default();

    fwd_q = xQueueCreate(32, sizeof(csi_espnow_frame_t));
    xTaskCreate(forward_task, "sat_fwd", 4096, NULL, 5, NULL);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
    esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);

    esp_now_init();
    esp_now_register_recv_cb(espnow_recv_cb);

    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, HUB_BCAST_MAC, 6);
    peer.channel = WIFI_CHANNEL;
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    esp_now_add_peer(&peer);

    wifi_csi_config_t csi_config = {
        .lltf_en = true, .htltf_en = true, .stbc_htltf2_en = true,
        .ltf_merge_en = true, .channel_filter_en = true,
        .manu_scale = false, .shift = false
    };
    esp_wifi_set_csi_config(&csi_config);
    esp_wifi_set_csi_rx_cb(&wifi_csi_rx_cb, NULL);
    esp_wifi_set_csi(true);

    printf("Satellite RX #%d started on channel %d\n", SAT_NODE_ID, WIFI_CHANNEL);
}
