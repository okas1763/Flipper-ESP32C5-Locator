#include "zigbee_scan.h"

#include <string.h>

#include "esp_attr.h"
#include "esp_ieee802154.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "wire_client.h"

static const char *TAG = "zigbee";

#define ZIG_MAX_DEVS 64u
#define ZIG_RING_SZ  32u
#define ZIG_HDR_CAP  32u

typedef struct {
    uint8_t len;
    uint8_t channel;
    int8_t rssi;
    uint8_t lqi;
    uint8_t hdr[ZIG_HDR_CAP];
} zig_rx_item_t;

typedef struct {
    uint8_t id6[6];
    uint8_t ext[8];
    uint16_t pan_id;
    uint16_t short_addr;
    uint8_t channel;
    int8_t rssi;
    uint8_t lqi;
    uint8_t flags;
    uint16_t pkts;
    int64_t last_us;
} zig_dev_t;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static zig_rx_item_t s_ring[ZIG_RING_SZ];
static volatile uint32_t s_ring_head;
static volatile uint32_t s_ring_tail;

static bool s_inited;
static volatile bool s_radio_on;
static volatile bool s_running;
static volatile uint8_t s_fixed_ch; /* 0 = hop 11..26 */
static volatile uint8_t s_cur_ch = 11;
static TaskHandle_t s_task;

static zig_dev_t s_devs[ZIG_MAX_DEVS];
static uint16_t s_dev_n;
static uint8_t s_rev;
static uint16_t s_total_pkts;

/* Трекер RSSI */
static bool s_trk_active;
static uint8_t s_trk_id6[6];
static uint16_t s_trk_pan;
static uint16_t s_trk_short;
static uint8_t s_trk_ch;
static bool s_trk_have;
static int8_t s_trk_rssi;
static int64_t s_trk_last_us;
static uint16_t s_trk_pkts;

static void IRAM_ATTR on_rx_done(uint8_t *frame, esp_ieee802154_frame_info_t *info)
{
    if (frame != NULL && info != NULL) {
        uint8_t flen = frame[0];
        if (flen >= 5u) {
            uint32_t head = s_ring_head;
            uint32_t next = (head + 1u) % ZIG_RING_SZ;
            if (next != s_ring_tail) {
                zig_rx_item_t *it = &s_ring[head];
                uint8_t copy = flen > ZIG_HDR_CAP ? ZIG_HDR_CAP : flen;
                it->len = copy;
                it->channel = info->channel;
                it->rssi = info->rssi;
                it->lqi = info->lqi;
                memcpy(it->hdr, frame + 1, copy);
                s_ring_head = next;
            }
        }
    }
    if (frame != NULL) {
        esp_ieee802154_receive_handle_done(frame);
    }
}

static void make_id6(uint8_t out[6], uint16_t pan_id, uint16_t short_addr, bool has_ext, const uint8_t ext[8])
{
    if (has_ext) {
        /* IEEE EUI-64 (LE в кадре) -> 6-байтный уникальный ключ (OUI + хвост) */
        out[0] = ext[7];
        out[1] = ext[6];
        out[2] = ext[5];
        out[3] = ext[2];
        out[4] = ext[1];
        out[5] = ext[0];
    } else {
        out[0] = 0x5Au; /* 'Z' */
        out[1] = 0x42u; /* 'B' */
        out[2] = (uint8_t)(pan_id >> 8);
        out[3] = (uint8_t)(pan_id & 0xFFu);
        out[4] = (uint8_t)(short_addr >> 8);
        out[5] = (uint8_t)(short_addr & 0xFFu);
    }
}

