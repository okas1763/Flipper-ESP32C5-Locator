#include "ble_scan.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "wire_client.h"

static const char *TAG = "ble_scan";

#define BLE_MAX_DEVS 64u

typedef struct {
    uint8_t mac[6]; /* MSB-first (как на экране) */
    uint8_t addr_type;
    int8_t rssi;
    uint8_t flags;
    uint16_t company_id;
    uint16_t pkts;
    int64_t last_us;
    char name[WIRE_BLE_NAME_N + 1];
} ble_dev_t;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_inited;
static volatile bool s_synced;
static volatile bool s_want_scan;
static volatile bool s_scanning;
static uint8_t s_own_addr_type;
static ble_dev_t s_devs[BLE_MAX_DEVS];
static uint16_t s_dev_n;
static uint8_t s_rev;
static uint16_t s_total_pkts;

/* Трекер RSSI для выбранного BLE-устройства */
static bool s_trk_active;
static uint8_t s_trk_mac[6];
static bool s_trk_have;
static int8_t s_trk_rssi;
static int64_t s_trk_last_us;
static uint16_t s_trk_pkts;

static void copy_clean_name(char *dst, size_t dst_sz, const uint8_t *src, size_t len)
{
    size_t j = 0;
    for (size_t i = 0; i < len && j + 1 < dst_sz; i++) {
        uint8_t c = src[i];
        if (c >= 0x20 && c <= 0x7Eu) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

static void classify_ble(
    const struct ble_hs_adv_fields *f,
    uint8_t *out_flags,
    uint16_t *out_comp,
    char *fallback,
    size_t fb_sz)
{
    uint8_t flags = 0;
    uint16_t comp = 0xFFFFu;
    fallback[0] = '\0';

    if (f->mfg_data != NULL && f->mfg_data_len >= 2) {
        comp = (uint16_t)f->mfg_data[0] | ((uint16_t)f->mfg_data[1] << 8);
        if (comp == 0x004Cu) {
            flags |= WIRE_BLE_F_APPLE;
            uint8_t sub = f->mfg_data_len >= 3 ? f->mfg_data[2] : 0;
            if (sub == 0x12u) {
                flags |= WIRE_BLE_F_TRACKER;
                strncpy(fallback, "AirTag / FindMy", fb_sz - 1);
            } else if (sub == 0x07u) {
                flags |= WIRE_BLE_F_AUDIO;
                strncpy(fallback, "AirPods / Audio", fb_sz - 1);
            } else if (sub == 0x02u) {
                strncpy(fallback, "Apple iBeacon", fb_sz - 1);
            } else if (sub == 0x10u) {
                strncpy(fallback, "Apple Device", fb_sz - 1);
            } else {
                strncpy(fallback, "Apple BLE", fb_sz - 1);
            }
        } else if (comp == 0x0075u) {
            flags |= WIRE_BLE_F_SAMSUNG;
            strncpy(fallback, "Samsung BLE", fb_sz - 1);
        } else if (comp == 0x0006u) {
            strncpy(fallback, "Microsoft BLE", fb_sz - 1);
        } else if (comp == 0x00E0u) {
            strncpy(fallback, "Google BLE", fb_sz - 1);
        } else if (comp == 0x038Fu) {
            strncpy(fallback, "Xiaomi BLE", fb_sz - 1);
        } else if (comp == 0x0499u) {
            flags |= WIRE_BLE_F_SENSOR;
            strncpy(fallback, "Ruuvi Sensor", fb_sz - 1);
        } else if (comp == 0x0157u) {
            strncpy(fallback, "Amazfit / Band", fb_sz - 1);
        } else if (comp == 0x027Du) {
            strncpy(fallback, "Huawei BLE", fb_sz - 1);
        }
    }

    for (uint8_t i = 0; i < f->num_uuids16; i++) {
        uint16_t u = f->uuids16[i].value;
        if (u == 0xFD5Au) {
            flags |= WIRE_BLE_F_TRACKER | WIRE_BLE_F_SAMSUNG;
            strncpy(fallback, "Samsung SmartTag", fb_sz - 1);
        } else if (u == 0xFEEDu) {
            flags |= WIRE_BLE_F_TRACKER;
            strncpy(fallback, "Tile Tracker", fb_sz - 1);
        } else if (u == 0xFE95u || u == 0x181Au) {
            flags |= WIRE_BLE_F_SENSOR;
            if (fallback[0] == '\0') strncpy(fallback, "BLE Sensor", fb_sz - 1);
        } else if (u == 0x110Bu || u == 0x184Eu || u == 0x1853u) {
            flags |= WIRE_BLE_F_AUDIO;
            if (fallback[0] == '\0') strncpy(fallback, "BLE Audio", fb_sz - 1);
        }
    }

    if (f->svc_data_uuid16 != NULL && f->svc_data_uuid16_len >= 2) {
        uint16_t u = (uint16_t)f->svc_data_uuid16[0] | ((uint16_t)f->svc_data_uuid16[1] << 8);
        if (u == 0xFD5Au) {
            flags |= WIRE_BLE_F_TRACKER | WIRE_BLE_F_SAMSUNG;
            strncpy(fallback, "Samsung SmartTag", fb_sz - 1);
        } else if (u == 0xFE95u || u == 0x181Au) {
            flags |= WIRE_BLE_F_SENSOR;
            if (fallback[0] == '\0') strncpy(fallback, "Xiaomi Sensor", fb_sz - 1);
        } else if (u == 0xFE2Cu) {
            flags |= WIRE_BLE_F_AUDIO;
            if (fallback[0] == '\0') strncpy(fallback, "FastPair Audio", fb_sz - 1);
        }
    }

    fallback[fb_sz - 1] = '\0';
    *out_flags = flags;
    *out_comp = comp;
}

static void handle_adv(const uint8_t le_addr[6], uint8_t addr_type, int8_t rssi, const uint8_t *data, uint8_t data_len)
{
    uint8_t mac[6];
    for (int i = 0; i < 6; i++) {
        mac[i] = le_addr[5 - i];
    }

    int64_t now = esp_timer_get_time();

    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    bool parsed = (data != NULL && data_len > 0 && ble_hs_adv_parse_fields(&fields, data, data_len) == 0);

    char name[WIRE_BLE_NAME_N + 1];
    char fallback[WIRE_BLE_NAME_N + 1];
    name[0] = '\0';
    fallback[0] = '\0';
    uint8_t flags = 0;
    uint16_t comp = 0xFFFFu;

    if (parsed) {
        if (fields.name != NULL && fields.name_len > 0) {
            copy_clean_name(name, sizeof(name), fields.name, fields.name_len);
            if (name[0] != '\0') {
                flags |= WIRE_BLE_F_NAMED;
            }
        }
        classify_ble(&fields, &flags, &comp, fallback, sizeof(fallback));
    }

    portENTER_CRITICAL(&s_lock);
    s_total_pkts++;

    if (s_trk_active && memcmp(mac, s_trk_mac, 6) == 0) {
        s_trk_rssi = wire_smooth(s_trk_rssi, rssi, WIRE_SPEED_MED, s_trk_have);
        s_trk_have = true;
        s_trk_last_us = now;
        s_trk_pkts++;
    }

    int idx = -1;
    for (uint16_t i = 0; i < s_dev_n; i++) {
        if (memcmp(s_devs[i].mac, mac, 6) == 0) {
            idx = (int)i;
            break;
        }
    }
    if (idx < 0 && s_dev_n < BLE_MAX_DEVS) {
        idx = (int)s_dev_n++;
        memset(&s_devs[idx], 0, sizeof(s_devs[idx]));
        memcpy(s_devs[idx].mac, mac, 6);
        s_devs[idx].company_id = 0xFFFFu;
        s_rev++;
    }
    if (idx >= 0) {
        ble_dev_t *d = &s_devs[idx];
        d->addr_type = addr_type;
        d->rssi = rssi;
        d->last_us = now;
        d->pkts++;
        d->flags |= flags;
        if (comp != 0xFFFFu) {
            d->company_id = comp;
        }
        if (name[0] != '\0') {
            memcpy(d->name, name, sizeof(d->name));
        } else if (d->name[0] == '\0' && fallback[0] != '\0') {
            memcpy(d->name, fallback, sizeof(d->name));
        }
    }
    portEXIT_CRITICAL(&s_lock);
}

static int ble_gap_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type == BLE_GAP_EVENT_DISC) {
        handle_adv(
            event->disc.addr.val,
            event->disc.addr.type,
            event->disc.rssi,
            event->disc.data,
            event->disc.length_data);
    }
#if CONFIG_BT_NIMBLE_EXT_ADV
    else if (event->type == BLE_GAP_EVENT_EXT_DISC) {
        handle_adv(
            event->ext_disc.addr.val,
            event->ext_disc.addr.type,
            event->ext_disc.rssi,
            event->ext_disc.data,
            event->ext_disc.length_data);
    }
#endif
    else if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        s_scanning = false;
    }
    return 0;
}

