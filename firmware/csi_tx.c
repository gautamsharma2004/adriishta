#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_now.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "nvs_flash.h"
#include "esp_log.h"

static const char *TAG = "CSI_TX";

#define WIFI_CHANNEL   11
#define SEND_PERIOD_MS 10      // 100 Hz beacon rate
#define USE_BROADCAST  1       // 1 = broadcast to all 3 RX nodes simultaneously (recommended)

static uint8_t bcast_mac[ESP_NOW_ETH_ALEN] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
static uint8_t rx_mac[ESP_NOW_ETH_ALEN]    = {0x64, 0xE8, 0x33, 0x57, 0xB0, 0x5C};

static volatile uint32_t cb_ok = 0, cb_fail = 0;

// ESP-IDF v5.x send callback
static void send_cb(const uint8_t *mac_addr, esp_now_send_status_t status) {
    if (status == ESP_NOW_SEND_SUCCESS) cb_ok++;
    else cb_fail++;
}

void app_main(void) {
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE));

    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    ESP_LOGI(TAG, "=== TX NODE MAC (Copy this into TX_MAC on all 3 RX nodes): " MACSTR " ===", MAC2STR(mac));

    ESP_ERROR_CHECK(esp_now_init());
    ESP_ERROR_CHECK(esp_now_register_send_cb(send_cb));

    const uint8_t *dest = USE_BROADCAST ? bcast_mac : rx_mac;

    esp_now_peer_info_t peer_info = {};
    memcpy(peer_info.peer_addr, dest, ESP_NOW_ETH_ALEN);
    peer_info.channel = WIFI_CHANNEL;
    peer_info.ifidx = WIFI_IF_STA;
    peer_info.encrypt = false;
    ESP_ERROR_CHECK(esp_now_add_peer(&peer_info));

    // Lock PHY rate to HT20 MCS0 LGI so all 3 RX boards extract 64-subcarrier HT-LTF/LLTF CSI
    ESP_ERROR_CHECK(esp_wifi_config_espnow_rate(WIFI_IF_STA, WIFI_PHY_RATE_MCS0_LGI));

    ESP_LOGI(TAG, "Broadcasting %d Hz CSI beacons on Channel %d", 1000 / SEND_PERIOD_MS, WIFI_CHANNEL);

    uint8_t payload[100];
    memset(payload, 0xAA, sizeof(payload));
    payload[0] = 0xC5; // Marker distinguishing TX beacon payload from Satellite forwarded packets
    payload[1] = 0x00;

    uint32_t sent = 0, nomem = 0, other = 0;
    TickType_t last_wake = xTaskGetTickCount();

    while (1) {
        payload[2] = (uint8_t)(sent & 0xFF);
        esp_err_t err = esp_now_send(dest, payload, sizeof(payload));
        if (err == ESP_OK) sent++;
        else if (err == ESP_ERR_ESPNOW_NO_MEM) nomem++;
        else other++;

        if (((sent + nomem + other) % 500) == 0) {
            ESP_LOGI(TAG, "queued=%lu no_mem=%lu other_err=%lu | cb_ok=%lu cb_fail=%lu",
                     (unsigned long)sent, (unsigned long)nomem, (unsigned long)other,
                     (unsigned long)cb_ok, (unsigned long)cb_fail);
        }
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(SEND_PERIOD_MS));
    }
}
