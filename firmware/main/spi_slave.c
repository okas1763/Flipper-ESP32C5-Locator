#include "spi_slave.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_common.h"
#include "driver/spi_slave.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ble_scan.h"
#include "link_cmd.h"
#include "rssi_tracker.h"
#include "webfs_server.h"
#include "wifi_conn.h"
#include "wifi_scan.h"
#include "zigbee_scan.h"

static const char *TAG = "spi";

#define C5_PIN_MOSI  0
#define C5_PIN_MISO  1
#define C5_PIN_CS    2
#define C5_PIN_SCK   3
#define C5_PIN_READY 4

#define SPI_HOST_C5 SPI2_HOST
#define XFER_BYTES  576

_Static_assert(XFER_BYTES >= 520u, "buffer shorter than the wire frame");
_Static_assert(XFER_BYTES % 64 == 0, "transfer length is not a multiple of the cache line");

static volatile bool s_use_ready;

static void ready_up(spi_slave_transaction_t *trans)
{
    (void)trans;
    if (s_use_ready) {
        gpio_set_level(C5_PIN_READY, 1);
    }
}

static void ready_down(spi_slave_transaction_t *trans)
{
    (void)trans;
    gpio_set_level(C5_PIN_READY, 0);
}

static void ensure_wifi_sta_ready(void)
{
    if (webfs_is_running()) webfs_stop();
    if (ble_scan_is_running()) ble_scan_stop();
    if (zigbee_scan_is_running()) zigbee_scan_stop();
}

static void on_survey_start(void *ctx, uint8_t flags, uint8_t speed)
{
    (void)ctx;
    ensure_wifi_sta_ready();
    wifi_survey_start(flags, speed);
}

static void on_survey_cancel(void *ctx)
{
    (void)ctx;
    wifi_survey_cancel();
}

static void on_survey_stat(void *ctx, link_stat_t *out)
{
    (void)ctx;
    wifi_survey_stat(out);
}

static size_t on_page_ap(void *ctx, uint16_t offset, uint8_t *dst, size_t cap)
{
    (void)ctx;
    return wifi_survey_page_ap(offset, dst, cap);
}

static size_t on_page_sta(void *ctx, uint16_t offset, uint8_t *dst, size_t cap)
{
    (void)ctx;
    return wifi_survey_page_sta(offset, dst, cap);
}

static size_t on_scan_cache(void *ctx, uint8_t flags, uint8_t *dst, size_t cap)
{
    (void)ctx;
    return wifi_survey_scan_cache(flags, dst, cap);
}

static size_t on_stas_cache(void *ctx, const uint8_t bssid[6], uint8_t *dst, size_t cap)
{
    (void)ctx;
    return wifi_survey_stas_cache(bssid, dst, cap);
}

static void on_trac(void *ctx, const uint8_t mac[6])
{
    (void)ctx;
    ensure_wifi_sta_ready();
    wifi_survey_pause_for_track();
    (void)rssi_tracker_start(mac);
}

static void on_tras(void *ctx)
{
    (void)ctx;
    rssi_tracker_stop();
    ble_track_stop();
    zigbee_track_stop();
}

static bool on_rssi(void *ctx, uint8_t body[LINK_RSSI_LEN])
{
    (void)ctx;
    if (ble_track_active()) {
        return ble_track_pack(body);
    }
    if (zigbee_track_active()) {
        return zigbee_track_pack(body);
    }
    return rssi_tracker_pack(body);
}

static void on_speed(void *ctx, uint8_t speed)
{
    (void)ctx;
    wifi_survey_set_speed(speed);
}

static void on_listen(void *ctx, const uint8_t bssid[6])
{
    (void)ctx;
    wifi_survey_listen(bssid);
}

static void on_listen_stop(void *ctx)
{
    (void)ctx;
    wifi_survey_listen_stop();
}

static void on_ssid(void *ctx, const uint8_t *data, uint8_t n)
{
    (void)ctx;
    char ssid[33];
    if (n > 32) n = 32;
    memset(ssid, 0, sizeof(ssid));
    if (n > 0 && data != NULL) {
        memcpy(ssid, data, n);
    }
    (void)wifi_conn_set_ssid(ssid, n);
}

static void on_pass(void *ctx, const uint8_t *data, uint8_t n)
{
    (void)ctx;
    char pass[64];
    if (n > 63) n = 63;
    memset(pass, 0, sizeof(pass));
    if (n > 0 && data != NULL) {
        memcpy(pass, data, n);
    }
    (void)wifi_conn_set_pass(pass, n);
    memset(pass, 0, sizeof(pass));
}