static void parse_frame(const zig_rx_item_t *it)
{
    if (it->len < 5u) return;
    uint16_t fcf = (uint16_t)it->hdr[0] | ((uint16_t)it->hdr[1] << 8);
    uint8_t ftype = (uint8_t)(fcf & 0x07u);
    if (ftype == 2u) {
        /* ACK не несёт адреса отправителя */
        return;
    }
    bool pan_comp = ((fcf >> 6) & 1u) != 0;
    uint8_t dst_mode = (uint8_t)((fcf >> 10) & 0x03u);
    uint8_t src_mode = (uint8_t)((fcf >> 14) & 0x03u);

    if (src_mode != 2u && src_mode != 3u) {
        return;
    }

    size_t pos = 3u; /* FCF (2) + Seq (1) */
    uint16_t dst_pan = 0xFFFFu;
    if (dst_mode == 2u) {
        if (pos + 4u > it->len) return;
        dst_pan = (uint16_t)it->hdr[pos] | ((uint16_t)it->hdr[pos + 1u] << 8);
        pos += 4u;
    } else if (dst_mode == 3u) {
        if (pos + 10u > it->len) return;
        dst_pan = (uint16_t)it->hdr[pos] | ((uint16_t)it->hdr[pos + 1u] << 8);
        pos += 10u;
    }

    uint16_t src_pan = dst_pan;
    if (!pan_comp || dst_mode == 0u) {
        if (pos + 2u > it->len) return;
        src_pan = (uint16_t)it->hdr[pos] | ((uint16_t)it->hdr[pos + 1u] << 8);
        pos += 2u;
    }

    uint16_t src_short = 0xFFFFu;
    uint8_t src_ext[8];
    memset(src_ext, 0, sizeof(src_ext));
    bool has_ext = false;

    if (src_mode == 2u) {
        if (pos + 2u > it->len) return;
        src_short = (uint16_t)it->hdr[pos] | ((uint16_t)it->hdr[pos + 1u] << 8);
    } else {
        if (pos + 8u > it->len) return;
        memcpy(src_ext, it->hdr + pos, 8);
        has_ext = true;
    }

    uint8_t id6[6];
    make_id6(id6, src_pan, src_short, has_ext, src_ext);

    uint8_t flags = 0;
    if (has_ext) flags |= WIRE_ZIG_F_EXT64;
    if (!has_ext && src_short == 0x0000u) flags |= WIRE_ZIG_F_COORD;
    if (ftype == 0u) flags |= WIRE_ZIG_F_BEACON;

    int64_t now = esp_timer_get_time();

    portENTER_CRITICAL(&s_lock);
    s_total_pkts++;

    if (s_trk_active) {
        bool match = (memcmp(id6, s_trk_id6, 6) == 0);
        if (!match && s_trk_pan != 0xFFFFu && src_pan == s_trk_pan &&
            s_trk_short != 0xFFFFu && src_short == s_trk_short) {
            match = true;
        }
        if (match) {
            s_trk_rssi = wire_smooth(s_trk_rssi, it->rssi, WIRE_SPEED_MED, s_trk_have);
            s_trk_have = true;
            s_trk_last_us = now;
            s_trk_ch = it->channel;
            s_trk_pkts++;
        }
    }

    int idx = -1;
    for (uint16_t i = 0; i < s_dev_n; i++) {
        if (memcmp(s_devs[i].id6, id6, 6) == 0) {
            idx = (int)i;
            break;
        }
    }
    if (idx < 0 && s_dev_n < ZIG_MAX_DEVS) {
        idx = (int)s_dev_n++;
        memset(&s_devs[idx], 0, sizeof(s_devs[idx]));
        memcpy(s_devs[idx].id6, id6, 6);
        s_devs[idx].pan_id = src_pan;
        s_devs[idx].short_addr = src_short;
        s_rev++;
    }
    if (idx >= 0) {
        zig_dev_t *d = &s_devs[idx];
        d->channel = it->channel;
        d->rssi = it->rssi;
        d->lqi = it->lqi;
        d->flags |= flags;
        if (has_ext) memcpy(d->ext, src_ext, 8);
        if (src_short != 0xFFFFu) d->short_addr = src_short;
        if (src_pan != 0xFFFFu) d->pan_id = src_pan;
        d->pkts++;
        d->last_us = now;
    }
    portEXIT_CRITICAL(&s_lock);
}

static void radio_enable_on_channel(uint8_t ch)
{
    if (ch < 11u || ch > 26u) ch = 11u;
    if (!s_radio_on) {
        esp_ieee802154_event_cb_list_t cbs = {0};
        cbs.rx_done_cb = on_rx_done;
        esp_ieee802154_event_callback_list_register(cbs);
        if (esp_ieee802154_enable() != ESP_OK) {
            ESP_LOGE(TAG, "ieee802154 enable failed");
            return;
        }
        esp_ieee802154_set_promiscuous(true);
        esp_ieee802154_set_rx_when_idle(true);
        s_radio_on = true;
    }
    s_cur_ch = ch;
    esp_ieee802154_set_channel(ch);
    esp_ieee802154_receive();
}