static void start_disc_internal(void)
{
    if (!s_synced) {
        return;
    }
    if (ble_gap_disc_active()) {
        s_scanning = true;
        return;
    }
    struct ble_gap_disc_params params;
    memset(&params, 0, sizeof(params));
    params.filter_duplicates = 0; /* Без фильтра дублей — живой RSSI в реальном времени! */
    params.passive = 0;           /* Active scan (Scan Response приносит имена наушников/часов!) */
    params.itvl = 0x0030;         /* 30 ms */
    params.window = 0x0028;       /* 25 ms */
    params.filter_policy = 0;
    params.limited = 0;

    int rc = ble_gap_disc(s_own_addr_type, BLE_HS_FOREVER, &params, ble_gap_cb, NULL);
    if (rc == 0 || rc == BLE_HS_EALREADY) {
        s_scanning = true;
        ESP_LOGI(TAG, "BLE scan active");
    } else {
        ESP_LOGW(TAG, "ble_gap_disc rc=%d", rc);
    }
}

static void on_ble_sync(void)
{
    int rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        s_own_addr_type = BLE_OWN_ADDR_PUBLIC;
    }
    s_synced = true;
    ESP_LOGI(TAG, "NimBLE observer ready");
    if (s_want_scan) {
        start_disc_internal();
    }
}

