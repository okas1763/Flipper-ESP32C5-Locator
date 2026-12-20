#include "rssi_tracker.h"

#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "wifi_conn.h"
#include "wifi_scan.h"
#include "wire_client.h"

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_inited;
static bool s_active;
static uint8_t s_mac[6];

static wifi_radio_cfg_t s_pri;
static wifi_radio_cfg_t s_alt;
static bool s_has_alt;
static bool s_on_alt;
static int64_t s_last_roam_us;

static int8_t s_rssi;
static uint8_t s_heard_ch;
static uint8_t s_band_flags;
static bool s_have;
static bool s_fresh_pkt;
static uint16_t s_pkts;
static uint8_t s_speed = WIRE_SPEED_MED;
static int64_t s_last_us;
static int64_t s_start_us;

static bool mac_is_zero(const uint8_t mac[6])
{
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

bool rssi_tracker_init(void)
{
    s_inited = true;
    return true;
}

void rssi_tracker_on_ta(const uint8_t *addr2, int8_t rssi, uint8_t channel)
{
    if (!s_active || addr2 == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    if (s_active && memcmp(addr2, s_mac, 6) == 0) {
        int64_t now = esp_timer_get_time();
        if (!s_have || s_speed == WIRE_SPEED_FAST || (now - s_last_us) > 1500000LL) {
            s_rssi = rssi;
        } else {
            int diff = (int)rssi - (int)s_rssi;
            if (diff < 0) {
                diff = -diff;
            }
            /* Адаптивное сглаживание: при резком движении реагируем мгновенно, на месте гасим шум. */
            if (diff >= 8) {
                s_rssi = rssi;
            } else if (s_speed == WIRE_SPEED_QUAL) {
                s_rssi = (int8_t)(((int)s_rssi * 3 + (int)rssi) / 4);
            } else {
                s_rssi = (int8_t)(((int)s_rssi + (int)rssi) / 2);
            }
        }
        if (channel != 0) {
            s_heard_ch = channel;
            s_band_flags |= (channel > 14) ? WIRE_TRK_F_5 : WIRE_TRK_F_24;
        }
        s_have = true;
        s_fresh_pkt = true;
        if (s_pkts < 65535u) {
            s_pkts++;
        }
        s_last_us = now;
    }
    portEXIT_CRITICAL(&s_lock);
}

int rssi_tracker_start(const uint8_t mac[6])
{
    if (!s_inited) {
        return 3;
    }
    if ((mac[0] & 1u) != 0 || mac_is_zero(mac)) {
        return 1;
    }

    wifi_radio_cfg_t pri = { .channel = 1, .second = WIFI_SECOND_CHAN_NONE, .bw = WIFI_BW20 };
    wifi_radio_cfg_t alt = { 0 };
    bool has_alt = false;

    if (!wifi_conn_radio_idle()) {
        uint8_t current = 0;
        wifi_second_chan_t live = WIFI_SECOND_CHAN_NONE;
        if (esp_wifi_get_channel(&current, &live) == ESP_OK && current != 0) {
            pri.channel = current;
            pri.second = (uint8_t)live;
        }
        wifi_bandwidths_t bws = { WIFI_BW20, WIFI_BW20 };
        if (esp_wifi_get_bandwidths(WIFI_IF_STA, &bws) == ESP_OK) {
            pri.bw = pri.channel > 14 ? (uint8_t)bws.ghz_5g : (uint8_t)bws.ghz_2g;
        }
    } else if (!wifi_scan_find_radio_pair(mac, &pri, &alt, &has_alt)) {
        uint8_t current = 0;
        wifi_second_chan_t live = WIFI_SECOND_CHAN_NONE;
        if (esp_wifi_get_channel(&current, &live) == ESP_OK && current != 0) {
            pri.channel = current;
            pri.second = (uint8_t)live;
        }
        pri.bw = WIFI_BW20;
    }

    int tuned = wifi_radio_apply(pri.channel, pri.second, pri.bw);
    if (tuned != 0 && !wifi_conn_radio_idle()) {
        tuned = 0;
    }
    if (tuned != 0) {
        return tuned;
    }

    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    memcpy(s_mac, mac, 6);
    s_pri = pri;
    s_alt = alt;
    s_has_alt = has_alt;
    s_on_alt = false;
    s_last_roam_us = now;
    s_rssi = 0;
    s_heard_ch = pri.channel;
    s_band_flags = (pri.channel > 14) ? WIRE_TRK_F_5 : WIRE_TRK_F_24;
    s_have = false;
    s_fresh_pkt = false;
    s_pkts = 0;
    s_last_us = 0;
    s_start_us = now;
    s_active = true;
    portEXIT_CRITICAL(&s_lock);

    wifi_scan_promisc_set(true);
    wifi_survey_wake();
    return 0;
}

void rssi_tracker_stop(void)
{
    portENTER_CRITICAL(&s_lock);
    s_active = false;
    portEXIT_CRITICAL(&s_lock);

    /* Если активно живое прослушивание клиентов (SLST), не выключаем promiscuous. */
    if (!wifi_survey_is_listening()) {
        wifi_scan_promisc_set(false);
    }
    wifi_survey_release_track();
}

bool rssi_tracker_active(void)
{
    bool on;
    portENTER_CRITICAL(&s_lock);
    on = s_active;
    portEXIT_CRITICAL(&s_lock);
    return on;
}

void rssi_tracker_set_speed(uint8_t speed)
{
    if (speed > WIRE_SPEED_QUAL) {
        speed = WIRE_SPEED_MED;
    }
    portENTER_CRITICAL(&s_lock);
    s_speed = speed;
    portEXIT_CRITICAL(&s_lock);
}

bool rssi_tracker_pack(uint8_t body[LINK_RSSI_LEN])
{
    if (body == NULL) {
        return false;
    }
    int64_t now = esp_timer_get_time();
    uint8_t mac[6];
    int8_t rssi;
    uint8_t ch;
    uint8_t flags;
    uint16_t pkts;
    int64_t mark;

    portENTER_CRITICAL(&s_lock);
    if (!s_active) {
        portEXIT_CRITICAL(&s_lock);
        return false;
    }
    memcpy(mac, s_mac, 6);
    rssi = s_have ? s_rssi : (int8_t)WIRE_RSSI_NONE;
    ch = s_heard_ch;
    flags = s_band_flags;
    if (s_has_alt) {
        flags |= WIRE_TRK_F_ROAM;
    }
    if (s_fresh_pkt) {
        flags |= WIRE_TRK_F_FRESH;
        s_fresh_pkt = false;
    }
    pkts = s_pkts;
    mark = (s_have && s_last_us != 0) ? s_last_us : s_start_us;
    portEXIT_CRITICAL(&s_lock);

    int64_t age_ds = (mark != 0) ? ((now - mark) / 100000LL) : 255;
    if (age_ds < 0) age_ds = 0;
    if (age_ds > 255) age_ds = 255;

    memset(body, 0, LINK_RSSI_LEN);
    memcpy(body, "RSSI", 4);
    body[WIRE_RSSI_DBM] = (uint8_t)rssi;
    memcpy(body + WIRE_RSSI_MAC, mac, 6);
    body[WIRE_RSSI_AGE] = (uint8_t)age_ds;
    body[WIRE_RSSI_CHAN] = ch;
    body[WIRE_RSSI_FLAGS] = flags;
    body[WIRE_RSSI_PKTS] = (uint8_t)(pkts & 0xFFu);
    body[WIRE_RSSI_PKTS + 1u] = (uint8_t)(pkts >> 8);
    return true;
}

void rssi_tracker_retune(void)
{
    wifi_radio_cfg_t cfg;
    bool on;
    portENTER_CRITICAL(&s_lock);
    on = s_active;
    cfg = s_on_alt ? s_alt : s_pri;
    portEXIT_CRITICAL(&s_lock);
    if (!on) {
        return;
    }
    if (wifi_radio_apply(cfg.channel, cfg.second, cfg.bw) != 0 && wifi_conn_radio_idle()) {
        return;
    }
    wifi_scan_promisc_set(true);
}

void rssi_tracker_service_roam(void)
{
    if (!wifi_conn_radio_idle()) {
        return;
    }
    int64_t now = esp_timer_get_time();
    bool try_flip = false;
    wifi_radio_cfg_t target = { 0 };

    portENTER_CRITICAL(&s_lock);
    if (s_active && s_has_alt) {
        int64_t last_seen = (s_have && s_last_us != 0) ? s_last_us : s_start_us;
        /* Если тишина > 1.8 с и давно не проверяли парный диапазон — переключаемся туда. */
        if ((now - last_seen) > 1800000LL && (now - s_last_roam_us) > 1200000LL) {
            s_on_alt = !s_on_alt;
            s_last_roam_us = now;
            target = s_on_alt ? s_alt : s_pri;
            try_flip = true;
        }
    }
    portEXIT_CRITICAL(&s_lock);

    if (try_flip && target.channel != 0) {
        if (wifi_radio_apply(target.channel, target.second, target.bw) == 0) {
            wifi_scan_promisc_set(true);
        }
    }
}