static void on_connect(void *ctx)
{
    (void)ctx;
    wifi_survey_pause_for_track();
    (void)wifi_conn_connect();
}

static void on_wifi_status(void *ctx, uint8_t *state, uint8_t *reason)
{
    (void)ctx;
    wifi_conn_read(state, reason);
}

static bool on_wifi_ip(void *ctx, uint8_t ip[4])
{
    (void)ctx;
    return wifi_conn_read_ip(ip);
}

static void on_arp_start(void *ctx)
{
    (void)ctx;
    wifi_arp_start();
}

static void on_arp_stat(void *ctx, link_arp_t *out)
{
    (void)ctx;
    if (out == NULL) return;
    wifi_arp_stat(&out->state, &out->done, &out->total, &out->found);
}

static size_t on_arp_page(void *ctx, uint16_t offset, uint8_t *dst, size_t cap)
{
    (void)ctx;
    return wifi_arp_page(offset, dst, cap);
}

static void on_ble_start(void *ctx)
{
    (void)ctx;
    if (webfs_is_running()) webfs_stop();
    wifi_survey_cancel();
    rssi_tracker_stop();
    if (zigbee_scan_is_running()) zigbee_scan_stop();
    ble_scan_start();
}

static void on_ble_stop(void *ctx)
{
    (void)ctx;
    ble_scan_stop();
}

static void on_ble_stat(void *ctx, uint8_t *running, uint8_t *rev, uint16_t *count, uint16_t *pkts)
{
    (void)ctx;
    ble_scan_stat(running, rev, count, pkts);
}

static size_t on_ble_page(void *ctx, uint16_t offset, uint8_t *dst, size_t cap)
{
    (void)ctx;
    return ble_scan_page(offset, dst, cap);
}

static void on_ble_trac(void *ctx, const uint8_t mac[6])
{
    (void)ctx;
    if (webfs_is_running()) webfs_stop();
    wifi_survey_cancel();
    rssi_tracker_stop();
    if (zigbee_scan_is_running()) zigbee_scan_stop();
    ble_track_start(mac);
}

static void on_zig_start(void *ctx, uint8_t channel)
{
    (void)ctx;
    if (webfs_is_running()) webfs_stop();
    wifi_survey_cancel();
    rssi_tracker_stop();
    if (ble_scan_is_running()) ble_scan_stop();
    zigbee_scan_start(channel);
}

static void on_zig_stop(void *ctx)
{
    (void)ctx;
    zigbee_scan_stop();
}

static void on_zig_stat(void *ctx, uint8_t *running, uint8_t *cur_ch, uint8_t *rev, uint16_t *count, uint16_t *pkts)
{
    (void)ctx;
    zigbee_scan_stat(running, cur_ch, rev, count, pkts);
}

static size_t on_zig_page(void *ctx, uint16_t offset, uint8_t *dst, size_t cap)
{
    (void)ctx;
    return zigbee_scan_page(offset, dst, cap);
}

static void on_zig_trac(void *ctx, uint8_t ch, uint16_t pan, uint16_t saddr, const uint8_t id6[6])
{
    (void)ctx;
    if (webfs_is_running()) webfs_stop();
    wifi_survey_cancel();
    rssi_tracker_stop();
    if (ble_scan_is_running()) ble_scan_stop();
    zigbee_track_start(ch, pan, saddr, id6);
}

static void on_fs_start(void *ctx, uint8_t band, const char *ssid, const char *pass)
{
    (void)ctx;
    if (ble_scan_is_running()) ble_scan_stop();
    if (zigbee_scan_is_running()) zigbee_scan_stop();
    (void)webfs_start(band, ssid, pass);
}

static void on_fs_stop(void *ctx)
{
    (void)ctx;
    webfs_stop();
}

static void on_fs_status(void *ctx, uint8_t out[20])
{
    (void)ctx;
    webfs_get_status(out);
}

static size_t on_fs_poll_job(void *ctx, uint8_t *dst, size_t cap)
{
    (void)ctx;
    return webfs_poll_job(dst, cap);
}

static void on_fs_submit_resp(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    webfs_submit_resp(data, len);
}