static void on_ble_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE reset %d", reason);
    s_synced = false;
    s_scanning = false;
}

static void nimble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

bool ble_scan_init(void)
{
    if (s_inited) {
        return true;
    }
    esp_err_t ret = nimble_port_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init %s", esp_err_to_name(ret));
        return false;
    }
    ble_hs_cfg.reset_cb = on_ble_reset;
    ble_hs_cfg.sync_cb = on_ble_sync;
    nimble_port_freertos_init(nimble_host_task);
    s_inited = true;
    return true;
}

void ble_scan_start(void)
{
    if (!s_inited && !ble_scan_init()) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    s_dev_n = 0;
    s_total_pkts = 0;
    s_rev++;
    s_trk_active = false;
    portEXIT_CRITICAL(&s_lock);

    s_want_scan = true;
    start_disc_internal();
}

void ble_scan_stop(void)
{
    s_want_scan = false;
    portENTER_CRITICAL(&s_lock);
    s_trk_active = false;
    portEXIT_CRITICAL(&s_lock);
    if (s_inited && ble_gap_disc_active()) {
        ble_gap_disc_cancel();
    }
    s_scanning = false;
}

bool ble_scan_is_running(void)
{
    return s_scanning || s_want_scan;
}

void ble_scan_stat(uint8_t *running, uint8_t *rev, uint16_t *count, uint16_t *pkts)
{
    portENTER_CRITICAL(&s_lock);
    if (running) *running = (s_scanning || s_want_scan) ? 1u : 0u;
    if (rev) *rev = s_rev;
    if (count) *count = s_dev_n;
    if (pkts) *pkts = s_total_pkts;
    portEXIT_CRITICAL(&s_lock);
}

