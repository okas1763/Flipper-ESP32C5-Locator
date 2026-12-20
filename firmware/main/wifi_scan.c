#include "wifi_scan.h"

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "rssi_tracker.h"
#include "wifi_conn.h"
#include "wire_client.h"

static const char *TAG = "scan";

#define SCAN_FETCH_MAX 64u
#define SURVEY_AP_MAX  64u
#define SURVEY_STA_MAX 80u
#define LISTEN_SLOTS   4u
#define STA_SLICE_MS   50u

/* В ESP-IDF 6.x bit0 в channel_bitmap — bypass диапазона (1 = пропустить диапазон). */
#define BAND_BYPASS_2G ((uint16_t)1u)
#define BAND_BYPASS_5G ((uint32_t)1u)

typedef struct {
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    uint8_t auth;
    uint8_t flags;
    uint8_t bw;
    uint8_t second;
    uint8_t ssid_len;
    uint8_t ssid[WIRE_AP_SSID_N];
    int64_t last_us;
} ap_entry_t;

typedef struct {
    uint8_t mac[6];
    uint8_t bssid[6];
    uint8_t bssid2[6];
    int8_t rssi;
    bool has_tx_rssi;
    uint8_t channel;
    uint8_t ch2;
    uint8_t flags;
    uint16_t pkts;
    int64_t last_us;
    int64_t last_tx_us;
} sta_entry_t;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_inited;
static uint8_t s_cur_chan = 1;

static ap_entry_t s_aps[SURVEY_AP_MAX];
static uint16_t s_ap_n;

static sta_entry_t s_stas[SURVEY_STA_MAX];
static uint16_t s_sta_n;

static bool s_survey_listen;
static volatile bool s_cancel;
static volatile bool s_track_hold;
static volatile bool s_listen_on;
static uint8_t s_listen_bssids[LISTEN_SLOTS][6];
static wifi_radio_cfg_t s_listen_cfgs[LISTEN_SLOTS];
static uint8_t s_listen_bssid_n;
static uint8_t s_listen_cfg_n;

static uint8_t s_speed = WIRE_SPEED_MED;
static volatile uint32_t s_job;
static uint32_t s_ran_job;
static uint8_t s_sv_state;
static uint8_t s_sv_bands = 0x03u;
static uint8_t s_sv_done;
static uint8_t s_sv_total;
static uint8_t s_sv_rev;
static TaskHandle_t s_survey_task;

static void survey_task(void *arg);

uint16_t wifi_band24_mask(void)
{
    return (uint16_t)(WIFI_CHANNEL_1 | WIFI_CHANNEL_2 | WIFI_CHANNEL_3 | WIFI_CHANNEL_4 |
                      WIFI_CHANNEL_5 | WIFI_CHANNEL_6 | WIFI_CHANNEL_7 | WIFI_CHANNEL_8 |
                      WIFI_CHANNEL_9 | WIFI_CHANNEL_10 | WIFI_CHANNEL_11 | WIFI_CHANNEL_12 |
                      WIFI_CHANNEL_13);
}

static uint32_t wifi_band5_nodfs_mask(void)
{
    return (uint32_t)(WIFI_CHANNEL_36 | WIFI_CHANNEL_40 | WIFI_CHANNEL_44 | WIFI_CHANNEL_48 |
                      WIFI_CHANNEL_149 | WIFI_CHANNEL_153 | WIFI_CHANNEL_157 | WIFI_CHANNEL_161 |
                      WIFI_CHANNEL_165);
}

static uint32_t wifi_band5_dfs1_mask(void)
{
    return (uint32_t)(WIFI_CHANNEL_52 | WIFI_CHANNEL_56 | WIFI_CHANNEL_60 | WIFI_CHANNEL_64 |
                      WIFI_CHANNEL_100 | WIFI_CHANNEL_104 | WIFI_CHANNEL_108 | WIFI_CHANNEL_112);
}

static uint32_t wifi_band5_dfs2_mask(void)
{
    return (uint32_t)(WIFI_CHANNEL_116 | WIFI_CHANNEL_120 | WIFI_CHANNEL_124 | WIFI_CHANNEL_128 |
                      WIFI_CHANNEL_132 | WIFI_CHANNEL_136 | WIFI_CHANNEL_140 | WIFI_CHANNEL_144);
}

uint32_t wifi_band5_mask(void)
{
    return wifi_band5_nodfs_mask() | wifi_band5_dfs1_mask() | wifi_band5_dfs2_mask();
}

static bool mac_ucast(const uint8_t *mac)
{
    if (mac == NULL || (mac[0] & 1u) != 0) {
        return false;
    }
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0;
}

static uint8_t map_auth(wifi_auth_mode_t mode)
{
    switch (mode) {
    case WIFI_AUTH_OPEN:
        return WIRE_AUTH_OPEN;
    case WIFI_AUTH_WEP:
        return WIRE_AUTH_WEP;
    case WIFI_AUTH_WPA_PSK:
        return WIRE_AUTH_WPA;
    case WIFI_AUTH_WPA2_PSK:
        return WIRE_AUTH_WPA2;
    case WIFI_AUTH_WPA_WPA2_PSK:
        return WIRE_AUTH_WPA_WPA2;
    case WIFI_AUTH_WPA3_PSK:
    case WIFI_AUTH_OWE:
        return WIRE_AUTH_WPA3;
    case WIFI_AUTH_WPA2_WPA3_PSK:
        return WIRE_AUTH_WPA2_WPA3;
    case WIFI_AUTH_ENTERPRISE:
    case WIFI_AUTH_WPA_ENTERPRISE:
    case WIFI_AUTH_WPA3_ENTERPRISE:
    case WIFI_AUTH_WPA2_WPA3_ENTERPRISE:
    case WIFI_AUTH_WPA3_ENT_192:
        return WIRE_AUTH_ENT;
    default:
        return WIRE_AUTH_OTHER;
    }
}

static uint8_t bw_to_wire(uint8_t bw)
{
    if (bw >= WIFI_BW80) {
        return 2u;
    }
    if (bw == WIFI_BW40) {
        return 1u;
    }
    return 0u;
}