static void radio_disable_now(void)
{
    if (s_radio_on) {
        esp_ieee802154_sleep();
        esp_ieee802154_disable();
        esp_ieee802154_event_callback_list_unregister();
        s_radio_on = false;
    }
}

static void zig_task(void *arg)
{
    (void)arg;
    uint8_t ch = 11u;
    int64_t last_hop = 0;

    for (;;) {
        if (!s_running) {
            radio_disable_now();
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        uint8_t target_ch = s_fixed_ch;
        int64_t now = esp_timer_get_time();
        if (!s_radio_on) {
            ch = (target_ch >= 11u && target_ch <= 26u) ? target_ch : 11u;
            radio_enable_on_channel(ch);
            last_hop = now;
        } else if (target_ch >= 11u && target_ch <= 26u) {
            if (s_cur_ch != target_ch) {
                ch = target_ch;
                radio_enable_on_channel(ch);
            }
        } else if ((now - last_hop) >= 160000LL) {
            ch = (ch >= 26u) ? 11u : (uint8_t)(ch + 1u);
            radio_enable_on_channel(ch);
            last_hop = now;
        }

        while (s_ring_tail != s_ring_head) {
            zig_rx_item_t item = s_ring[s_ring_tail];
            s_ring_tail = (s_ring_tail + 1u) % ZIG_RING_SZ;
            parse_frame(&item);
        }

        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

bool zigbee_scan_init(void)
{
    if (s_inited) return true;
    if (xTaskCreate(zig_task, "zigbee", 4096, NULL, 5, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "zigbee task failed");
        return false;
    }
    s_inited = true;
    return true;
}

void zigbee_scan_start(uint8_t channel)
{
    if (!s_inited && !zigbee_scan_init()) return;
    portENTER_CRITICAL(&s_lock);
    s_dev_n = 0;
    s_total_pkts = 0;
    s_rev++;
    s_trk_active = false;
    s_ring_head = 0;
    s_ring_tail = 0;
    portEXIT_CRITICAL(&s_lock);
    s_fixed_ch = (channel >= 11u && channel <= 26u) ? channel : 0u;
    s_running = true;
    ESP_LOGI(TAG, "Zigbee scan start (ch=%u)", (unsigned)s_fixed_ch);
}

void zigbee_scan_stop(void)
{
    s_running = false;
    portENTER_CRITICAL(&s_lock);
    s_trk_active = false;
    portEXIT_CRITICAL(&s_lock);
    /* Дадим задаче мгновенно выключить 802.15.4 радио, если нужно переключиться на Wi-Fi/BLE */
    for (int i = 0; i < 10 && s_radio_on; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

bool zigbee_scan_is_running(void)
{
    return s_running;
}

void zigbee_scan_stat(uint8_t *running, uint8_t *cur_ch, uint8_t *rev, uint16_t *count, uint16_t *pkts)
{
    portENTER_CRITICAL(&s_lock);
    if (running) *running = s_running ? 1u : 0u;
    if (cur_ch) *cur_ch = s_cur_ch;
    if (rev) *rev = s_rev;
    if (count) *count = s_dev_n;
    if (pkts) *pkts = s_total_pkts;
    portEXIT_CRITICAL(&s_lock);
}

size_t zigbee_scan_page(uint16_t offset, uint8_t *dst, size_t cap)
{
    if (dst == NULL || cap < WIRE_ZIG_REC) return 0;
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (offset >= s_dev_n) {
        portEXIT_CRITICAL(&s_lock);
        return 0;
    }
    uint16_t max_n = (uint16_t)(cap / WIRE_ZIG_REC);
    if (max_n > WIRE_ZIG_PAGE) max_n = WIRE_ZIG_PAGE;
    uint16_t n = (uint16_t)(s_dev_n - offset);
    if (n > max_n) n = max_n;

    for (uint16_t i = 0; i < n; i++) {
        const zig_dev_t *d = &s_devs[offset + i];
        uint8_t *rec = dst + (size_t)i * WIRE_ZIG_REC;
        memset(rec, 0, WIRE_ZIG_REC);
        memcpy(rec + WIRE_ZIG_ID6, d->id6, 6);
        rec[WIRE_ZIG_RSSI] = (uint8_t)d->rssi;
        rec[WIRE_ZIG_CHAN] = d->channel;
        rec[WIRE_ZIG_PAN] = (uint8_t)(d->pan_id & 0xFFu);
        rec[WIRE_ZIG_PAN + 1u] = (uint8_t)(d->pan_id >> 8);
        rec[WIRE_ZIG_SHORT] = (uint8_t)(d->short_addr & 0xFFu);
        rec[WIRE_ZIG_SHORT + 1u] = (uint8_t)(d->short_addr >> 8);
        rec[WIRE_ZIG_FLAGS] = d->flags;
        int64_t age_s = (now - d->last_us) / 1000000LL;
        if (age_s < 0) age_s = 0;
        if (age_s > 255) age_s = 255;
        rec[WIRE_ZIG_AGE] = (uint8_t)age_s;
        rec[WIRE_ZIG_PKTS] = (uint8_t)(d->pkts & 0xFFu);
        rec[WIRE_ZIG_PKTS + 1u] = (uint8_t)(d->pkts >> 8);
        memcpy(rec + WIRE_ZIG_EXT, d->ext, 8);
        rec[WIRE_ZIG_LQI] = d->lqi;
    }
    portEXIT_CRITICAL(&s_lock);
    return (size_t)n * WIRE_ZIG_REC;
}

void zigbee_track_start(uint8_t channel, uint16_t pan_id, uint16_t short_addr, const uint8_t id6[6])
{
    if (id6 == NULL) return;
    if (!s_inited && !zigbee_scan_init()) return;

    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    memcpy(s_trk_id6, id6, 6);
    s_trk_pan = pan_id;
    s_trk_short = short_addr;
    s_trk_ch = channel;
    s_trk_active = true;
    s_trk_have = false;
    s_trk_rssi = (int8_t)WIRE_RSSI_NONE;
    s_trk_last_us = now;
    s_trk_pkts = 0;
    for (uint16_t i = 0; i < s_dev_n; i++) {
        if (memcmp(s_devs[i].id6, id6, 6) == 0 && (now - s_devs[i].last_us) < 4000000LL) {
            s_trk_rssi = s_devs[i].rssi;
            s_trk_have = true;
            s_trk_last_us = s_devs[i].last_us;
            if (s_trk_ch == 0) s_trk_ch = s_devs[i].channel;
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);

    s_fixed_ch = (s_trk_ch >= 11u && s_trk_ch <= 26u) ? s_trk_ch : 0u;
    s_running = true;
}

void zigbee_track_stop(void)
{
    portENTER_CRITICAL(&s_lock);
    s_trk_active = false;
    portEXIT_CRITICAL(&s_lock);
    s_fixed_ch = 0u;
}

bool zigbee_track_active(void)
{
    bool active;
    portENTER_CRITICAL(&s_lock);
    active = s_trk_active;
    portEXIT_CRITICAL(&s_lock);
    return active;
}

bool zigbee_track_pack(uint8_t body[LINK_RSSI_LEN])
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (!s_trk_active) {
        portEXIT_CRITICAL(&s_lock);
        return false;
    }
    memset(body, 0, LINK_RSSI_LEN);
    memcpy(body, "RSSI", 4);
    body[WIRE_RSSI_DBM] = s_trk_have ? (uint8_t)s_trk_rssi : (uint8_t)WIRE_RSSI_NONE;
    memcpy(body + WIRE_RSSI_MAC, s_trk_id6, 6);
    int64_t age_ds = s_trk_have ? (now - s_trk_last_us) / 100000LL : 255LL;
    if (age_ds < 0) age_ds = 0;
    if (age_ds > 255) age_ds = 255;
    body[WIRE_RSSI_AGE] = (uint8_t)age_ds;
    body[WIRE_RSSI_CHAN] = s_trk_ch;
    body[WIRE_RSSI_FLAGS] = (uint8_t)(WIRE_TRK_F_ZIGBEE | (age_ds < 10 ? WIRE_TRK_F_FRESH : 0u));
    body[WIRE_RSSI_PKTS] = (uint8_t)(s_trk_pkts & 0xFFu);
    body[WIRE_RSSI_PKTS + 1u] = (uint8_t)(s_trk_pkts >> 8);
    portEXIT_CRITICAL(&s_lock);
    return true;
}