size_t ble_scan_page(uint16_t offset, uint8_t *dst, size_t cap)
{
    if (dst == NULL || cap < WIRE_BLE_REC) {
        return 0;
    }
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (offset >= s_dev_n) {
        portEXIT_CRITICAL(&s_lock);
        return 0;
    }
    uint16_t max_n = (uint16_t)(cap / WIRE_BLE_REC);
    if (max_n > WIRE_BLE_PAGE) max_n = WIRE_BLE_PAGE;
    uint16_t n = (uint16_t)(s_dev_n - offset);
    if (n > max_n) n = max_n;

    for (uint16_t i = 0; i < n; i++) {
        const ble_dev_t *d = &s_devs[offset + i];
        uint8_t *rec = dst + (size_t)i * WIRE_BLE_REC;
        memset(rec, 0, WIRE_BLE_REC);
        memcpy(rec + WIRE_BLE_MAC, d->mac, 6);
        rec[WIRE_BLE_RSSI] = (uint8_t)d->rssi;
        rec[WIRE_BLE_ATYPE] = d->addr_type;
        rec[WIRE_BLE_FLAGS] = d->flags;
        int64_t age_s = (now - d->last_us) / 1000000LL;
        if (age_s < 0) age_s = 0;
        if (age_s > 255) age_s = 255;
        rec[WIRE_BLE_AGE] = (uint8_t)age_s;
        rec[WIRE_BLE_COMP] = (uint8_t)(d->company_id & 0xFFu);
        rec[WIRE_BLE_COMP + 1u] = (uint8_t)(d->company_id >> 8);
        rec[WIRE_BLE_PKTS] = (uint8_t)(d->pkts & 0xFFu);
        rec[WIRE_BLE_PKTS + 1u] = (uint8_t)(d->pkts >> 8);
        memcpy(rec + WIRE_BLE_NAME, d->name, WIRE_BLE_NAME_N);
    }
    portEXIT_CRITICAL(&s_lock);
    return (size_t)n * WIRE_BLE_REC;
}

void ble_track_start(const uint8_t mac[6])
{
    if (mac == NULL) return;
    if (!s_inited && !ble_scan_init()) return;

    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    memcpy(s_trk_mac, mac, 6);
    s_trk_active = true;
    s_trk_have = false;
    s_trk_rssi = (int8_t)WIRE_RSSI_NONE;
    s_trk_last_us = now;
    s_trk_pkts = 0;
    /* Если уже видели устройство при скане — возьмём свежий RSSI на старт */
    for (uint16_t i = 0; i < s_dev_n; i++) {
        if (memcmp(s_devs[i].mac, mac, 6) == 0 && (now - s_devs[i].last_us) < 3000000LL) {
            s_trk_rssi = s_devs[i].rssi;
            s_trk_have = true;
            s_trk_last_us = s_devs[i].last_us;
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);

    s_want_scan = true;
    start_disc_internal();
}

void ble_track_stop(void)
{
    portENTER_CRITICAL(&s_lock);
    s_trk_active = false;
    portEXIT_CRITICAL(&s_lock);
}

bool ble_track_active(void)
{
    bool active;
    portENTER_CRITICAL(&s_lock);
    active = s_trk_active;
    portEXIT_CRITICAL(&s_lock);
    return active;
}

bool ble_track_pack(uint8_t body[LINK_RSSI_LEN])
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
    memcpy(body + WIRE_RSSI_MAC, s_trk_mac, 6);
    int64_t age_ds = s_trk_have ? (now - s_trk_last_us) / 100000LL : 255LL;
    if (age_ds < 0) age_ds = 0;
    if (age_ds > 255) age_ds = 255;
    body[WIRE_RSSI_AGE] = (uint8_t)age_ds;
    body[WIRE_RSSI_CHAN] = 37; /* BLE adv */
    body[WIRE_RSSI_FLAGS] = (uint8_t)(WIRE_TRK_F_BLE | (age_ds < 10 ? WIRE_TRK_F_FRESH : 0u));
    body[WIRE_RSSI_PKTS] = (uint8_t)(s_trk_pkts & 0xFFu);
    body[WIRE_RSSI_PKTS + 1u] = (uint8_t)(s_trk_pkts >> 8);
    portEXIT_CRITICAL(&s_lock);
    return true;
}