static const link_ops_t s_ops = {
    .survey_start = on_survey_start,
    .survey_cancel = on_survey_cancel,
    .survey_stat = on_survey_stat,
    .page_ap = on_page_ap,
    .page_sta = on_page_sta,
    .scan_cache = on_scan_cache,
    .stas_cache = on_stas_cache,
    .trac = on_trac,
    .tras = on_tras,
    .rssi = on_rssi,
    .set_speed = on_speed,
    .listen_bssid = on_listen,
    .listen_stop = on_listen_stop,
    .wifi_ssid = on_ssid,
    .wifi_pass = on_pass,
    .wifi_connect = on_connect,
    .wifi_status = on_wifi_status,
    .wifi_ip = on_wifi_ip,
    .arp_start = on_arp_start,
    .arp_stat = on_arp_stat,
    .arp_page = on_arp_page,
    .ble_start = on_ble_start,
    .ble_stop = on_ble_stop,
    .ble_stat = on_ble_stat,
    .ble_page = on_ble_page,
    .ble_trac = on_ble_trac,
    .zig_start = on_zig_start,
    .zig_stop = on_zig_stop,
    .zig_stat = on_zig_stat,
    .zig_page = on_zig_page,
    .zig_trac = on_zig_trac,
    .fs_start = on_fs_start,
    .fs_stop = on_fs_stop,
    .fs_status = on_fs_status,
    .fs_poll_job = on_fs_poll_job,
    .fs_submit_resp = on_fs_submit_resp,
};

static void init_ready(void)
{
    gpio_config_t ready = {
        .pin_bit_mask = 1ULL << C5_PIN_READY,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&ready) != ESP_OK) {
        ESP_LOGE(TAG, "ready gpio");
    }
    gpio_set_level(C5_PIN_READY, 0);
}

static bool init_bus(void)
{
    spi_bus_config_t bus = {
        .mosi_io_num = C5_PIN_MOSI,
        .miso_io_num = C5_PIN_MISO,
        .sclk_io_num = C5_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .data4_io_num = -1,
        .data5_io_num = -1,
        .data6_io_num = -1,
        .data7_io_num = -1,
        .max_transfer_sz = XFER_BYTES,
        .flags = SPICOMMON_BUSFLAG_GPIO_PINS,
    };
    spi_slave_interface_config_t slave = {
        .mode = 0,
        .spics_io_num = C5_PIN_CS,
        .queue_size = 1,
        .flags = 0,
        .post_setup_cb = ready_up,
        .post_trans_cb = ready_down,
    };
    esp_err_t err = spi_slave_initialize(SPI_HOST_C5, &bus, &slave, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi init %s", esp_err_to_name(err));
        return false;
    }
    gpio_set_pull_mode(C5_PIN_MOSI, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(C5_PIN_SCK, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(C5_PIN_CS, GPIO_PULLUP_ONLY);
    return true;
}

static void spi_task(void *arg)
{
    (void)arg;
    init_ready();
    if (!init_bus()) {
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    uint8_t *tx = spi_bus_dma_memory_alloc(SPI_HOST_C5, XFER_BYTES, 0);
    uint8_t *rx = spi_bus_dma_memory_alloc(SPI_HOST_C5, XFER_BYTES, 0);
    if (tx == NULL || rx == NULL) {
        ESP_LOGE(TAG, "dma alloc");
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    memset(tx, 0, XFER_BYTES);
    if (!link_self_check()) {
        ESP_LOGE(TAG, "frame vectors");
    }
    link_frame_write(tx, LINK_TYPE_ACK, NULL, 0);
    ESP_LOGI(TAG, "empty ack queued");

    bool link_up = false;
    bool handshake = false;
    for (;;) {
        s_use_ready = handshake;
        memset(rx, 0, XFER_BYTES);
        spi_slave_transaction_t trans = {
            .length = XFER_BYTES * 8,
            .tx_buffer = tx,
            .rx_buffer = rx,
            .flags = SPI_SLAVE_TRANS_DMA_BUFFER_ALIGN_AUTO,
        };
        esp_err_t err = spi_slave_transmit(SPI_HOST_C5, &trans, portMAX_DELAY);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "spi %s", esp_err_to_name(err));
            gpio_set_level(C5_PIN_READY, 0);
            continue;
        }
        if (trans.trans_len < 8u * 8u) {
            ESP_LOGW(TAG, "clocks %u bits", (unsigned)trans.trans_len);
            continue;
        }

        if (!link_up) {
            link_up = true;
            ESP_LOGI(TAG, "link up");
        }

        size_t nbytes = trans.trans_len / 8u;
        if (nbytes > XFER_BYTES) {
            nbytes = XFER_BYTES;
        }
        link_on_frame(rx, nbytes, tx, XFER_BYTES, &s_ops);
        handshake = true;
    }
}

void spi_slave_start(void)
{
    if (xTaskCreate(spi_task, "spi", 10240, NULL, 10, NULL) != pdPASS) {
        ESP_LOGE(TAG, "spi task");
    }
}
