#include <stdint.h>

#include "ble_scan.h"
#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "rssi_tracker.h"
#include "spi_slave.h"
#include "webfs_server.h"
#include "wifi_conn.h"
#include "wifi_scan.h"
#include "zigbee_scan.h"

static const char *TAG = "c5";

void app_main(void)
{
    ESP_LOGW(TAG, "Пока USB-C модуля в компьютере, 5 В на GPIO Flipper выключены");
    ESP_LOGI(TAG, "ESP32-C5 Suite v3: Wi-Fi 2.4+5GHz + BLE + Zigbee + WebFS");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs %s", esp_err_to_name(err));
    } else if (!wifi_conn_init()) {
        ESP_LOGE(TAG, "wifi init failed");
    } else {
        if (!wifi_scan_init()) {
            ESP_LOGE(TAG, "scan init failed");
        }
        if (!rssi_tracker_init()) {
            ESP_LOGE(TAG, "rssi init failed");
        }
        webfs_init();
        if (!ble_scan_init()) {
            ESP_LOGE(TAG, "ble init failed");
        }
        if (!zigbee_scan_init()) {
            ESP_LOGE(TAG, "zigbee init failed");
        }
    }

    spi_slave_start();
}