static int cmp_ap_rssi(const void *a, const void *b)
{
    const ap_entry_t *aa = a;
    const ap_entry_t *bb = b;
    return (int)bb->rssi - (int)aa->rssi;
}

static int cmp_sta_rssi(const void *a, const void *b)
{
    const sta_entry_t *aa = a;
    const sta_entry_t *bb = b;
    /* Сначала с большим RSSI, при равенстве — с большим числом кадров. */
    if (bb->rssi != aa->rssi) {
        return (int)bb->rssi - (int)aa->rssi;
    }
    return (int)bb->pkts - (int)aa->pkts;
}

static bool bssid_family_match(const uint8_t a[6], const uint8_t b[6])
{
    /* Многие двухдиапазонные роутеры отличаются лишь последним октетом (на ±1..±8)
     * или битом локального администрирования (0x02) в первом байте. */
    if (((a[0] ^ b[0]) & 0xFCu) != 0) {
        return false;
    }
    if (memcmp(a + 1, b + 1, 4) != 0) {
        return false;
    }
    int diff = (int)a[5] - (int)b[5];
    if (diff < 0) {
        diff = -diff;
    }
    return diff > 0 && diff <= 8;
}

static bool aps_are_dual_pair(const ap_entry_t *a, const ap_entry_t *b)
{
    bool a5 = a->channel > 14;
    bool b5 = b->channel > 14;
    if (a5 == b5) {
        return false;
    }
    if (a->ssid_len > 0 && a->ssid_len == b->ssid_len &&
        memcmp(a->ssid, b->ssid, a->ssid_len) == 0) {
        return true;
    }
    return bssid_family_match(a->bssid, b->bssid);
}

static void survey_recompute_dual_locked(void)
{
    for (uint16_t i = 0; i < s_ap_n; i++) {
        s_aps[i].flags &= (uint8_t)~(WIRE_AP_F_24 | WIRE_AP_F_5 | WIRE_AP_F_DUAL);
        s_aps[i].flags |= (s_aps[i].channel > 14) ? WIRE_AP_F_5 : WIRE_AP_F_24;
    }
    for (uint16_t i = 0; i < s_ap_n; i++) {
        for (uint16_t j = (uint16_t)(i + 1u); j < s_ap_n; j++) {
            if (aps_are_dual_pair(&s_aps[i], &s_aps[j])) {
                s_aps[i].flags |= WIRE_AP_F_DUAL;
                s_aps[j].flags |= WIRE_AP_F_DUAL;
            }
        }
    }
}

static int find_ap_locked(const uint8_t bssid[6])
{
    for (uint16_t i = 0; i < s_ap_n; i++) {
        if (memcmp(s_aps[i].bssid, bssid, 6) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void merge_ap_locked(const wifi_ap_record_t *rec, int64_t now)
{
    if (rec == NULL || rec->primary == 0) {
        return;
    }
    int slot = find_ap_locked(rec->bssid);
    if (slot < 0) {
        if (s_ap_n < SURVEY_AP_MAX) {
            slot = (int)s_ap_n++;
        } else {
            int weak = 0;
            for (uint16_t i = 1; i < s_ap_n; i++) {
                if (s_aps[i].rssi < s_aps[weak].rssi) {
                    weak = (int)i;
                }
            }
            if (rec->rssi <= s_aps[weak].rssi) {
                return;
            }
            slot = weak;
        }
        memset(&s_aps[slot], 0, sizeof(s_aps[slot]));
        memcpy(s_aps[slot].bssid, rec->bssid, 6);
        s_aps[slot].rssi = rec->rssi;
    } else {
        /* Обновляем RSSI, оставляя свежее значение с лёгким сглаживанием. */
        if (now - s_aps[slot].last_us > 4000000LL) {
            s_aps[slot].rssi = rec->rssi;
        } else {
            s_aps[slot].rssi = (int8_t)(((int)s_aps[slot].rssi + (int)rec->rssi * 2) / 3);
        }
    }

    ap_entry_t *ap = &s_aps[slot];
    ap->channel = rec->primary;
    ap->second = (uint8_t)rec->second;
    ap->bw = (uint8_t)rec->bandwidth;
    ap->auth = map_auth(rec->authmode);
    ap->last_us = now;

    size_t slen = 0;
    while (slen < WIRE_AP_SSID_N && rec->ssid[slen] != 0) {
        slen++;
    }
    if (slen > 0) {
        memset(ap->ssid, 0, sizeof(ap->ssid));
        memcpy(ap->ssid, rec->ssid, slen);
        ap->ssid_len = (uint8_t)slen;
        ap->flags &= (uint8_t)~WIRE_AP_F_HIDDEN;
    } else if (ap->ssid_len == 0) {
        ap->flags |= WIRE_AP_F_HIDDEN;
    }

    if (rec->phy_11ax) {
        ap->flags |= WIRE_AP_F_AX;
    }
}

static bool bssid_in_listen_locked(const uint8_t bssid[6])
{
    for (uint8_t i = 0; i < s_listen_bssid_n; i++) {
        if (memcmp(s_listen_bssids[i], bssid, 6) == 0) {
            return true;
        }
    }
    return false;
}

static void note_sta_locked(const uint8_t bssid[6], const uint8_t sta[6], int8_t rssi, bool is_tx)
{
    int ap_idx = find_ap_locked(bssid);
    if (s_listen_on) {
        if (!bssid_in_listen_locked(bssid)) {
            return;
        }
    } else if (s_survey_listen) {
        if (ap_idx < 0) {
            return;
        }
    } else {
        return;
    }

    int64_t now = esp_timer_get_time();
    uint8_t ch = s_cur_chan;
    if (ap_idx >= 0 && s_aps[ap_idx].channel != 0) {
        ch = s_aps[ap_idx].channel;
    }
    uint8_t band_bit = (ch > 14) ? WIRE_STA_F_5 : WIRE_STA_F_24;
    bool dual_ap = (ap_idx >= 0 && (s_aps[ap_idx].flags & WIRE_AP_F_DUAL) != 0);

    int slot = -1;
    for (uint16_t i = 0; i < s_sta_n; i++) {
        if (memcmp(s_stas[i].mac, sta, 6) == 0) {
            slot = (int)i;
            break;
        }
    }

    if (slot < 0) {
        if (s_sta_n < SURVEY_STA_MAX) {
            slot = (int)s_sta_n++;
        } else {
            /* Вытесняем самое старое устройство. */
            int oldest = 0;
            for (uint16_t i = 1; i < s_sta_n; i++) {
                if (s_stas[i].last_us < s_stas[oldest].last_us) {
                    oldest = (int)i;
                }
            }
            slot = oldest;
        }
        memset(&s_stas[slot], 0, sizeof(s_stas[slot]));
        memcpy(s_stas[slot].mac, sta, 6);
        memcpy(s_stas[slot].bssid, bssid, 6);
        s_stas[slot].channel = ch;
        s_stas[slot].rssi = rssi;
        s_stas[slot].has_tx_rssi = is_tx;
        if (is_tx) {
            s_stas[slot].last_tx_us = now;
        }
        if ((sta[0] & 0x02u) != 0) {
            s_stas[slot].flags |= WIRE_STA_F_RAND;
        }
        s_sv_rev++;
    } else {
        sta_entry_t *e = &s_stas[slot];
        bool same_primary = (memcmp(e->bssid, bssid, 6) == 0);
        if (!same_primary) {
            bool e_primary_5 = e->channel > 14;
            bool cur_5 = ch > 14;
            if (e_primary_5 != cur_5) {
                /* Устройство замечено в ДРУГОМ диапазоне — запоминаем второй BSSID и канал! */
                memcpy(e->bssid2, bssid, 6);
                e->ch2 = ch;
            } else {
                /* Роуминг на другую точку в том же диапазоне. */
                memcpy(e->bssid, bssid, 6);
                e->channel = ch;
            }
        } else {
            e->channel = ch;
        }

        if (is_tx) {
            if (!e->has_tx_rssi || (now - e->last_tx_us) > 2000000LL) {
                e->rssi = rssi;
            } else {
                e->rssi = (int8_t)(((int)e->rssi + (int)rssi) / 2);
            }
            e->has_tx_rssi = true;
            e->last_tx_us = now;
        } else if (!e->has_tx_rssi || (now - e->last_tx_us) > 5000000LL) {
            e->rssi = rssi;
        }
    }

    sta_entry_t *e = &s_stas[slot];
    uint8_t prev_flags = e->flags;
    e->flags |= band_bit;
    if (e->has_tx_rssi) {
        e->flags |= WIRE_STA_F_TX;
    }
    if (dual_ap) {
        e->flags |= WIRE_STA_F_DUAL_AP;
    }
    e->last_us = now;
    if (e->pkts < 65535u) {
        e->pkts++;
    }
    if (e->flags != prev_flags) {
        s_sv_rev++;
    }
}

static void on_data_frame(const uint8_t *frame, int8_t rssi)
{
    uint8_t fc1 = frame[1];
    uint8_t to_ds = fc1 & 0x01u;
    uint8_t from_ds = (fc1 >> 1) & 0x01u;
    const uint8_t *addr1 = frame + 4;
    const uint8_t *addr2 = frame + 10;
    const uint8_t *addr3 = frame + 16;
    const uint8_t *bssid = NULL;
    const uint8_t *sta = NULL;
    bool is_tx = false;

    if (to_ds && !from_ds) {
        /* Клиент -> Точка доступа (истинный RSSI клиента!) */
        bssid = addr1;
        sta = addr2;
        is_tx = true;
    } else if (!to_ds && from_ds) {
        /* Точка доступа -> Клиент */
        bssid = addr2;
        sta = addr1;
        is_tx = false;
    } else if (!to_ds && !from_ds) {
        bssid = addr3;
        sta = addr2;
        is_tx = true;
    } else {
        return;
    }

    if (!mac_ucast(sta) || !mac_ucast(bssid) || memcmp(sta, bssid, 6) == 0) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    note_sta_locked(bssid, sta, rssi, is_tx);
    portEXIT_CRITICAL(&s_lock);
}

static void on_mgmt_frame(const uint8_t *frame, int8_t rssi)
{
    /* Ловим AssocReq(0), AssocResp(1), ReassocReq(2), ReassocResp(3),
     * Disassoc(10), Auth(11), Deauth(12), Action(13). */
    uint8_t subtype = (frame[0] >> 4) & 0x0Fu;
    if (subtype > 3u && subtype != 10u && subtype != 11u && subtype != 12u && subtype != 13u) {
        return;
    }
    const uint8_t *addr1 = frame + 4;
    const uint8_t *addr2 = frame + 10;
    const uint8_t *bssid = frame + 16;
    if (!mac_ucast(bssid)) {
        return;
    }
    const uint8_t *sta = NULL;
    bool is_tx = false;
    if (mac_ucast(addr2) && memcmp(addr2, bssid, 6) != 0) {
        sta = addr2;
        is_tx = true;
    } else if (mac_ucast(addr1) && memcmp(addr1, bssid, 6) != 0) {
        sta = addr1;
        is_tx = false;
    } else {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    note_sta_locked(bssid, sta, rssi, is_tx);
    portEXIT_CRITICAL(&s_lock);
}

static bool frame_ta(const uint8_t *frame, uint16_t len, const uint8_t **ta)
{
    if (frame == NULL || ta == NULL || len < 16 || (frame[0] & 0x03u) != 0) {
        return false;
    }
    uint8_t type = (frame[0] >> 2) & 0x03u;
    uint8_t subtype = (frame[0] >> 4) & 0x0Fu;
    if (type == 0 || type == 2) {
        *ta = frame + 10;
        return true;
    }
    /* RTS (0xB), BlockAckReq (0x8), BlockAck (0x9), PS-Poll (0xA) несут TA в addr2. */
    if (type == 1 && (subtype >= 0x8u && subtype <= 0xBu)) {
        *ta = frame + 10;
        return true;
    }
    return false;
}

static void on_rx(void *buf, wifi_promiscuous_pkt_type_t type)
{
    if (type != WIFI_PKT_DATA && type != WIFI_PKT_MGMT && type != WIFI_PKT_CTRL) {
        return;
    }
    const wifi_promiscuous_pkt_t *pkt = buf;
    if (pkt == NULL || pkt->rx_ctrl.rx_state != 0) {
        return;
    }
    uint16_t len = (uint16_t)pkt->rx_ctrl.sig_len;
    const uint8_t *frame = pkt->payload;
    int8_t rssi = (int8_t)pkt->rx_ctrl.rssi;
    uint8_t ch = (uint8_t)pkt->rx_ctrl.channel;
    if (ch == 0) {
        ch = s_cur_chan;
    }

    const uint8_t *ta = NULL;
    if (frame_ta(frame, len, &ta)) {
        rssi_tracker_on_ta(ta, rssi, ch);
    }

    if (len >= 24 && (frame[0] & 0x03u) == 0) {
        if (type == WIFI_PKT_DATA) {
            on_data_frame(frame, rssi);
        } else if (type == WIFI_PKT_MGMT) {
            on_mgmt_frame(frame, rssi);
        }
    }
}

bool wifi_scan_init(void)
{
    if (esp_wifi_set_promiscuous_rx_cb(on_rx) != ESP_OK) {
        return false;
    }
    s_inited = true;
    if (s_survey_task == NULL &&
        xTaskCreate(survey_task, "survey", 8192, NULL, 5, &s_survey_task) != pdPASS) {
        s_survey_task = NULL;
        ESP_LOGE(TAG, "survey task");
    }
    return true;
}

void wifi_scan_promisc_set(bool on)
{
    if (!s_inited) {
        return;
    }
    if (on) {
        wifi_promiscuous_filter_t filter = {
            .filter_mask = WIFI_PROMIS_FILTER_MASK_DATA | WIFI_PROMIS_FILTER_MASK_DATA_MPDU |
                           WIFI_PROMIS_FILTER_MASK_DATA_AMPDU | WIFI_PROMIS_FILTER_MASK_MGMT |
                           WIFI_PROMIS_FILTER_MASK_CTRL,
        };
        wifi_promiscuous_filter_t ctrl = {
            .filter_mask = WIFI_PROMIS_CTRL_FILTER_MASK_RTS | WIFI_PROMIS_CTRL_FILTER_MASK_BA |
                           WIFI_PROMIS_CTRL_FILTER_MASK_BAR | WIFI_PROMIS_CTRL_FILTER_MASK_PSPOLL,
        };
        esp_wifi_set_promiscuous_filter(&filter);
        esp_wifi_set_promiscuous_ctrl_filter(&ctrl);
        esp_wifi_set_promiscuous(true);
    } else {
        esp_wifi_set_promiscuous(false);
    }
}

static void cfg_from_ap(const ap_entry_t *ap, wifi_radio_cfg_t *out)
{
    out->channel = ap->channel;
    out->second = ap->second <= WIFI_SECOND_CHAN_BELOW ? ap->second : WIFI_SECOND_CHAN_NONE;
    out->bw = (ap->bw >= WIFI_BW20 && ap->bw <= WIFI_BW80) ? ap->bw : WIFI_BW20;
}

bool wifi_scan_find_radio_pair(const uint8_t mac[6], wifi_radio_cfg_t *primary, wifi_radio_cfg_t *alt, bool *has_alt)
{
    if (mac == NULL || primary == NULL) {
        return false;
    }
    if (has_alt != NULL) {
        *has_alt = false;
    }
    if (alt != NULL) {
        memset(alt, 0, sizeof(*alt));
    }

    bool found = false;
    portENTER_CRITICAL(&s_lock);

    /* 1. Проверяем, не является ли цель роутером (AP). */
    int ap_i = find_ap_locked(mac);
    if (ap_i >= 0 && s_aps[ap_i].channel != 0) {
        cfg_from_ap(&s_aps[ap_i], primary);
        found = true;
        if (alt != NULL && has_alt != NULL) {
            for (uint16_t j = 0; j < s_ap_n; j++) {
                if ((int)j != ap_i && aps_are_dual_pair(&s_aps[ap_i], &s_aps[j])) {
                    cfg_from_ap(&s_aps[j], alt);
                    *has_alt = true;
                    break;
                }
            }
        }
        portEXIT_CRITICAL(&s_lock);
        return true;
    }

    /* 2. Проверяем среди обнаруженных клиентов (STA). */
    for (uint16_t i = 0; i < s_sta_n; i++) {
        if (memcmp(s_stas[i].mac, mac, 6) != 0) {
            continue;
        }
        int p_ap = find_ap_locked(s_stas[i].bssid);
        if (p_ap >= 0 && s_aps[p_ap].channel != 0) {
            cfg_from_ap(&s_aps[p_ap], primary);
            found = true;
        } else if (s_stas[i].channel != 0) {
            primary->channel = s_stas[i].channel;
            primary->second = WIFI_SECOND_CHAN_NONE;
            primary->bw = WIFI_BW20;
            found = true;
        }

        if (found && alt != NULL && has_alt != NULL) {
            int s_ap = find_ap_locked(s_stas[i].bssid2);
            if (s_ap >= 0 && s_aps[s_ap].channel != 0 && s_aps[s_ap].channel != primary->channel) {
                cfg_from_ap(&s_aps[s_ap], alt);
                *has_alt = true;
            } else if (s_stas[i].ch2 != 0 && s_stas[i].ch2 != primary->channel) {
                alt->channel = s_stas[i].ch2;
                alt->second = WIFI_SECOND_CHAN_NONE;
                alt->bw = WIFI_BW20;
                *has_alt = true;
            } else if (p_ap >= 0) {
                /* Если клиент ещё не прыгал, но его AP двухдиапазонная — берём парный диапазон AP! */
                for (uint16_t j = 0; j < s_ap_n; j++) {
                    if ((int)j != p_ap && aps_are_dual_pair(&s_aps[p_ap], &s_aps[j])) {
                        cfg_from_ap(&s_aps[j], alt);
                        *has_alt = true;
                        break;
                    }
                }
            }
        }
        break;
    }

    portEXIT_CRITICAL(&s_lock);
    return found;
}

bool wifi_scan_find_radio(const uint8_t mac[6], uint8_t *channel, uint8_t *second, uint8_t *bw)
{
    wifi_radio_cfg_t cfg;
    if (!wifi_scan_find_radio_pair(mac, &cfg, NULL, NULL)) {
        return false;
    }
    if (channel != NULL) {
        *channel = cfg.channel;
    }
    if (second != NULL) {
        *second = cfg.second;
    }
    if (bw != NULL) {
        *bw = cfg.bw;
    }
    return cfg.channel != 0;
}

int wifi_radio_apply(uint8_t channel, uint8_t second, uint8_t bw)
{
    if (!s_inited || channel == 0) {
        return 3;
    }
    if (second > WIFI_SECOND_CHAN_BELOW) {
        second = WIFI_SECOND_CHAN_NONE;
    }
    if (bw < WIFI_BW20 || bw > WIFI_BW80) {
        bw = WIFI_BW20;
    }
    if (channel <= 14 && bw > WIFI_BW40) {
        bw = WIFI_BW40;
    }
    if (!wifi_conn_radio_idle()) {
        uint8_t current = 0;
        wifi_second_chan_t live = WIFI_SECOND_CHAN_NONE;
        if (esp_wifi_get_channel(&current, &live) != ESP_OK) {
            return 3;
        }
        s_cur_chan = current;
        return current == channel ? 0 : 2;
    }

    wifi_bandwidths_t bws = { WIFI_BW20, WIFI_BW20 };
    (void)esp_wifi_get_bandwidths(WIFI_IF_STA, &bws);
    if (channel > 14) {
        bws.ghz_5g = (wifi_bandwidth_t)bw;
    } else {
        bws.ghz_2g = (wifi_bandwidth_t)bw;
    }
    (void)esp_wifi_set_bandwidths(WIFI_IF_STA, &bws);

    wifi_second_chan_t sec = (bw == WIFI_BW20) ? WIFI_SECOND_CHAN_NONE : (wifi_second_chan_t)second;
    if (esp_wifi_set_channel(channel, sec) != ESP_OK &&
        esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE) != ESP_OK) {
        return 3;
    }
    s_cur_chan = channel;
    return 0;
}

int wifi_radio_tune(uint8_t channel)
{
    return wifi_radio_apply(channel, WIFI_SECOND_CHAN_NONE, WIFI_BW20);
}

static bool survey_radio_busy(void)
{
    return s_track_hold || rssi_tracker_active() || s_listen_on;
}

/* Выполняет один быстрый многоканальный скан (active или passive) с корректным bypass второго диапазона. */
static int survey_scan_batch(uint16_t mask2, uint32_t mask5, bool passive, uint32_t job)
{
    if (!s_inited || s_job != job || s_cancel || survey_radio_busy()) {
        return -1;
    }
    wifi_scan_promisc_set(false);

    uint32_t amin = s_speed == WIRE_SPEED_FAST ? 25u : (s_speed == WIRE_SPEED_QUAL ? 75u : 45u);
    uint32_t amax = s_speed == WIRE_SPEED_FAST ? 50u : (s_speed == WIRE_SPEED_QUAL ? 115u : 80u);
    uint32_t pms  = s_speed == WIRE_SPEED_FAST ? 110u : (s_speed == WIRE_SPEED_QUAL ? 220u : 150u);

    wifi_scan_config_t cfg = {
        .show_hidden = true,
        .scan_type = passive ? WIFI_SCAN_TYPE_PASSIVE : WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = amin,
        .scan_time.active.max = amax,
        .scan_time.passive = pms,
        .home_chan_dwell_time = 0,
        .channel = 0,
        .channel_bitmap = {
            .ghz_2_channels = mask2 ? mask2 : BAND_BYPASS_2G,
            .ghz_5_channels = mask5 ? mask5 : BAND_BYPASS_5G,
        },
    };

    esp_err_t err = esp_wifi_scan_start(&cfg, true);
    if (s_job != job || s_cancel || survey_radio_busy()) {
        return -1;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan batch %s", esp_err_to_name(err));
        return 0;
    }

    uint16_t total = 0;
    if (esp_wifi_scan_get_ap_num(&total) != ESP_OK || total == 0) {
        return 0;
    }
    if (total > SCAN_FETCH_MAX) {
        total = SCAN_FETCH_MAX;
    }
    wifi_ap_record_t *recs = calloc(total, sizeof(*recs));
    if (recs == NULL) {
        return 0;
    }
    uint16_t got = total;
    if (esp_wifi_scan_get_ap_records(&got, recs) != ESP_OK) {
        free(recs);
        return 0;
    }

    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    for (uint16_t i = 0; i < got; i++) {
        merge_ap_locked(&recs[i], now);
    }
    survey_recompute_dual_locked();
    if (s_ap_n > 1) {
        qsort(s_aps, s_ap_n, sizeof(s_aps[0]), cmp_ap_rssi);
    }
    s_sv_rev++;
    portEXIT_CRITICAL(&s_lock);
    free(recs);
    return (int)got;
}

/* Обрабатывает режимы живого прослушивания сети (SLST, в т.ч. двухдиапазонное чередование)
 * и слежение за роумингом трекера (dual-band follow). */
static void service_active_modes(void)
{
    uint8_t listen_idx = 0;
    while (survey_radio_busy()) {
        if (rssi_tracker_active()) {
            rssi_tracker_service_roam();
            vTaskDelay(pdMS_TO_TICKS(60));
            continue;
        }
        if (s_listen_on) {
            uint8_t cfg_n;
            wifi_radio_cfg_t cfg = {0};
            portENTER_CRITICAL(&s_lock);
            cfg_n = s_listen_cfg_n;
            if (cfg_n > 0) {
                if (listen_idx >= cfg_n) {
                    listen_idx = 0;
                }
                cfg = s_listen_cfgs[listen_idx];
            }
            s_survey_listen = true;
            portEXIT_CRITICAL(&s_lock);

            if (cfg.channel != 0) {
                (void)wifi_radio_apply(cfg.channel, cfg.second, cfg.bw);
            }
            wifi_scan_promisc_set(true);

            uint32_t dwell = (cfg_n > 1)
                                 ? (s_speed == WIRE_SPEED_FAST ? 220u : (s_speed == WIRE_SPEED_QUAL ? 400u : 300u))
                                 : 150u;
            uint32_t slices = dwell / 50u;
            if (slices == 0) {
                slices = 1;
            }
            for (uint32_t s = 0; s < slices; s++) {
                if (!s_listen_on || rssi_tracker_active()) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            if (cfg_n > 1) {
                listen_idx = (uint8_t)((listen_idx + 1u) % cfg_n);
            }
            continue;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void survey_run(uint32_t job)
{
    uint8_t flags;
    portENTER_CRITICAL(&s_lock);
    flags = s_sv_bands;
    portEXIT_CRITICAL(&s_lock);

    bool want24 = (flags & 0x01u) != 0;
    bool want5  = (flags & 0x02u) != 0;
    if (!want24 && !want5) {
        want24 = true;
        want5 = true;
    }

    uint8_t ap_steps = (want24 ? 1u : 0u) + (want5 ? 3u : 0u);
    portENTER_CRITICAL(&s_lock);
    s_sv_total = ap_steps;
    s_sv_done = 0;
    s_sv_state = LINK_ST_AP;
    portEXIT_CRITICAL(&s_lock);

    typedef struct {
        uint16_t mask2;
        uint32_t mask5;
        bool passive;
    } batch_t;
    batch_t batches[4];
    uint8_t nb = 0;
    if (want24) {
        batches[nb++] = (batch_t){ .mask2 = wifi_band24_mask(), .mask5 = 0, .passive = false };
    }
    if (want5) {
        batches[nb++] = (batch_t){ .mask2 = 0, .mask5 = wifi_band5_nodfs_mask(), .passive = false };
        batches[nb++] = (batch_t){ .mask2 = 0, .mask5 = wifi_band5_dfs1_mask(), .passive = true };
        batches[nb++] = (batch_t){ .mask2 = 0, .mask5 = wifi_band5_dfs2_mask(), .passive = true };
    }

    for (uint8_t i = 0; i < nb; i++) {
        if (s_job != job || s_cancel) {
            goto cancelled;
        }
        if (survey_radio_busy()) {
            service_active_modes();
            if (s_job != job || s_cancel) {
                goto cancelled;
            }
        }
        int rc = survey_scan_batch(batches[i].mask2, batches[i].mask5, batches[i].passive, job);
        if (rc < 0) {
            if (survey_radio_busy()) {
                i--;
                continue;
            }
            goto cancelled;
        }
        portENTER_CRITICAL(&s_lock);
        if (s_job == job) {
            s_sv_done = (uint8_t)(i + 1u);
        }
        portEXIT_CRITICAL(&s_lock);
    }

    /* Фаза 2: быстрый сбор клиентов на уникальных каналах найденных сетей (от сильных к слабым). */
    wifi_radio_cfg_t ch_list[32];
    uint8_t nu = 0;
    uint8_t max_ch = s_speed == WIRE_SPEED_FAST ? 10u : (s_speed == WIRE_SPEED_QUAL ? 32u : 16u);
    portENTER_CRITICAL(&s_lock);
    for (uint16_t i = 0; i < s_ap_n && nu < max_ch && nu < 32u; i++) {
        uint8_t ch = s_aps[i].channel;
        if (ch == 0) {
            continue;
        }
        bool seen = false;
        for (uint8_t k = 0; k < nu; k++) {
            if (ch_list[k].channel == ch) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            cfg_from_ap(&s_aps[i], &ch_list[nu]);
            nu++;
        }
    }
    s_sv_state = LINK_ST_STA;
    s_sv_total = (uint8_t)(nb + nu);
    portEXIT_CRITICAL(&s_lock);

    int slices = s_speed == WIRE_SPEED_FAST ? 5 : (s_speed == WIRE_SPEED_QUAL ? 16 : 9);
    for (uint8_t i = 0; i < nu; i++) {
        if (s_job != job || s_cancel) {
            goto cancelled;
        }
        if (survey_radio_busy()) {
            service_active_modes();
            if (s_job != job || s_cancel) {
                goto cancelled;
            }
        }
        if (wifi_radio_apply(ch_list[i].channel, ch_list[i].second, ch_list[i].bw) == 0) {
            portENTER_CRITICAL(&s_lock);
            s_survey_listen = true;
            portEXIT_CRITICAL(&s_lock);
            wifi_scan_promisc_set(true);
            for (int sl = 0; sl < slices; sl++) {
                if (s_job != job || s_cancel || survey_radio_busy()) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(STA_SLICE_MS));
            }
            portENTER_CRITICAL(&s_lock);
            s_survey_listen = false;
            portEXIT_CRITICAL(&s_lock);
            if (!rssi_tracker_active() && !s_listen_on && !s_track_hold) {
                wifi_scan_promisc_set(false);
            }
        }
        if (survey_radio_busy()) {
            i--;
            continue;
        }
        portENTER_CRITICAL(&s_lock);
        if (s_job == job) {
            s_sv_done = (uint8_t)(nb + i + 1u);
            if (s_sta_n > 1) {
                qsort(s_stas, s_sta_n, sizeof(s_stas[0]), cmp_sta_rssi);
            }
            s_sv_rev++;
        }
        portEXIT_CRITICAL(&s_lock);
    }

    if (s_job != job || s_cancel) {
        goto cancelled;
    }
    portENTER_CRITICAL(&s_lock);
    if (s_job == job) {
        s_sv_state = LINK_ST_DONE;
        s_sv_done = s_sv_total;
        s_sv_rev++;
    }
    portEXIT_CRITICAL(&s_lock);
    ESP_LOGI(TAG, "turbo survey done: ap=%u sta=%u", (unsigned)s_ap_n, (unsigned)s_sta_n);
    return;

cancelled:
    portENTER_CRITICAL(&s_lock);
    s_survey_listen = false;
    if (s_job == job) {
        s_sv_state = LINK_ST_CANCEL;
    }
    portEXIT_CRITICAL(&s_lock);
    if (!rssi_tracker_active() && !s_listen_on) {
        wifi_scan_promisc_set(false);
    }
}

static void survey_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (survey_radio_busy()) {
            service_active_modes();
            continue;
        }
        uint32_t job;
        portENTER_CRITICAL(&s_lock);
        job = s_job;
        portEXIT_CRITICAL(&s_lock);
        if (s_inited && job != s_ran_job) {
            s_ran_job = job;
            survey_run(job);
            continue;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    }
}

void wifi_survey_wake(void)
{
    if (s_survey_task != NULL) {
        xTaskNotifyGive(s_survey_task);
    }
}

void wifi_survey_set_speed(uint8_t speed)
{
    if (speed > WIRE_SPEED_QUAL) {
        speed = WIRE_SPEED_MED;
    }
    s_speed = speed;
    rssi_tracker_set_speed(speed);
}

static void add_listen_target_locked(const ap_entry_t *ap)
{
    if (s_listen_bssid_n < LISTEN_SLOTS) {
        bool dup = false;
        for (uint8_t i = 0; i < s_listen_bssid_n; i++) {
            if (memcmp(s_listen_bssids[i], ap->bssid, 6) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            memcpy(s_listen_bssids[s_listen_bssid_n++], ap->bssid, 6);
        }
    }
    if (ap->channel != 0 && s_listen_cfg_n < LISTEN_SLOTS) {
        bool dup_ch = false;
        for (uint8_t i = 0; i < s_listen_cfg_n; i++) {
            if (s_listen_cfgs[i].channel == ap->channel) {
                dup_ch = true;
                break;
            }
        }
        if (!dup_ch) {
            cfg_from_ap(ap, &s_listen_cfgs[s_listen_cfg_n++]);
        }
    }
}

void wifi_survey_listen(const uint8_t bssid[6])
{
    if (bssid == NULL) {
        return;
    }
    esp_wifi_scan_stop();
    portENTER_CRITICAL(&s_lock);
    s_listen_bssid_n = 0;
    s_listen_cfg_n = 0;
    int idx = find_ap_locked(bssid);
    if (idx >= 0) {
        add_listen_target_locked(&s_aps[idx]);
        /* Подключаем все парные BSSID этой же сети (2.4 + 5 ГГц), чтобы видеть клиентов в обоих диапазонах! */
        for (uint16_t j = 0; j < s_ap_n; j++) {
            if ((int)j != idx && aps_are_dual_pair(&s_aps[idx], &s_aps[j])) {
                add_listen_target_locked(&s_aps[j]);
            }
        }
    } else {
        memcpy(s_listen_bssids[0], bssid, 6);
        s_listen_bssid_n = 1;
    }
    s_listen_on = true;
    s_survey_listen = true;
    portEXIT_CRITICAL(&s_lock);
    wifi_survey_wake();
}

void wifi_survey_listen_stop(void)
{
    portENTER_CRITICAL(&s_lock);
    s_listen_on = false;
    s_survey_listen = false;
    s_listen_bssid_n = 0;
    s_listen_cfg_n = 0;
    portEXIT_CRITICAL(&s_lock);
    if (!rssi_tracker_active()) {
        wifi_scan_promisc_set(false);
    }
}

bool wifi_survey_is_listening(void)
{
    return s_listen_on;
}

void wifi_survey_start(uint8_t flags, uint8_t speed)
{
    wifi_survey_set_speed(speed);
    flags &= 0x03u;
    if (flags == 0) {
        flags = 0x03u;
    }
    portENTER_CRITICAL(&s_lock);
    s_ap_n = 0;
    s_sta_n = 0;
    s_survey_listen = false;
    s_listen_on = false;
    s_listen_bssid_n = 0;
    s_listen_cfg_n = 0;
    s_sv_bands = flags;
    s_sv_done = 0;
    s_sv_total = 0;
    s_sv_state = s_inited ? LINK_ST_AP : LINK_ST_DONE;
    s_cancel = false;
    s_track_hold = false;
    s_job++;
    s_sv_rev++;
    portEXIT_CRITICAL(&s_lock);
    if (!s_inited) {
        return;
    }
    if (!wifi_conn_radio_idle()) {
        (void)wifi_conn_disconnect();
    }
    esp_wifi_scan_stop();
    wifi_survey_wake();
}

void wifi_survey_pause_for_track(void)
{
    s_track_hold = true;
    esp_wifi_scan_stop();
    wifi_survey_wake();
}

void wifi_survey_release_track(void)
{
    if (wifi_conn_radio_idle()) {
        s_track_hold = false;
    }
    wifi_survey_wake();
}

void wifi_survey_cancel(void)
{
    s_cancel = true;
    s_listen_on = false;
    esp_wifi_scan_stop();
    portENTER_CRITICAL(&s_lock);
    s_survey_listen = false;
    if (s_sv_state == LINK_ST_AP || s_sv_state == LINK_ST_STA) {
        s_sv_state = LINK_ST_CANCEL;
    }
    portEXIT_CRITICAL(&s_lock);
}

void wifi_survey_stat(link_stat_t *out)
{
    if (out == NULL) {
        return;
    }
    portENTER_CRITICAL(&s_lock);
    out->state = s_sv_state;
    out->bands = s_sv_bands;
    out->done = s_sv_done;
    out->total = s_sv_total;
    out->ap_count = s_ap_n;
    out->sta_count = s_sta_n;
    out->rev = s_sv_rev;
    portEXIT_CRITICAL(&s_lock);
}

static uint8_t count_stas_for_ap_locked(const ap_entry_t *ap)
{
    uint8_t n = 0;
    for (uint16_t i = 0; i < s_sta_n; i++) {
        bool match = (memcmp(s_stas[i].bssid, ap->bssid, 6) == 0) ||
                     (memcmp(s_stas[i].bssid2, ap->bssid, 6) == 0);
        if (!match && (ap->flags & WIRE_AP_F_DUAL) != 0) {
            /* Если AP двухдиапазонная, учитываем клиентов парной точки тоже. */
            int p1 = find_ap_locked(s_stas[i].bssid);
            if (p1 >= 0 && aps_are_dual_pair(ap, &s_aps[p1])) {
                match = true;
            }
        }
        if (match && n < 255u) {
            n++;
        }
    }
    return n;
}

static void pack_ap_locked(const ap_entry_t *ap, uint8_t dst[WIRE_AP_REC], int64_t now)
{
    memset(dst, 0, WIRE_AP_REC);
    memcpy(dst + WIRE_AP_BSSID, ap->bssid, 6);
    dst[WIRE_AP_RSSI] = (uint8_t)ap->rssi;
    dst[WIRE_AP_CHAN] = ap->channel;
    dst[WIRE_AP_AUTH] = ap->auth;
    dst[WIRE_AP_FLAGS] = ap->flags;
    dst[WIRE_AP_BW] = bw_to_wire(ap->bw);
    dst[WIRE_AP_STAS] = count_stas_for_ap_locked(ap);
    if (ap->ssid_len > 0) {
        memcpy(dst + WIRE_AP_SSID, ap->ssid, ap->ssid_len);
    }
    dst[WIRE_AP_SEC] = ap->second;
    int64_t age = (now - ap->last_us) / 1000000LL;
    if (age < 0) age = 0;
    if (age > 255) age = 255;
    dst[WIRE_AP_AGE] = (uint8_t)age;
}

static void pack_sta_locked(const sta_entry_t *st, uint8_t dst[WIRE_STA_REC], int64_t now)
{
    memset(dst, 0, WIRE_STA_REC);
    memcpy(dst + WIRE_STA_MAC, st->mac, 6);
    dst[WIRE_STA_RSSI] = (uint8_t)st->rssi;
    int64_t age = (now - st->last_us) / 1000000LL;
    if (age < 0) age = 0;
    if (age > 255) age = 255;
    dst[WIRE_STA_SEEN] = (uint8_t)age;
    memcpy(dst + WIRE_STA_BSSID, st->bssid, 6);
    dst[WIRE_STA_CHAN] = st->channel;
    dst[WIRE_STA_FLAGS] = st->flags;
    dst[WIRE_STA_PKTS] = (uint8_t)(st->pkts & 0xFFu);
    dst[WIRE_STA_PKTS + 1u] = (uint8_t)(st->pkts >> 8);
    memcpy(dst + WIRE_STA_BSSID2, st->bssid2, 6);
    dst[WIRE_STA_CHAN2] = st->ch2;
}

size_t wifi_survey_page_ap(uint16_t offset, uint8_t *dst, size_t cap)
{
    if (dst == NULL || cap < WIRE_AP_REC) {
        return 0;
    }
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (offset >= s_ap_n) {
        portEXIT_CRITICAL(&s_lock);
        return 0;
    }
    uint16_t nrec = (uint16_t)(cap / WIRE_AP_REC);
    if (nrec > LINK_AP_PAGE) {
        nrec = LINK_AP_PAGE;
    }
    if ((uint32_t)offset + nrec > s_ap_n) {
        nrec = (uint16_t)(s_ap_n - offset);
    }
    for (uint16_t i = 0; i < nrec; i++) {
        pack_ap_locked(&s_aps[offset + i], dst + (size_t)i * WIRE_AP_REC, now);
    }
    portEXIT_CRITICAL(&s_lock);
    return (size_t)nrec * WIRE_AP_REC;
}

size_t wifi_survey_page_sta(uint16_t offset, uint8_t *dst, size_t cap)
{
    if (dst == NULL || cap < WIRE_STA_REC) {
        return 0;
    }
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (offset >= s_sta_n) {
        portEXIT_CRITICAL(&s_lock);
        return 0;
    }
    uint16_t nrec = (uint16_t)(cap / WIRE_STA_REC);
    if (nrec > LINK_STA_PAGE) {
        nrec = LINK_STA_PAGE;
    }
    if ((uint32_t)offset + nrec > s_sta_n) {
        nrec = (uint16_t)(s_sta_n - offset);
    }
    for (uint16_t i = 0; i < nrec; i++) {
        pack_sta_locked(&s_stas[offset + i], dst + (size_t)i * WIRE_STA_REC, now);
    }
    portEXIT_CRITICAL(&s_lock);
    return (size_t)nrec * WIRE_STA_REC;
}

size_t wifi_survey_scan_cache(uint8_t flags, uint8_t *dst, size_t cap)
{
    if (dst == NULL || cap < WIRE_AP_REC) {
        return 0;
    }
    flags &= 0x03u;
    if (flags == 0) {
        flags = 0x03u;
    }
    bool want24 = (flags & 0x01u) != 0;
    bool want5  = (flags & 0x02u) != 0;
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    size_t used = 0;
    uint16_t copied = 0;
    for (uint16_t i = 0; i < s_ap_n && copied < LINK_AP_PAGE; i++) {
        bool is5 = s_aps[i].channel > 14;
        if ((is5 && !want5) || (!is5 && !want24)) {
            continue;
        }
        if (used + WIRE_AP_REC > cap) {
            break;
        }
        pack_ap_locked(&s_aps[i], dst + used, now);
        used += WIRE_AP_REC;
        copied++;
    }
    portEXIT_CRITICAL(&s_lock);
    return used;
}

size_t wifi_survey_stas_cache(const uint8_t bssid[6], uint8_t *dst, size_t cap)
{
    if (bssid == NULL || dst == NULL || cap < WIRE_STA_REC) {
        return 0;
    }
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    size_t used = 0;
    uint16_t copied = 0;
    for (uint16_t i = 0; i < s_sta_n && copied < LINK_STA_PAGE; i++) {
        if (memcmp(s_stas[i].bssid, bssid, 6) != 0 && memcmp(s_stas[i].bssid2, bssid, 6) != 0) {
            continue;
        }
        if (used + WIRE_STA_REC > cap) {
            break;
        }
        pack_sta_locked(&s_stas[i], dst + used, now);
        used += WIRE_STA_REC;
        copied++;
    }
    portEXIT_CRITICAL(&s_lock);
    return used;
}
