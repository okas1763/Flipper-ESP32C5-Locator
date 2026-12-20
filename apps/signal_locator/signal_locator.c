#include "wire_client.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_spi.h>
#include <gui/gui.h>
#include <gui/modules/text_input.h>
#include <gui/view_dispatcher.h>
#include <notification/notification_messages.h>
#include <power/power_service/power.h>
#include <storage/storage.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const uint8_t u8g2_font_haxrcorp4089_t_cyrillic[];

#define TAG "Locator"

#define LOC_MAX_APS   48u
#define LOC_MAX_STAS  64u
#define LOC_MAX_ARP   48u
#define LOC_MAC_LEN   6u
#define LOC_HIST_LEN  24u
#define LOC_TICK_MS   40u
#define LOC_TRACK_MS  80u
#define LOC_SCAN_MS   120u
#define LOC_LISTEN_MS 150u

#define LOC_TYPE_CMD  0x01u
#define LOC_TYPE_DATA 0x02u
#define LOC_TYPE_ACK  0x03u
#define LOC_ACK_OK    0x00u
#define LOC_WIRE_MAX  520u
#define LOC_READY_MS  400u

#define LOC_RSSI_FAR  (-98)
#define LOC_RSSI_NEAR (-30)
#define LOC_BEEP_FAR  1150
#define LOC_BEEP_NEAR 70
#define LOC_VIBE_FAR  18
#define LOC_VIBE_NEAR 65
#define LOC_TONE_MS   32u

#define LOC_CFG_DIR        "/ext/apps_data/signal_locator"
#define LOC_CFG_PATH       "/ext/apps_data/signal_locator/config.bin"
#define LOC_ALIAS_PATH     "/ext/apps_data/signal_locator/aliases.bin"
#define LOC_MAX_ALIASES    64u
#define LOC_ALIAS_NAME_LEN 20u

typedef enum {
    LocViewMenu,
    LocViewList,
    LocViewInfo,
    LocViewTrack,
    LocViewSettings,
    LocViewPass,
} LocViewId;

typedef enum {
    LocTextWifiPass = 0,
    LocTextAlias = 1,
} LocTextKind;

typedef enum {
    LocModeDevices = 0,
    LocModeRouters = 1,
} LocMode;

typedef enum {
    LocWorkIdle = 0,
    LocWorkScan,
    LocWorkListen,
    LocWorkJoin,
    LocWorkArp,
} LocWork;

typedef enum {
    LocListAps = 0,
    LocListStas,
    LocListArp,
    LocListAliases,
} LocListKind;

typedef struct {
    uint8_t mac[LOC_MAC_LEN];
    char name[LOC_ALIAS_NAME_LEN];
} LocAlias;

typedef struct {
    char magic[4];
    uint8_t count;
    uint8_t reserved[3];
} LocAliasHeader;

typedef struct {
    char magic[4];
    uint8_t speed;
    uint8_t band;
    uint8_t buzzer;
    uint8_t vibration;
} LocConfig;

typedef struct {
    uint8_t bssid[LOC_MAC_LEN];
    int8_t rssi;
    uint8_t channel;
    uint8_t auth;
    uint8_t flags;
    uint8_t bw;
    uint8_t sta_count;
    char ssid[WIRE_AP_SSID_N + 1];
} LocAp;

typedef struct {
    uint8_t mac[LOC_MAC_LEN];
    uint8_t bssid[LOC_MAC_LEN];
    uint8_t bssid2[LOC_MAC_LEN];
    int8_t rssi;
    uint8_t last_seen_s;
    uint8_t channel;
    uint8_t ch2;
    uint8_t flags;
    uint16_t pkts;
} LocSta;

typedef struct {
    char header_left[40];
    char header_right[20];
    bool scanning;
    uint8_t prog_done;
    uint8_t prog_total;
    bool no_link;
    bool signal_bar;
    uint8_t count;
    uint8_t selected;
    char band_tag[LOC_MAX_STAS][8];
    char main_text[LOC_MAX_STAS][28];
    char right_tag[LOC_MAX_STAS][14];
    int8_t level[LOC_MAX_STAS];
    char empty_msg[48];
    char footer[64];
} LocListModel;

typedef struct {
    bool no_link;
    bool has_target;
    bool valid;
    bool lost;
    bool sound;
    int8_t rssi;
    uint8_t age_ds;
    uint8_t channel;
    uint8_t flags;
    char title[36];
    int8_t hist[LOC_HIST_LEN];
    uint8_t hist_n;
} LocTrackModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* vd;
    View* menu_view;
    View* list_view;
    View* info_view;
    View* track_view;
    View* set_view;
    TextInput* text_in;
    NotificationApp* notifications;
    Power* power;

    bool otg_was_on;
    bool booting_c5;
    uint8_t boot_retries;
    uint32_t last_ping_tick;

    bool linked;
    uint8_t speed;
    uint8_t default_band; /* 0=Все, 1=2.4, 2=5 */
    bool buzzer;
    bool vibration;
    bool sound;

    LocViewId view;
    LocMode mode;
    LocWork work;
    LocListKind list_kind;
    LocTextKind text_kind;

    uint8_t menu_sel;
    uint8_t set_row;
    uint8_t band_filter;
    uint8_t scanned_bands;

    LocAlias aliases[LOC_MAX_ALIASES];
    uint8_t alias_count;
    uint8_t alias_sel;
    char alias_buf[LOC_ALIAS_NAME_LEN];

    uint8_t info_mac[LOC_MAC_LEN];
    int8_t info_rssi;
    uint8_t info_channel;
    uint8_t info_band_flags; /* 1=2.4, 2=5, 3=2+5 */
    bool info_has_signal;
    char info_sub[36];
    char info_fallback[36];
    uint8_t info_sel;
    LocViewId info_return;

    bool scan_active;
    uint8_t survey_state;
    uint8_t chan_done;
    uint8_t chan_total;
    uint16_t remote_aps;
    uint16_t remote_stas;
    uint8_t last_rev;
    uint32_t last_poll_tick;

    /* Стабильные массивы: новые записи добавляются в конец, существующие обновляются на месте. */
    LocAp aps[LOC_MAX_APS];
    uint8_t ap_count;
    LocSta stas[LOC_MAX_STAS];
    uint8_t sta_count;

    uint8_t order[LOC_MAX_STAS];
    uint8_t shown;
    uint8_t ap_sel;
    uint8_t sta_sel;
    /* Привязка курсора к точному MAC/BSSID, чтобы выделение никогда не прыгало на чужое устройство. */
    bool ap_pin_valid;
    uint8_t ap_pin_bssid[LOC_MAC_LEN];
    bool sta_pin_valid;
    uint8_t sta_pin_mac[LOC_MAC_LEN];

    uint8_t sel_bssid[LOC_MAC_LEN];
    uint8_t sel_flags;
    char sel_ssid[WIRE_AP_SSID_N + 1];
    char pass_buf[65];

    uint8_t join_step;
    uint8_t join_state;
    wire_host_t arp[LOC_MAX_ARP];
    uint8_t arp_n;
    uint8_t arp_sel;
    uint16_t arp_done;
    uint16_t arp_total;
    uint16_t arp_found;
    char banner[44];

    bool tracking;
    bool trac_sent;
    bool has_target;
    uint8_t target[LOC_MAC_LEN];
    char target_label[36];
    LocViewId track_return;
    wire_track_t trk;
    int8_t rssi_hist[LOC_HIST_LEN];
    uint8_t rssi_hist_n;
    uint32_t last_track_tick;
    bool beep_armed;
    uint32_t last_beep_tick;

    uint8_t spi_tx[LOC_WIRE_MAX];
    uint8_t spi_rx[LOC_WIRE_MAX];
} LocatorApp;

typedef struct {
    bool clocked;
    bool spi_ok;
    bool is_ack;
    bool ack_ok;
    uint8_t type;
    uint16_t length;
    uint8_t status;
    const uint8_t* payload;
} LocXfer;

static int32_t loc_map(int32_t x, int32_t in0, int32_t in1, int32_t out0, int32_t out1) {
    if(x < in0) x = in0;
    if(x > in1) x = in1;
    return out0 + (x - in0) * (out1 - out0) / (in1 - in0);
}

static const char* loc_auth_label(uint8_t auth) {
    switch(auth) {
    case WIRE_AUTH_OPEN:
        return "Откр";
    case WIRE_AUTH_WEP:
        return "WEP";
    case WIRE_AUTH_WPA:
        return "WPA";
    case WIRE_AUTH_WPA2:
        return "WPA2";
    case WIRE_AUTH_WPA_WPA2:
        return "WPA2";
    case WIRE_AUTH_WPA3:
        return "WPA3";
    case WIRE_AUTH_WPA2_WPA3:
        return "WPA2/3";
    case WIRE_AUTH_ENT:
        return "Корп";
    default:
        return "Друг";
    }
}

static const char* loc_band_hdr(uint8_t filter) {
    if(filter == 1) return "2.4 ГГц";
    if(filter == 2) return "5 ГГц";
    return "Все";
}

static const char* loc_speed_ru(uint8_t speed) {
    if(speed == WIRE_SPEED_FAST) return "Быстро";
    if(speed == WIRE_SPEED_QUAL) return "Точно";
    return "Средне";
}

static const char* loc_band_cfg_ru(uint8_t band) {
    if(band == 1) return "Только 2.4";
    if(band == 2) return "Только 5";
    return "2.4 и 5 ГГц";
}

static void loc_fmt_mac(char* dst, size_t n, const uint8_t mac[LOC_MAC_LEN]) {
    snprintf(
        dst,
        n,
        "%02X:%02X:%02X:%02X:%02X:%02X",
        mac[0],
        mac[1],
        mac[2],
        mac[3],
        mac[4],
        mac[5]);
}

static void loc_copy_ssid(char* dst, size_t n, const uint8_t* src) {
    size_t i = 0;
    for(; i + 1 < n && i < WIRE_AP_SSID_N && src[i] != 0; i++) {
        unsigned char c = src[i];
        dst[i] = (c >= 0x20 && c <= 0x7e) ? (char)c : '?';
    }
    dst[i] = '\0';
}

static void loc_read_ap(const uint8_t rec[WIRE_AP_REC], LocAp* ap) {
    memset(ap, 0, sizeof(*ap));
    memcpy(ap->bssid, rec + WIRE_AP_BSSID, LOC_MAC_LEN);
    ap->rssi = (int8_t)rec[WIRE_AP_RSSI];
    ap->channel = rec[WIRE_AP_CHAN];
    ap->auth = rec[WIRE_AP_AUTH];
    ap->flags = rec[WIRE_AP_FLAGS];
    ap->bw = rec[WIRE_AP_BW];
    ap->sta_count = rec[WIRE_AP_STAS];
    loc_copy_ssid(ap->ssid, sizeof(ap->ssid), rec + WIRE_AP_SSID);
}

static void loc_read_sta(const uint8_t rec[WIRE_STA_REC], LocSta* sta) {
    memset(sta, 0, sizeof(*sta));
    memcpy(sta->mac, rec + WIRE_STA_MAC, LOC_MAC_LEN);
    sta->rssi = (int8_t)rec[WIRE_STA_RSSI];
    sta->last_seen_s = rec[WIRE_STA_SEEN];
    memcpy(sta->bssid, rec + WIRE_STA_BSSID, LOC_MAC_LEN);
    sta->channel = rec[WIRE_STA_CHAN];
    sta->flags = rec[WIRE_STA_FLAGS];
    sta->pkts = (uint16_t)rec[WIRE_STA_PKTS] | ((uint16_t)rec[WIRE_STA_PKTS + 1u] << 8);
    memcpy(sta->bssid2, rec + WIRE_STA_BSSID2, LOC_MAC_LEN);
    sta->ch2 = rec[WIRE_STA_CHAN2];
}

/* --- Транспорт ESP Link --- */

static uint16_t loc_crc16(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFF;
    for(size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for(uint8_t bit = 0; bit < 8; bit++) {
            if((crc & 0x8000u) != 0) crc = (uint16_t)((crc << 1) ^ 0x1021u);
            else crc = (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static size_t loc_pack(uint8_t* frame, uint8_t type, const uint8_t* payload, uint16_t length) {
    frame[0] = (uint8_t)(length & 0xFFu);
    frame[1] = (uint8_t)((length >> 8) & 0xFFu);
    frame[2] = type;
    if(length > 0 && payload != NULL) memcpy(&frame[3], payload, length);
    uint16_t crc = loc_crc16(&frame[2], (size_t)length + 1u);
    frame[3u + length] = (uint8_t)(crc & 0xFFu);
    frame[4u + length] = (uint8_t)((crc >> 8) & 0xFFu);
    return (size_t)length + 5u;
}

static bool loc_wait_ready(uint32_t timeout_ms) {
    for(uint8_t i = 0; i < 15; i++) {
        if(furi_hal_gpio_read(&gpio_ext_pb2)) return true;
        furi_delay_us(200);
    }
    uint32_t start = furi_get_tick();
    uint32_t limit = furi_ms_to_ticks(timeout_ms);
    while(!furi_hal_gpio_read(&gpio_ext_pb2)) {
        if((furi_get_tick() - start) >= limit) return false;
        furi_delay_ms(1);
    }
    return true;
}

static LocXfer loc_xfer_ms(
    LocatorApp* app,
    const uint8_t* payload,
    uint16_t length,
    bool wait_ready,
    uint32_t ready_ms) {
    LocXfer result;
    memset(&result, 0, sizeof(result));
    if(wait_ready && !loc_wait_ready(ready_ms)) return result;

    memset(app->spi_tx, 0, sizeof(app->spi_tx));
    memset(app->spi_rx, 0, sizeof(app->spi_rx));
    size_t logical = loc_pack(app->spi_tx, LOC_TYPE_CMD, payload, length);
    if(logical == 0 || logical > 517u) {
        result.clocked = true;
        return result;
    }

    const FuriHalSpiBusHandle* handle = &furi_hal_spi_bus_handle_external;
    furi_hal_spi_acquire(handle);
    furi_delay_us(2);
    bool ok = furi_hal_spi_bus_trx(handle, app->spi_tx, app->spi_rx, 2, 100);

    uint16_t rx_len = (uint16_t)app->spi_rx[0] | ((uint16_t)app->spi_rx[1] << 8);
    bool rx_len_ok = rx_len <= 512u;
    size_t their = rx_len_ok ? (size_t)rx_len + 5u : 0u;
    size_t need = logical > their ? logical : their;
    size_t wire = (need + 3u) & ~3u;
    if(wire < 4u) wire = 4u;
    if(wire > LOC_WIRE_MAX) wire = LOC_WIRE_MAX;

    if(ok && wire > 2u) {
        ok = furi_hal_spi_bus_trx(handle, app->spi_tx + 2, app->spi_rx + 2, wire - 2u, 100) && ok;
    }
    furi_delay_us(2);
    furi_hal_spi_release(handle);

    result.clocked = true;
    result.spi_ok = ok;
    if(!ok || !rx_len_ok) return result;

    size_t total = (size_t)rx_len + 5u;
    bool zeros = true;
    for(size_t i = 0; i < total; i++) {
        if(app->spi_rx[i] != 0) {
            zeros = false;
            break;
        }
    }
    if(zeros) return result;

    result.type = app->spi_rx[2];
    result.length = rx_len;
    uint16_t expect = loc_crc16(&app->spi_rx[2], (size_t)rx_len + 1u);
    uint16_t got = (uint16_t)app->spi_rx[3u + rx_len] | ((uint16_t)app->spi_rx[4u + rx_len] << 8);
    if(expect != got) return result;

    result.payload = rx_len > 0 ? &app->spi_rx[3] : NULL;
    if(result.type == LOC_TYPE_ACK) {
        result.is_ack = true;
        if(rx_len >= 1 && result.payload != NULL) {
            result.status = result.payload[0];
            result.ack_ok = result.status == LOC_ACK_OK;
        } else if(rx_len == 0) {
            result.ack_ok = true;
        }
    }
    return result;
}

static LocXfer loc_request(LocatorApp* app, const uint8_t* payload, uint16_t length) {
    LocXfer sent = loc_xfer_ms(app, payload, length, true, LOC_READY_MS);
    if(!sent.clocked) {
        LocXfer empty;
        memset(&empty, 0, sizeof(empty));
        return empty;
    }
    return loc_xfer_ms(app, NULL, 0, true, LOC_READY_MS);
}

static bool loc_ping(LocatorApp* app) {
    static const uint8_t ping[] = {'p', 'i', 'n', 'g'};
    static const uint8_t sample[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    furi_check(loc_crc16(sample, sizeof(sample)) == 0x29B1);

    (void)loc_xfer_ms(app, NULL, 0, false, LOC_READY_MS);
    LocXfer sent = loc_xfer_ms(app, ping, sizeof(ping), true, 600);
    if(!sent.clocked) return false;
    LocXfer tail = loc_xfer_ms(app, NULL, 0, true, 600);
    bool ok = tail.clocked && tail.is_ack && tail.length >= 1 && tail.status == LOC_ACK_OK;
    if(ok) {
        uint8_t cmd[5];
        uint16_t n = wire_cmd_rate(cmd, app->speed);
        (void)loc_request(app, cmd, n);
    }
    return ok;
}

/* --- Звук и вибрация --- */

static void loc_silence(LocatorApp* app) {
    notification_message_block(app->notifications, &sequence_reset_sound);
    notification_message_block(app->notifications, &sequence_reset_vibro);
}

static void loc_pulse(LocatorApp* app, bool sound, bool vibe, float freq_hz, uint32_t vibe_ms) {
    if(!sound && !vibe) return;

    uint32_t hold = LOC_TONE_MS;
    if(vibe && vibe_ms > hold) hold = vibe_ms;

    NotificationMessage delay;
    memset(&delay, 0, sizeof(delay));
    delay.type = NotificationMessageTypeDelay;
    delay.data.delay.length = hold;

    NotificationMessage sound_on;
    memset(&sound_on, 0, sizeof(sound_on));
    sound_on.type = NotificationMessageTypeSoundOn;
    sound_on.data.sound.frequency = freq_hz;
    sound_on.data.sound.volume = 1.0f;

    NotificationMessage vibe_on;
    memset(&vibe_on, 0, sizeof(vibe_on));
    vibe_on.type = NotificationMessageTypeVibro;
    vibe_on.data.vibro.on = true;

    const NotificationSequence sequence = {
        sound ? &message_force_speaker_volume_setting_1f : &message_sound_off,
        vibe ? &message_force_vibro_setting_on : &message_vibro_off,
        sound ? &sound_on : &message_sound_off,
        vibe ? &vibe_on : &message_vibro_off,
        &delay,
        &message_sound_off,
        &message_vibro_off,
        NULL,
    };
    notification_message_block(app->notifications, &sequence);
}

/* --- Настройки на SD --- */

static void loc_cfg_save(const LocatorApp* app) {
    LocConfig cfg;
    memcpy(cfg.magic, "LOC2", 4);
    cfg.speed = app->speed;
    cfg.band = app->default_band;
    cfg.buzzer = app->buzzer ? 1u : 0u;
    cfg.vibration = app->vibration ? 1u : 0u;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, LOC_CFG_DIR);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, LOC_CFG_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_write(file, &cfg, sizeof(cfg));
        storage_file_close(file);
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

static void loc_cfg_load(LocatorApp* app) {
    app->speed = WIRE_SPEED_MED;
    app->default_band = 0;
    app->buzzer = true;
    app->vibration = true;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, LOC_CFG_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        LocConfig cfg;
        if(storage_file_read(file, &cfg, sizeof(cfg)) == sizeof(cfg) &&
           memcmp(cfg.magic, "LOC2", 4) == 0) {
            if(cfg.speed <= WIRE_SPEED_QUAL) app->speed = cfg.speed;
            if(cfg.band <= 2u) app->default_band = cfg.band;
            app->buzzer = cfg.buzzer != 0;
            app->vibration = cfg.vibration != 0;
        }
        storage_file_close(file);
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

/* --- Память имён MAC-адресов на SD --- */

static void loc_alias_save(const LocatorApp* app) {
    LocAliasHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, "LMA1", 4);
    hdr.count = app->alias_count;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, LOC_CFG_DIR);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, LOC_ALIAS_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_write(file, &hdr, sizeof(hdr));
        if(app->alias_count > 0) {
            storage_file_write(file, app->aliases, (size_t)app->alias_count * sizeof(LocAlias));
        }
        storage_file_close(file);
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

static void loc_alias_load(LocatorApp* app) {
    app->alias_count = 0;
    app->alias_sel = 0;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, LOC_ALIAS_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        LocAliasHeader hdr;
        if(storage_file_read(file, &hdr, sizeof(hdr)) == sizeof(hdr) &&
           memcmp(hdr.magic, "LMA1", 4) == 0 && hdr.count <= LOC_MAX_ALIASES) {
            size_t need = (size_t)hdr.count * sizeof(LocAlias);
            if(need == 0 || storage_file_read(file, app->aliases, need) == need) {
                app->alias_count = hdr.count;
                for(uint8_t i = 0; i < app->alias_count; i++) {
                    app->aliases[i].name[LOC_ALIAS_NAME_LEN - 1u] = '\0';
                }
            }
        }
        storage_file_close(file);
    }
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

static int loc_alias_find_idx(const LocatorApp* app, const uint8_t mac[LOC_MAC_LEN]) {
    for(uint8_t i = 0; i < app->alias_count; i++) {
        if(memcmp(app->aliases[i].mac, mac, LOC_MAC_LEN) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static const char* loc_alias_find(const LocatorApp* app, const uint8_t mac[LOC_MAC_LEN]) {
    int idx = loc_alias_find_idx(app, mac);
    if(idx < 0) return NULL;
    return app->aliases[idx].name;
}

static void loc_alias_del(LocatorApp* app, const uint8_t mac[LOC_MAC_LEN]) {
    int idx = loc_alias_find_idx(app, mac);
    if(idx < 0) return;
    uint8_t u = (uint8_t)idx;
    if(u + 1u < app->alias_count) {
        memmove(
            &app->aliases[u],
            &app->aliases[u + 1u],
            (size_t)(app->alias_count - u - 1u) * sizeof(LocAlias));
    }
    app->alias_count--;
    if(app->alias_sel >= app->alias_count && app->alias_count > 0) {
        app->alias_sel = (uint8_t)(app->alias_count - 1u);
    }
    loc_alias_save(app);
}

static void loc_alias_set(LocatorApp* app, const uint8_t mac[LOC_MAC_LEN], const char* raw_name) {
    if(raw_name == NULL) return;
    /* Обрезаем пробелы по краям */
    while(*raw_name == ' ') raw_name++;
    char clean[LOC_ALIAS_NAME_LEN];
    snprintf(clean, sizeof(clean), "%s", raw_name);
    size_t len = strlen(clean);
    while(len > 0 && clean[len - 1u] == ' ') {
        clean[--len] = '\0';
    }
    if(len == 0) {
        loc_alias_del(app, mac);
        return;
    }

    int idx = loc_alias_find_idx(app, mac);
    if(idx >= 0) {
        snprintf(app->aliases[idx].name, sizeof(app->aliases[idx].name), "%s", clean);
    } else if(app->alias_count < LOC_MAX_ALIASES) {
        memcpy(app->aliases[app->alias_count].mac, mac, LOC_MAC_LEN);
        snprintf(
            app->aliases[app->alias_count].name,
            sizeof(app->aliases[app->alias_count].name),
            "%s",
            clean);
        app->alias_count++;
    }
    loc_alias_save(app);
}

/* --- Стабильное обновление списков и привязка курсора по MAC/BSSID --- */

static void loc_upsert_ap(LocatorApp* app, const LocAp* incoming) {
    for(uint8_t i = 0; i < app->ap_count; i++) {
        if(memcmp(app->aps[i].bssid, incoming->bssid, LOC_MAC_LEN) == 0) {
            app->aps[i] = *incoming;
            return;
        }
    }
    if(app->ap_count < LOC_MAX_APS) {
        app->aps[app->ap_count++] = *incoming;
    }
}

static void loc_upsert_sta(LocatorApp* app, const LocSta* incoming) {
    for(uint8_t i = 0; i < app->sta_count; i++) {
        if(memcmp(app->stas[i].mac, incoming->mac, LOC_MAC_LEN) == 0) {
            app->stas[i] = *incoming;
            return;
        }
    }
    if(app->sta_count < LOC_MAX_STAS) {
        app->stas[app->sta_count++] = *incoming;
    }
}

static bool loc_ap_matches_band(const LocatorApp* app, const LocAp* ap) {
    if(app->band_filter == 1) return ap->channel > 0 && ap->channel <= 14;
    if(app->band_filter == 2) return ap->channel > 14;
    return true;
}

static bool loc_sta_belongs_to_sel(const LocatorApp* app, const LocSta* sta) {
    if(memcmp(sta->bssid, app->sel_bssid, LOC_MAC_LEN) == 0) return true;
    if(memcmp(sta->bssid2, app->sel_bssid, LOC_MAC_LEN) == 0) return true;
    if((app->sel_flags & WIRE_AP_F_DUAL) != 0 && app->sel_ssid[0] != '\0') {
        for(uint8_t i = 0; i < app->ap_count; i++) {
            if(strcmp(app->aps[i].ssid, app->sel_ssid) != 0) continue;
            if(memcmp(sta->bssid, app->aps[i].bssid, LOC_MAC_LEN) == 0 ||
               memcmp(sta->bssid2, app->aps[i].bssid, LOC_MAC_LEN) == 0) {
                return true;
            }
        }
    }
    return false;
}

static bool loc_sta_matches_band(const LocatorApp* app, const LocSta* sta) {
    if(app->band_filter == 1) {
        return (sta->flags & WIRE_STA_F_24) != 0 || (sta->channel > 0 && sta->channel <= 14);
    }
    if(app->band_filter == 2) {
        return (sta->flags & WIRE_STA_F_5) != 0 || sta->channel > 14;
    }
    return true;
}

static void loc_pin_current(LocatorApp* app) {
    if(app->shown == 0) return;
    if(app->list_kind == LocListStas && app->sta_sel < app->shown) {
        memcpy(app->sta_pin_mac, app->stas[app->order[app->sta_sel]].mac, LOC_MAC_LEN);
        app->sta_pin_valid = true;
    } else if(app->list_kind == LocListAps && app->ap_sel < app->shown) {
        memcpy(app->ap_pin_bssid, app->aps[app->order[app->ap_sel]].bssid, LOC_MAC_LEN);
        app->ap_pin_valid = true;
    }
}

/* Список клиентов (LocListStas) держим в стабильном порядке обнаружения (без прыжков от RSSI!),
 * а в списке сетей (LocListAps) всегда привязываем курсор к текущему BSSID. */
static void loc_build_order(LocatorApp* app) {
    uint8_t n = 0;
    if(app->list_kind == LocListStas) {
        for(uint8_t i = 0; i < app->sta_count && n < LOC_MAX_STAS; i++) {
            if(!loc_sta_belongs_to_sel(app, &app->stas[i])) continue;
            if(!loc_sta_matches_band(app, &app->stas[i])) continue;
            app->order[n++] = i;
        }
        app->shown = n;
        if(n == 0) {
            app->sta_sel = 0;
            app->sta_pin_valid = false;
            return;
        }
        if(app->sta_pin_valid) {
            for(uint8_t r = 0; r < n; r++) {
                if(memcmp(app->stas[app->order[r]].mac, app->sta_pin_mac, LOC_MAC_LEN) == 0) {
                    app->sta_sel = r;
                    return;
                }
            }
        }
        if(app->sta_sel >= n) app->sta_sel = (uint8_t)(n - 1u);
        memcpy(app->sta_pin_mac, app->stas[app->order[app->sta_sel]].mac, LOC_MAC_LEN);
        app->sta_pin_valid = true;
        return;
    }

    for(uint8_t i = 0; i < app->ap_count && n < LOC_MAX_APS; i++) {
        if(!loc_ap_matches_band(app, &app->aps[i])) continue;
        app->order[n++] = i;
    }
    /* Сортируем сети по убыванию сигнала, при равенстве — по BSSID (детерминированно). */
    for(uint8_t i = 1; i < n; i++) {
        uint8_t key = app->order[i];
        int16_t j = (int16_t)i - 1;
        const LocAp* kap = &app->aps[key];
        while(j >= 0) {
            const LocAp* jap = &app->aps[app->order[j]];
            if(jap->rssi > kap->rssi) break;
            if(jap->rssi == kap->rssi && memcmp(jap->bssid, kap->bssid, LOC_MAC_LEN) <= 0) break;
            app->order[j + 1] = app->order[j];
            j--;
        }
        app->order[j + 1] = key;
    }
    app->shown = n;
    if(n == 0) {
        app->ap_sel = 0;
        app->ap_pin_valid = false;
        return;
    }
    if(app->ap_pin_valid) {
        for(uint8_t r = 0; r < n; r++) {
            if(memcmp(app->aps[app->order[r]].bssid, app->ap_pin_bssid, LOC_MAC_LEN) == 0) {
                app->ap_sel = r;
                return;
            }
        }
    }
    if(app->ap_sel >= n) app->ap_sel = (uint8_t)(n - 1u);
    memcpy(app->ap_pin_bssid, app->aps[app->order[app->ap_sel]].bssid, LOC_MAC_LEN);
    app->ap_pin_valid = true;
}

static void loc_list_publish(LocatorApp* app) {
    LocListModel* m = view_get_model(app->list_view);
    memset(m, 0, sizeof(*m));

    if(app->list_kind == LocListAliases) {
        m->no_link = false;
        m->signal_bar = false;
        m->scanning = false;
        snprintf(m->header_left, sizeof(m->header_left), "Память MAC");
        snprintf(m->header_right, sizeof(m->header_right), "%u", (unsigned)app->alias_count);
        if(app->alias_count == 0) {
            snprintf(m->empty_msg, sizeof(m->empty_msg), "Нет сохранённых имён");
            snprintf(m->footer, sizeof(m->footer), "Back - назад");
        } else {
            m->count = app->alias_count;
            if(app->alias_sel >= app->alias_count) {
                app->alias_sel = (uint8_t)(app->alias_count - 1u);
            }
            m->selected = app->alias_sel;
            for(uint8_t i = 0; i < app->alias_count && i < LOC_MAX_ALIASES; i++) {
                snprintf(m->main_text[i], sizeof(m->main_text[i]), "%s", app->aliases[i].name);
            }
            char mac[18];
            loc_fmt_mac(mac, sizeof(mac), app->aliases[m->selected].mac);
            snprintf(m->footer, sizeof(m->footer), "%s  OK", mac);
        }
        view_commit_model(app->list_view, true);
        return;
    }

    m->no_link = !app->linked;

    if(app->list_kind == LocListArp) {
        m->signal_bar = false;
        m->scanning = (app->work == LocWorkArp);
        m->prog_done = (uint8_t)(app->arp_done > 255 ? 255 : app->arp_done);
        m->prog_total = (uint8_t)(app->arp_total > 255 ? 255 : app->arp_total);
        snprintf(m->header_left, sizeof(m->header_left), "В сети: %u", (unsigned)app->arp_n);
        if(app->work == LocWorkArp) {
            snprintf(
                m->header_right,
                sizeof(m->header_right),
                "%u/%u",
                (unsigned)app->arp_done,
                (unsigned)app->arp_total);
        } else {
            snprintf(m->header_right, sizeof(m->header_right), "Готово");
        }

        if(!app->linked) {
            snprintf(m->empty_msg, sizeof(m->empty_msg), "Нет связи с C5");
        } else if(app->banner[0] != '\0') {
            snprintf(m->empty_msg, sizeof(m->empty_msg), "%s", app->banner);
        } else if(app->arp_n == 0) {
            snprintf(
                m->empty_msg,
                sizeof(m->empty_msg),
                app->work == LocWorkArp ? "Опрос сети..." : "Устройства не найдены");
        } else {
            m->count = app->arp_n;
            if(app->arp_sel >= app->arp_n) app->arp_sel = (uint8_t)(app->arp_n - 1u);
            m->selected = app->arp_sel;
            for(uint8_t i = 0; i < app->arp_n && i < LOC_MAX_ARP; i++) {
                const char* alias = loc_alias_find(app, app->arp[i].mac);
                if(alias != NULL) {
                    snprintf(m->main_text[i], sizeof(m->main_text[i]), "%s", alias);
                } else {
                    snprintf(
                        m->main_text[i],
                        sizeof(m->main_text[i]),
                        "%u.%u.%u.%u",
                        app->arp[i].ip[0],
                        app->arp[i].ip[1],
                        app->arp[i].ip[2],
                        app->arp[i].ip[3]);
                }
                if((app->arp[i].flags & WIRE_ARP_F_GW) != 0) {
                    snprintf(m->right_tag[i], sizeof(m->right_tag[i]), "Роутер");
                }
            }
            const wire_host_t* h = &app->arp[m->selected];
            char mac[18];
            loc_fmt_mac(mac, sizeof(mac), h->mac);
            snprintf(m->footer, sizeof(m->footer), "%s  OK", mac);
        }
        view_commit_model(app->list_view, true);
        return;
    }

    loc_build_order(app);
    m->signal_bar = true;
    m->scanning = app->linked && (app->scan_active || app->work == LocWorkListen);
    m->prog_done = app->chan_done;
    m->prog_total = app->chan_total;
    m->count = app->shown;
    m->selected = app->list_kind == LocListStas ? app->sta_sel : app->ap_sel;
    snprintf(m->header_right, sizeof(m->header_right), "%s", loc_band_hdr(app->band_filter));

    if(app->list_kind == LocListStas) {
        const char* name = app->sel_ssid[0] != '\0' ? app->sel_ssid : "Скрытая";
        snprintf(m->header_left, sizeof(m->header_left), "%.11s (%u)", name, (unsigned)app->shown);
    } else if(app->mode == LocModeRouters) {
        snprintf(m->header_left, sizeof(m->header_left), "Роутеры: %u", (unsigned)app->shown);
    } else {
        snprintf(m->header_left, sizeof(m->header_left), "Сети: %u", (unsigned)app->shown);
    }

    if(!app->linked) {
        snprintf(m->empty_msg, sizeof(m->empty_msg), "Нет связи с C5");
        m->count = 0;
    } else if(app->banner[0] != '\0') {
        snprintf(m->empty_msg, sizeof(m->empty_msg), "%s", app->banner);
        m->count = 0;
    } else if(app->shown == 0) {
        if(app->list_kind == LocListStas) {
            snprintf(m->empty_msg, sizeof(m->empty_msg), "Поиск устройств...");
        } else if(app->scan_active) {
            snprintf(m->empty_msg, sizeof(m->empty_msg), "Поиск сетей...");
        } else {
            snprintf(m->empty_msg, sizeof(m->empty_msg), "Ничего не найдено");
        }
        snprintf(m->footer, sizeof(m->footer), "< > диапазон   Back");
    } else {
        for(uint8_t row = 0; row < app->shown && row < LOC_MAX_STAS; row++) {
            uint8_t idx = app->order[row];
            if(app->list_kind == LocListStas) {
                const LocSta* s = &app->stas[idx];
                m->level[row] = s->rssi;
                bool b24 = (s->flags & WIRE_STA_F_24) != 0;
                bool b5 = (s->flags & WIRE_STA_F_5) != 0;
                if(b24 && b5) snprintf(m->band_tag[row], sizeof(m->band_tag[row]), "2+5");
                else if(b5 || s->channel > 14) snprintf(m->band_tag[row], sizeof(m->band_tag[row]), "5");
                else snprintf(m->band_tag[row], sizeof(m->band_tag[row]), "2.4");

                /* Если у MAC есть сохранённое имя — показываем его, иначе полный 6-байтный MAC. */
                const char* alias = loc_alias_find(app, s->mac);
                if(alias != NULL) {
                    snprintf(m->main_text[row], sizeof(m->main_text[row]), "%s", alias);
                } else {
                    loc_fmt_mac(m->main_text[row], sizeof(m->main_text[row]), s->mac);
                }
                m->right_tag[row][0] = '\0';
            } else {
                const LocAp* ap = &app->aps[idx];
                m->level[row] = ap->rssi;
                if((ap->flags & WIRE_AP_F_DUAL) != 0) {
                    snprintf(m->band_tag[row], sizeof(m->band_tag[row]), "2+5");
                } else if(ap->channel > 14) {
                    snprintf(m->band_tag[row], sizeof(m->band_tag[row]), "5");
                } else {
                    snprintf(m->band_tag[row], sizeof(m->band_tag[row]), "2.4");
                }

                const char* alias = loc_alias_find(app, ap->bssid);
                if(alias != NULL) {
                    snprintf(m->main_text[row], sizeof(m->main_text[row]), "%.12s", alias);
                } else if(ap->ssid[0] != '\0') {
                    snprintf(m->main_text[row], sizeof(m->main_text[row]), "%.12s", ap->ssid);
                } else {
                    snprintf(m->main_text[row], sizeof(m->main_text[row]), "Скрытая");
                }
                snprintf(
                    m->right_tag[row],
                    sizeof(m->right_tag[row]),
                    "%s",
                    loc_auth_label(ap->auth));
            }
        }

        /* Чистая и понятная нижняя строка без шифров */
        if(app->list_kind == LocListStas) {
            const LocSta* s = &app->stas[app->order[m->selected]];
            snprintf(
                m->footer,
                sizeof(m->footer),
                "Сигнал %d дБ  OK - инфо",
                (int)s->rssi);
        } else {
            const LocAp* ap = &app->aps[app->order[m->selected]];
            if(app->mode == LocModeRouters) {
                snprintf(
                    m->footer,
                    sizeof(m->footer),
                    "Канал %u  %d дБ  OK - инфо",
                    (unsigned)ap->channel,
                    (int)ap->rssi);
            } else if(ap->sta_count > 0) {
                snprintf(
                    m->footer,
                    sizeof(m->footer),
                    "Устройств: %u  OK - открыть",
                    (unsigned)ap->sta_count);
            } else {
                snprintf(
                    m->footer,
                    sizeof(m->footer),
                    "Канал %u  OK - устройства",
                    (unsigned)ap->channel);
            }
        }
    }

    view_commit_model(app->list_view, true);
}

static void loc_track_publish(LocatorApp* app) {
    LocTrackModel* m = view_get_model(app->track_view);
    m->no_link = !app->linked;
    m->has_target = app->has_target && app->linked;
    m->valid = app->linked && app->has_target && app->trk.valid && !app->trk.lost;
    m->lost = app->linked && app->has_target && app->trk.lost;
    m->sound = app->sound;
    m->rssi = app->trk.rssi;
    m->age_ds = app->trk.age_ds;
    m->channel = app->trk.channel;
    m->flags = app->trk.flags;
    snprintf(m->title, sizeof(m->title), "%s", app->target_label);
    m->hist_n = app->rssi_hist_n;
    if(m->hist_n > 0) {
        memcpy(m->hist, app->rssi_hist, m->hist_n);
    }
    view_commit_model(app->track_view, true);
}

static void loc_switch(LocatorApp* app, LocViewId id) {
    app->view = id;
    view_dispatcher_switch_to_view(app->vd, id);
}

/* --- Синхронизация страниц с ESP32-C5 --- */

static bool loc_pull_aps(LocatorApp* app) {
    uint8_t cmd[6];
    uint16_t off = 0;
    while(off < app->remote_aps && off < LOC_MAX_APS) {
        uint16_t n = wire_cmd_page(cmd, off);
        LocXfer r = loc_request(app, cmd, n);
        if(!r.clocked) return false;
        if(r.is_ack || r.payload == NULL) break;
        int got = wire_ap_count(r.payload, r.length);
        if(got <= 0) break;
        for(int i = 0; i < got; i++) {
            LocAp incoming;
            loc_read_ap(wire_ap_at(r.payload, i), &incoming);
            loc_upsert_ap(app, &incoming);
        }
        off = (uint16_t)(off + (uint16_t)got);
    }
    return true;
}

static bool loc_pull_stas(LocatorApp* app) {
    uint8_t cmd[6];
    uint16_t off = 0;
    while(off < LOC_MAX_STAS) {
        uint16_t n = wire_cmd_spag(cmd, off);
        LocXfer r = loc_request(app, cmd, n);
        if(!r.clocked) return false;
        if(r.is_ack || r.payload == NULL) break;
        int got = wire_record_count(r.payload, r.length);
        if(got <= 0) break;
        for(int i = 0; i < got; i++) {
            LocSta incoming;
            loc_read_sta(wire_record_at(r.payload, i), &incoming);
            loc_upsert_sta(app, &incoming);
        }
        off = (uint16_t)(off + (uint16_t)got);
        if((uint16_t)got < WIRE_STA_PAGE) break;
    }
    return true;
}

static bool loc_pull_arp(LocatorApp* app) {
    uint8_t cmd[6];
    uint16_t off = 0;
    uint16_t cnt = app->arp_n;
    while(off < app->arp_found && cnt < LOC_MAX_ARP) {
        uint16_t n = wire_cmd_arpg(cmd, off);
        LocXfer r = loc_request(app, cmd, n);
        if(!r.clocked) return false;
        if(r.is_ack || r.payload == NULL) break;
        int got = wire_record_count(r.payload, r.length);
        if(got <= 0) break;
        for(int i = 0; i < got; i++) {
            const uint8_t* rec = wire_record_at(r.payload, i);
            (void)wire_arp_upsert(
                app->arp, &cnt, LOC_MAX_ARP, rec, rec + WIRE_ARP_IP, rec[WIRE_ARP_FLAG], NULL);
        }
        off = (uint16_t)(off + (uint16_t)got);
        if((uint16_t)got < WIRE_STA_PAGE) break;
    }
    app->arp_n = (uint8_t)cnt;
    return true;
}

static void loc_cancel_survey(LocatorApp* app) {
    if(app->linked) {
        uint8_t cmd[4];
        wire_cmd_cncl(cmd);
        (void)loc_request(app, cmd, 4);
    }
    app->scan_active = false;
    app->work = LocWorkIdle;
}

static void loc_start_survey(LocatorApp* app, bool reset_list) {
    if(!app->linked) {
        app->linked = loc_ping(app);
        if(app->linked) app->booting_c5 = false;
    }
    app->list_kind = LocListAps;
    app->banner[0] = '\0';
    if(reset_list) {
        app->ap_count = 0;
        app->sta_count = 0;
        app->ap_sel = 0;
        app->ap_pin_valid = false;
        app->sta_pin_valid = false;
    }
    app->remote_aps = 0;
    app->remote_stas = 0;
    app->chan_done = 0;
    app->chan_total = 0;
    app->last_rev = 0xFF;
    app->last_poll_tick = 0;

    if(app->linked) {
        uint8_t flags = (app->band_filter == 1) ? 0x01u : (app->band_filter == 2 ? 0x02u : 0x03u);
        uint8_t cmd[6];
        uint16_t n = wire_cmd_surv_speed(cmd, flags, app->speed);
        LocXfer r = loc_request(app, cmd, n);
        if(!r.clocked) {
            app->linked = false;
            app->scan_active = false;
            app->work = LocWorkIdle;
        } else {
            app->scanned_bands = reset_list ? flags : (uint8_t)(app->scanned_bands | flags);
            app->scan_active = true;
            app->work = LocWorkScan;
        }
    }
    loc_list_publish(app);
    loc_switch(app, LocViewList);
}

static void loc_start_listen_ap(LocatorApp* app, const LocAp* ap) {
    memcpy(app->sel_bssid, ap->bssid, LOC_MAC_LEN);
    app->sel_flags = ap->flags;
    snprintf(app->sel_ssid, sizeof(app->sel_ssid), "%s", ap->ssid);
    app->list_kind = LocListStas;
    app->sta_sel = 0;
    app->sta_pin_valid = false;
    app->scan_active = false;
    app->work = LocWorkListen;
    app->banner[0] = '\0';
    app->last_poll_tick = 0;

    if(app->linked) {
        uint8_t cmd[10];
        uint16_t n = wire_cmd_slst(cmd, app->sel_bssid);
        LocXfer r = loc_request(app, cmd, n);
        if(!r.clocked) app->linked = false;
    }
    loc_list_publish(app);
    loc_switch(app, LocViewList);
}

static void loc_stop_listen(LocatorApp* app) {
    if(app->linked) {
        uint8_t cmd[4];
        wire_cmd_slnd(cmd);
        (void)loc_request(app, cmd, 4);
    }
    app->work = LocWorkIdle;
}

static void loc_scan_tick(LocatorApp* app) {
    uint32_t now = furi_get_tick();
    if(app->last_poll_tick != 0 && (now - app->last_poll_tick) < furi_ms_to_ticks(LOC_SCAN_MS)) {
        return;
    }
    app->last_poll_tick = now;

    uint8_t cmd[4];
    wire_cmd_stat(cmd);
    LocXfer r = loc_request(app, cmd, 4);
    if(!r.clocked) {
        app->linked = false;
        app->scan_active = false;
        app->work = LocWorkIdle;
        loc_list_publish(app);
        return;
    }

    wire_stat_t st;
    if(!r.is_ack && wire_stat_parse(r.payload, r.length, &st)) {
        app->survey_state = st.state;
        app->chan_done = st.done;
        app->chan_total = st.total;
        app->remote_aps = st.ap_count;
        app->remote_stas = st.sta_count;

        bool changed = (st.rev != app->last_rev) || (st.ap_count != app->ap_count) ||
                       (st.sta_count != app->sta_count);
        if(changed) {
            if(st.ap_count > 0 && !loc_pull_aps(app)) {
                app->linked = false;
                app->scan_active = false;
                app->work = LocWorkIdle;
                loc_list_publish(app);
                return;
            }
            if(st.sta_count > 0 && !loc_pull_stas(app)) {
                app->linked = false;
                app->scan_active = false;
                app->work = LocWorkIdle;
                loc_list_publish(app);
                return;
            }
            app->last_rev = st.rev;
        }

        if(st.state == WIRE_ST_DONE || st.state == WIRE_ST_CANCEL) {
            app->scan_active = false;
            app->work = LocWorkIdle;
        }
    }
    loc_list_publish(app);
}

static void loc_listen_tick(LocatorApp* app) {
    uint32_t now = furi_get_tick();
    if(app->last_poll_tick != 0 && (now - app->last_poll_tick) < furi_ms_to_ticks(LOC_LISTEN_MS)) {
        return;
    }
    app->last_poll_tick = now;

    if(!loc_pull_stas(app)) {
        app->linked = false;
        app->work = LocWorkIdle;
    }
    loc_list_publish(app);
}

static void loc_alias_done(void* ctx) {
    LocatorApp* app = ctx;
    loc_alias_set(app, app->info_mac, app->alias_buf);
    app->info_sel = 0;
    loc_switch(app, LocViewInfo);
    view_commit_model(app->info_view, true);
}

static void loc_open_info(
    LocatorApp* app,
    const uint8_t mac[LOC_MAC_LEN],
    uint8_t band_flags,
    bool has_signal,
    int8_t rssi,
    uint8_t channel,
    const char* sub,
    const char* fallback,
    LocViewId ret) {
    memcpy(app->info_mac, mac, LOC_MAC_LEN);
    app->info_band_flags = band_flags;
    app->info_has_signal = has_signal;
    app->info_rssi = rssi;
    app->info_channel = channel;
    snprintf(app->info_sub, sizeof(app->info_sub), "%s", sub != NULL ? sub : "");
    snprintf(app->info_fallback, sizeof(app->info_fallback), "%s", fallback != NULL ? fallback : "");
    app->info_sel = 0;
    app->info_return = ret;
    loc_switch(app, LocViewInfo);
    view_commit_model(app->info_view, true);
}

static void loc_pass_done(void* ctx) {
    LocatorApp* app = ctx;
    app->work = LocWorkJoin;
    app->join_step = 0;
    app->join_state = WIRE_JOIN_WAIT;
    app->scan_active = false;
    app->last_poll_tick = 0;
    app->list_kind = LocListArp;
    app->arp_n = 0;
    app->arp_sel = 0;
    app->arp_done = 0;
    app->arp_total = 0;
    app->arp_found = 0;
    snprintf(app->banner, sizeof(app->banner), "Подключение...");
    loc_switch(app, LocViewList);
    loc_list_publish(app);
}

static void loc_join_arp_tick(LocatorApp* app) {
    uint32_t now = furi_get_tick();
    if(app->last_poll_tick != 0 && (now - app->last_poll_tick) < furi_ms_to_ticks(150)) {
        return;
    }
    app->last_poll_tick = now;

    uint8_t cmd[72];
    if(app->work == LocWorkJoin) {
        if(app->join_step == 0) {
            uint16_t n = wire_cmd_text(
                cmd, "WSID", (const uint8_t*)app->sel_ssid, (uint8_t)strlen(app->sel_ssid));
            if(!loc_request(app, cmd, n).clocked) goto link_err;

            uint8_t pn = 0;
            while(app->pass_buf[pn] != 0 && pn < 63) pn++;
            n = wire_cmd_text(cmd, "WPSW", (const uint8_t*)app->pass_buf, pn);
            memset(app->pass_buf, 0, sizeof(app->pass_buf));
            if(!loc_request(app, cmd, n).clocked) goto link_err;

            memcpy(cmd, "WCON", 4);
            if(!loc_request(app, cmd, 4).clocked) goto link_err;
            app->join_step = 1;
            return;
        }
        memcpy(cmd, "WSTA", 4);
        LocXfer r = loc_request(app, cmd, 4);
        if(!r.clocked) goto link_err;
        uint8_t state = 0;
        if(!r.is_ack && wire_join_parse(r.payload, r.length, &state)) {
            app->join_state = state;
            if(state == WIRE_JOIN_OK) {
                app->banner[0] = '\0';
                app->work = LocWorkArp;
                wire_cmd_arpw(cmd);
                (void)loc_request(app, cmd, 4);
            } else if(state == WIRE_JOIN_AUTH) {
                snprintf(app->banner, sizeof(app->banner), "Неверный пароль");
                app->work = LocWorkIdle;
            } else if(state == WIRE_JOIN_NOAP) {
                snprintf(app->banner, sizeof(app->banner), "Сеть не найдена");
                app->work = LocWorkIdle;
            } else if(state == WIRE_JOIN_FAIL) {
                snprintf(app->banner, sizeof(app->banner), "Ошибка подключения");
                app->work = LocWorkIdle;
            }
        }
        loc_list_publish(app);
        return;
    }

    if(app->work == LocWorkArp) {
        wire_cmd_arps(cmd);
        LocXfer r = loc_request(app, cmd, 4);
        if(!r.clocked) goto link_err;
        uint8_t st = 0;
        uint16_t done = 0, total = 0, found = 0;
        if(!r.is_ack && wire_arp_parse(r.payload, r.length, &st, &done, &total, &found)) {
            app->arp_done = done;
            app->arp_total = total;
            app->arp_found = found;
            if(found > app->arp_n) {
                if(!loc_pull_arp(app)) goto link_err;
            }
            if(st == 2 && app->arp_n >= found) {
                app->work = LocWorkIdle;
            }
        }
        loc_list_publish(app);
    }
    return;

link_err:
    app->linked = false;
    app->work = LocWorkIdle;
    snprintf(app->banner, sizeof(app->banner), "Нет связи с C5");
    loc_list_publish(app);
}

/* --- Реальный радар RSSI --- */

static void loc_track_hist_push(LocatorApp* app, int8_t rssi) {
    if(app->rssi_hist_n < LOC_HIST_LEN) {
        app->rssi_hist[app->rssi_hist_n++] = rssi;
    } else {
        memmove(app->rssi_hist, app->rssi_hist + 1, LOC_HIST_LEN - 1u);
        app->rssi_hist[LOC_HIST_LEN - 1u] = rssi;
    }
}

static void loc_track_stop(LocatorApp* app) {
    bool was = app->tracking || app->trac_sent;
    app->tracking = false;
    app->beep_armed = false;
    if(app->trac_sent) {
        static const uint8_t tras[] = {'T', 'R', 'A', 'S'};
        (void)loc_request(app, tras, sizeof(tras));
    }
    app->trac_sent = false;
    if(was) loc_silence(app);
}

static void loc_apply_rssi_reply(LocatorApp* app, const LocXfer* r) {
    if(!r->clocked || !r->spi_ok || r->is_ack || r->payload == NULL || r->length < WIRE_RSSI_LEN) {
        return;
    }
    if(memcmp(r->payload, "RSSI", 4) != 0) return;
    /* Строгая проверка MAC: игнорируем любые чужие/устаревшие кадры. */
    if(memcmp(r->payload + WIRE_RSSI_MAC, app->target, LOC_MAC_LEN) != 0) return;

    app->trk.channel = r->payload[WIRE_RSSI_CHAN];
    app->trk.flags = r->payload[WIRE_RSSI_FLAGS];
    wire_track_note(
        &app->trk, true, (int8_t)r->payload[WIRE_RSSI_DBM], r->payload[WIRE_RSSI_AGE], app->speed);
    if(app->trk.valid && !app->trk.lost) {
        loc_track_hist_push(app, app->trk.rssi);
    }
}

static void loc_track_tick(LocatorApp* app) {
    uint32_t now = furi_get_tick();
    uint32_t period = furi_ms_to_ticks(LOC_TRACK_MS);
    if(app->last_track_tick == 0 || (now - app->last_track_tick) >= period) {
        app->last_track_tick = now;
        if(!app->linked || !app->has_target) {
            app->trk.valid = false;
        } else if(!app->trac_sent) {
            uint8_t cmd[10];
            memcpy(cmd, "TRAC", 4);
            memcpy(cmd + 4, app->target, LOC_MAC_LEN);
            LocXfer r = loc_request(app, cmd, sizeof(cmd));
            if(r.clocked) {
                app->trac_sent = true;
                loc_apply_rssi_reply(app, &r);
            }
        } else {
            LocXfer r = loc_xfer_ms(app, NULL, 0, true, LOC_TRACK_MS);
            loc_apply_rssi_reply(app, &r);
        }
        loc_track_publish(app);
    }

    if(!app->trk.valid || app->trk.lost) return;
    if(!app->sound && !app->vibration) return;

    int32_t beep_ms = loc_map(app->trk.rssi, LOC_RSSI_FAR, LOC_RSSI_NEAR, LOC_BEEP_FAR, LOC_BEEP_NEAR);
    if(app->speed == WIRE_SPEED_FAST) beep_ms = beep_ms * 8 / 10;
    else if(app->speed == WIRE_SPEED_QUAL) beep_ms = beep_ms * 11 / 10;
    if(beep_ms < 55) beep_ms = 55;

    int32_t vibe_ms = loc_map(app->trk.rssi, LOC_RSSI_FAR, LOC_RSSI_NEAR, LOC_VIBE_FAR, LOC_VIBE_NEAR);
    float freq = (float)loc_map(app->trk.rssi, LOC_RSSI_FAR, LOC_RSSI_NEAR, 660, 1480);

    uint32_t interval = furi_ms_to_ticks((uint32_t)beep_ms);
    if(app->beep_armed && (now - app->last_beep_tick) < interval) return;
    app->beep_armed = true;
    app->last_beep_tick = furi_get_tick();
    loc_pulse(app, app->sound, app->vibration, freq, (uint32_t)vibe_ms);
}

static void loc_tick(void* ctx) {
    LocatorApp* app = ctx;
    if(app->view == LocViewMenu && !app->linked && app->booting_c5) {
        uint32_t now = furi_get_tick();
        if((now - app->last_ping_tick) >= furi_ms_to_ticks(200)) {
            app->last_ping_tick = now;
            if(furi_hal_gpio_read(&gpio_ext_pb2)) {
                app->linked = loc_ping(app);
                if(app->linked) {
                    app->booting_c5 = false;
                    view_commit_model(app->menu_view, true);
                    return;
                }
            }
            app->boot_retries++;
            if(app->boot_retries >= 18u) {
                app->linked = loc_ping(app);
                app->booting_c5 = false;
                view_commit_model(app->menu_view, true);
            }
        }
        return;
    }
    if(app->view == LocViewTrack && app->tracking) {
        loc_track_tick(app);
    } else if(app->view == LocViewList && app->work == LocWorkListen) {
        loc_listen_tick(app);
    } else if(app->view == LocViewList && (app->work == LocWorkJoin || app->work == LocWorkArp)) {
        loc_join_arp_tick(app);
    } else if(app->view == LocViewList && app->scan_active) {
        loc_scan_tick(app);
    }
}

/* --- Отрисовка графики и экранов --- */

static void draw_header(Canvas* canvas, const char* left, const char* right) {
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_box(canvas, 0, 0, 128, 12);
    canvas_set_color(canvas, ColorWhite);
    canvas_set_custom_u8g2_font(canvas, u8g2_font_haxrcorp4089_t_cyrillic);
    if(left != NULL) canvas_draw_str(canvas, 2, 9, left);
    if(right != NULL) canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, right);
    canvas_set_color(canvas, ColorBlack);
}

static void draw_bars(Canvas* canvas, int x, int y_bottom, int8_t rssi) {
    uint8_t bars = 1;
    if(rssi >= -55) bars = 4;
    else if(rssi >= -68) bars = 3;
    else if(rssi >= -80) bars = 2;
    else if(rssi <= -95) bars = 0;

    for(uint8_t b = 0; b < 4; b++) {
        int h = 2 + (int)b * 2;
        int bx = x + (int)b * 3;
        if(b < bars) {
            canvas_draw_box(canvas, bx, y_bottom - h, 2, h);
        } else {
            canvas_draw_box(canvas, bx, y_bottom - 1, 2, 1);
        }
    }
}

static void draw_menu_icon(Canvas* canvas, uint8_t idx, int x, int y) {
    if(idx == 0) {
        canvas_draw_circle(canvas, x + 3, y + 3, 3);
        canvas_draw_dot(canvas, x + 3, y + 3);
        canvas_draw_line(canvas, x + 3, y + 3, x + 6, y + 1);
    } else if(idx == 1) {
        canvas_draw_box(canvas, x, y + 4, 7, 3);
        canvas_draw_line(canvas, x + 1, y + 4, x + 1, y + 1);
        canvas_draw_line(canvas, x + 5, y + 4, x + 5, y + 0);
        canvas_draw_dot(canvas, x + 3, y + 1);
    } else {
        canvas_draw_line(canvas, x, y + 1, x + 6, y + 1);
        canvas_draw_box(canvas, x + 4, y, 2, 3);
        canvas_draw_line(canvas, x, y + 5, x + 6, y + 5);
        canvas_draw_box(canvas, x + 1, y + 4, 2, 3);
    }
}

static const char* k_menu_titles[3] = {
    "Поиск устройств в сети",
    "Поиск роутеров",
    "Настройки",
};

static void loc_draw_menu(Canvas* canvas, void* model) {
    LocatorApp* app = *(LocatorApp**)model;
    canvas_clear(canvas);

    const char* status = app->linked ? "C5 OK" : (app->booting_c5 ? "Запуск..." : "Нет C5");
    draw_header(canvas, "Wi-Fi Локатор", status);

    canvas_set_custom_u8g2_font(canvas, u8g2_font_haxrcorp4089_t_cyrillic);
    for(uint8_t i = 0; i < 3; i++) {
        int y_box = 15 + (int)i * 13;
        bool sel = (i == app->menu_sel);
        if(sel) {
            canvas_set_color(canvas, ColorBlack);
            canvas_draw_rbox(canvas, 2, y_box, 124, 12, 2);
            canvas_set_color(canvas, ColorWhite);
        } else {
            canvas_set_color(canvas, ColorBlack);
        }
        draw_menu_icon(canvas, i, 6, y_box + 2);
        canvas_draw_str(canvas, 16, y_box + 9, k_menu_titles[i]);
        canvas_set_color(canvas, ColorBlack);
    }

    canvas_draw_line(canvas, 0, 54, 127, 54);
    canvas_draw_str(canvas, 3, 63, "OK - выбрать");
    canvas_draw_str_aligned(
        canvas, 125, 63, AlignRight, AlignBottom, loc_band_cfg_ru(app->default_band));
}

static void loc_draw_list(Canvas* canvas, void* model_ptr) {
    const LocListModel* m = model_ptr;
    canvas_clear(canvas);

    draw_header(canvas, m->header_left, m->header_right);

    if(m->scanning) {
        if(m->prog_total > 0) {
            uint8_t w = (uint8_t)((uint32_t)m->prog_done * 128u / m->prog_total);
            if(w > 128) w = 128;
            if(w < 6) w = 6;
            canvas_draw_box(canvas, 0, 12, w, 2);
        } else {
            canvas_draw_line(canvas, 0, 12, 127, 12);
        }
    }

    canvas_set_custom_u8g2_font(canvas, u8g2_font_haxrcorp4089_t_cyrillic);

    if(m->count == 0) {
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, m->empty_msg);
        canvas_draw_line(canvas, 0, 54, 127, 54);
        canvas_draw_str_aligned(
            canvas,
            64,
            63,
            AlignCenter,
            AlignBottom,
            m->footer[0] != '\0' ? m->footer : "Back - назад");
        return;
    }

    const uint8_t vis = 3u;
    uint8_t first = 0;
    if(m->count > vis && m->selected >= vis) {
        first = (uint8_t)(m->selected - (vis - 1u));
        if((uint16_t)first + vis > m->count) first = (uint8_t)(m->count - vis);
    }

    for(uint8_t row = 0; row < vis; row++) {
        uint8_t idx = (uint8_t)(first + row);
        if(idx >= m->count) break;
        int y_box = 15 + (int)row * 13;
        bool sel = (idx == m->selected);
        if(sel) {
            canvas_set_color(canvas, ColorBlack);
            canvas_draw_rbox(canvas, 1, y_box, 123, 12, 2);
            canvas_set_color(canvas, ColorWhite);
        } else {
            canvas_set_color(canvas, ColorBlack);
        }

        if(m->signal_bar) {
            draw_bars(canvas, 3, y_box + 10, m->level[idx]);
            canvas_draw_str(canvas, 16, y_box + 9, m->band_tag[idx]);
            canvas_draw_str(canvas, 32, y_box + 9, m->main_text[idx]);
        } else {
            canvas_draw_str(canvas, 4, y_box + 9, m->main_text[idx]);
        }
        if(m->right_tag[idx][0] != '\0') {
            canvas_draw_str_aligned(
                canvas, 122, y_box + 9, AlignRight, AlignBottom, m->right_tag[idx]);
        }
        canvas_set_color(canvas, ColorBlack);
    }

    if(m->count > vis) {
        int track_h = 37;
        int thumb_h = (int)vis * track_h / (int)m->count;
        if(thumb_h < 5) thumb_h = 5;
        int thumb_y = 15 + (int)m->selected * (track_h - thumb_h) / (int)(m->count - 1u);
        canvas_draw_line(canvas, 126, 15, 126, 52);
        canvas_draw_box(canvas, 125, thumb_y, 3, thumb_h);
    }

    canvas_draw_line(canvas, 0, 54, 127, 54);
    canvas_draw_str(canvas, 2, 63, m->footer);
}

static void loc_draw_info(Canvas* canvas, void* model) {
    LocatorApp* app = *(LocatorApp**)model;
    canvas_clear(canvas);

    const char* alias = loc_alias_find(app, app->info_mac);
    const char* hdr_left = alias != NULL ? alias : "Устройство";
    const char* hdr_right = "Память";
    if(app->info_band_flags == 3u) hdr_right = "2+5";
    else if(app->info_band_flags == 2u) hdr_right = "5 ГГц";
    else if(app->info_band_flags == 1u) hdr_right = "2.4";
    draw_header(canvas, hdr_left, hdr_right);

    canvas_set_custom_u8g2_font(canvas, u8g2_font_haxrcorp4089_t_cyrillic);

    char mac[18];
    loc_fmt_mac(mac, sizeof(mac), app->info_mac);
    canvas_draw_str(canvas, 2, 20, "MAC");
    canvas_draw_str_aligned(canvas, 126, 20, AlignRight, AlignBottom, mac);

    char info2[44];
    if(app->info_has_signal) {
        snprintf(info2, sizeof(info2), "Сигнал: %d дБ", (int)app->info_rssi);
    } else if(app->info_sub[0] != '\0') {
        snprintf(info2, sizeof(info2), "%s", app->info_sub);
    } else {
        snprintf(info2, sizeof(info2), alias != NULL ? "Сохранено в памяти" : "Без имени");
    }
    canvas_draw_str(canvas, 2, 29, info2);
    if(app->info_channel > 0) {
        char ch_buf[16];
        snprintf(ch_buf, sizeof(ch_buf), "Кан. %u", (unsigned)app->info_channel);
        canvas_draw_str_aligned(canvas, 126, 29, AlignRight, AlignBottom, ch_buf);
    }

    canvas_draw_line(canvas, 0, 31, 127, 31);

    const char* actions[3];
    actions[0] = "Искать по сигналу";
    actions[1] = alias != NULL ? "Переименовать" : "Дать название";
    actions[2] = "Удалить из памяти";
    uint8_t n_act = alias != NULL ? 3u : 2u;

    for(uint8_t i = 0; i < n_act; i++) {
        int y_box = 33 + (int)i * 10;
        bool sel = (i == app->info_sel);
        if(sel) {
            canvas_set_color(canvas, ColorBlack);
            canvas_draw_rbox(canvas, 2, y_box, 124, 10, 2);
            canvas_set_color(canvas, ColorWhite);
        } else {
            canvas_set_color(canvas, ColorBlack);
        }
        canvas_draw_str(canvas, 5, y_box + 8, actions[i]);
        canvas_set_color(canvas, ColorBlack);
    }

    if(n_act == 2u) {
        canvas_draw_line(canvas, 0, 54, 127, 54);
        canvas_draw_str(canvas, 3, 63, "OK - выбрать");
        canvas_draw_str_aligned(canvas, 125, 63, AlignRight, AlignBottom, "Back - назад");
    }
}

static const char* loc_prox_label(int8_t rssi) {
    if(rssi >= -48) return "Рядом!";
    if(rssi >= -62) return "Близко";
    if(rssi >= -76) return "Средне";
    return "Далеко";
}

static void loc_draw_track(Canvas* canvas, void* model_ptr) {
    const LocTrackModel* m = model_ptr;
    canvas_clear(canvas);

    const char* band_txt = "Поиск";
    if(m->channel > 0) {
        if((m->flags & (WIRE_TRK_F_24 | WIRE_TRK_F_5)) == (WIRE_TRK_F_24 | WIRE_TRK_F_5)) {
            band_txt = "2+5";
        } else if(m->channel > 14) {
            band_txt = "5 ГГц";
        } else {
            band_txt = "2.4";
        }
    }
    draw_header(canvas, m->title, band_txt);

    canvas_set_custom_u8g2_font(canvas, u8g2_font_haxrcorp4089_t_cyrillic);

    if(m->no_link) {
        canvas_draw_str_aligned(canvas, 64, 34, AlignCenter, AlignCenter, "Нет связи с C5");
        canvas_draw_line(canvas, 0, 54, 127, 54);
        canvas_draw_str_aligned(canvas, 64, 63, AlignCenter, AlignBottom, "Back - назад");
        return;
    }

    canvas_draw_rframe(canvas, 2, 14, 124, 8, 2);
    if(m->valid && !m->lost) {
        int32_t fill = loc_map(m->rssi, LOC_RSSI_FAR, LOC_RSSI_NEAR, 2, 120);
        canvas_draw_box(canvas, 4, 16, (size_t)fill, 4);
    }
    canvas_draw_line(canvas, 33, 14, 33, 15);
    canvas_draw_line(canvas, 64, 14, 64, 15);
    canvas_draw_line(canvas, 95, 14, 95, 15);

    if(m->lost) {
        canvas_draw_rframe(canvas, 14, 26, 100, 24, 3);
        canvas_draw_str_aligned(canvas, 64, 35, AlignCenter, AlignCenter, "Нет сигнала");
        char silent[24];
        snprintf(silent, sizeof(silent), "Тишина %u с", (unsigned)(m->age_ds / 10u));
        canvas_draw_str_aligned(canvas, 64, 46, AlignCenter, AlignCenter, silent);
    } else if(!m->valid) {
        canvas_draw_str_aligned(canvas, 64, 38, AlignCenter, AlignCenter, "Ожидание сигнала...");
    } else {
        int val = m->rssi < 0 ? -m->rssi : m->rssi;
        char digits[8];
        snprintf(digits, sizeof(digits), "%d", val);
        int x = 3;
        if(m->rssi < 0) {
            canvas_draw_box(canvas, x, 34, 7, 2);
            x += 9;
        }
        canvas_set_font(canvas, FontBigNumbers);
        canvas_draw_str(canvas, x, 42, digits);
        uint16_t dw = canvas_string_width(canvas, digits);
        canvas_set_custom_u8g2_font(canvas, u8g2_font_haxrcorp4089_t_cyrillic);
        canvas_draw_str(canvas, x + (int)dw + 2, 42, "дБ");
        canvas_draw_str(canvas, 4, 52, loc_prox_label(m->rssi));

        canvas_draw_frame(canvas, 74, 24, 52, 28);
        if(m->hist_n > 0) {
            for(uint8_t i = 0; i < m->hist_n && i < LOC_HIST_LEN; i++) {
                int32_t h = loc_map(m->hist[i], LOC_RSSI_FAR, LOC_RSSI_NEAR, 2, 24);
                int bx = 76 + (int)i * 2;
                canvas_draw_box(canvas, bx, 50 - h, 2, h);
            }
        }
    }

    canvas_draw_line(canvas, 0, 54, 127, 54);
    canvas_draw_str(canvas, 2, 63, m->sound ? "Звук: Вкл" : "Звук: Выкл");
    canvas_draw_str_aligned(canvas, 126, 63, AlignRight, AlignBottom, "OK звук  Back");
}

static void loc_draw_settings(Canvas* canvas, void* model) {
    LocatorApp* app = *(LocatorApp**)model;
    canvas_clear(canvas);

    draw_header(canvas, "Настройки", NULL);
    canvas_set_custom_u8g2_font(canvas, u8g2_font_haxrcorp4089_t_cyrillic);

    char alias_cnt[12];
    snprintf(alias_cnt, sizeof(alias_cnt), "%u", (unsigned)app->alias_count);

    const char* labels[5] = {"Скорость", "Диапазон", "Звук", "Вибро", "Память MAC"};
    const char* values[5] = {
        loc_speed_ru(app->speed),
        loc_band_cfg_ru(app->default_band),
        app->buzzer ? "Вкл" : "Выкл",
        app->vibration ? "Вкл" : "Выкл",
        alias_cnt,
    };

    const uint8_t total = 5u;
    const uint8_t vis = 4u;
    uint8_t first = 0;
    if(app->set_row >= vis) {
        first = (uint8_t)(app->set_row - (vis - 1u));
    }

    for(uint8_t row = 0; row < vis; row++) {
        uint8_t i = (uint8_t)(first + row);
        if(i >= total) break;
        int y_box = 14 + (int)row * 10;
        bool sel = (i == app->set_row);
        if(sel) {
            canvas_set_color(canvas, ColorBlack);
            canvas_draw_rbox(canvas, 2, y_box, 121, 10, 2);
            canvas_set_color(canvas, ColorWhite);
        } else {
            canvas_set_color(canvas, ColorBlack);
        }
        canvas_draw_str(canvas, 5, y_box + 8, labels[i]);
        char vbuf[28];
        if(i == 4u) {
            snprintf(vbuf, sizeof(vbuf), sel ? "%s >" : "%s", values[i]);
        } else if(sel) {
            snprintf(vbuf, sizeof(vbuf), "< %s >", values[i]);
        } else {
            snprintf(vbuf, sizeof(vbuf), "%s", values[i]);
        }
        canvas_draw_str_aligned(canvas, 120, y_box + 8, AlignRight, AlignBottom, vbuf);
        canvas_set_color(canvas, ColorBlack);
    }

    int track_h = 39;
    int thumb_h = (int)vis * track_h / (int)total;
    int thumb_y = 14 + (int)app->set_row * (track_h - thumb_h) / (int)(total - 1u);
    canvas_draw_line(canvas, 126, 14, 126, 53);
    canvas_draw_box(canvas, 125, thumb_y, 3, thumb_h);

    canvas_draw_line(canvas, 0, 55, 127, 55);
    canvas_draw_str(canvas, 3, 63, app->set_row == 4u ? "OK - открыть" : "< > изменить");
    canvas_draw_str_aligned(canvas, 125, 63, AlignRight, AlignBottom, "Back - назад");
}

/* --- Обработка кнопок --- */

static bool loc_input_menu(InputEvent* event, void* ctx) {
    LocatorApp* app = ctx;
    if(event->type != InputTypeShort && event->type != InputTypeRepeat) return false;
    if(event->key == InputKeyBack) return false;
    if(event->key == InputKeyUp) {
        app->menu_sel = app->menu_sel == 0 ? 2u : (uint8_t)(app->menu_sel - 1u);
    } else if(event->key == InputKeyDown) {
        app->menu_sel = (uint8_t)((app->menu_sel + 1u) % 3u);
    } else if(event->key == InputKeyOk && event->type == InputTypeShort) {
        app->band_filter = app->default_band;
        if(app->menu_sel == 0) {
            app->mode = LocModeDevices;
            loc_start_survey(app, true);
        } else if(app->menu_sel == 1) {
            app->mode = LocModeRouters;
            loc_start_survey(app, true);
        } else {
            loc_switch(app, LocViewSettings);
        }
    } else {
        return false;
    }
    view_commit_model(app->menu_view, true);
    return true;
}

static bool loc_input_list(InputEvent* event, void* ctx) {
    LocatorApp* app = ctx;
    if(event->type != InputTypeShort && event->type != InputTypeRepeat &&
       event->type != InputTypeLong) {
        return false;
    }

    if(event->key == InputKeyBack) {
        if(event->type == InputTypeLong) {
            if(app->scan_active) loc_cancel_survey(app);
            if(app->work == LocWorkListen) loc_stop_listen(app);
            return false;
        }
        if(event->type != InputTypeShort) return false;
        if(app->list_kind == LocListAliases) {
            loc_switch(app, LocViewSettings);
            view_commit_model(app->set_view, true);
            return true;
        }
        if(app->list_kind == LocListStas || app->list_kind == LocListArp) {
            if(app->work == LocWorkListen) loc_stop_listen(app);
            app->work = LocWorkIdle;
            app->list_kind = LocListAps;
            app->banner[0] = '\0';
            loc_list_publish(app);
            return true;
        }
        if(app->scan_active) loc_cancel_survey(app);
        loc_switch(app, LocViewMenu);
        return true;
    }

    if(event->type == InputTypeShort && app->list_kind != LocListArp &&
       app->list_kind != LocListAliases &&
       (event->key == InputKeyLeft || event->key == InputKeyRight)) {
        if(event->key == InputKeyRight) {
            app->band_filter = (uint8_t)((app->band_filter + 1u) % 3u);
        } else {
            app->band_filter = app->band_filter == 0 ? 2u : (uint8_t)(app->band_filter - 1u);
        }
        if(app->list_kind == LocListStas) {
            app->sta_sel = 0;
            app->sta_pin_valid = false;
            loc_list_publish(app);
        } else {
            app->ap_sel = 0;
            app->ap_pin_valid = false;
            uint8_t need = (app->band_filter == 1) ? 0x01u : (app->band_filter == 2 ? 0x02u : 0x03u);
            if(app->linked && (app->scanned_bands & need) != need) {
                loc_start_survey(app, false);
            } else {
                loc_list_publish(app);
            }
        }
        return true;
    }

    uint8_t count = app->list_kind == LocListAliases ? app->alias_count :
                    (app->list_kind == LocListArp ? app->arp_n : app->shown);
    uint8_t* sel = app->list_kind == LocListAliases ? &app->alias_sel :
                   (app->list_kind == LocListArp ? &app->arp_sel :
                    (app->list_kind == LocListStas ? &app->sta_sel : &app->ap_sel));

    if((event->type == InputTypeShort || event->type == InputTypeRepeat) &&
       (event->key == InputKeyUp || event->key == InputKeyDown)) {
        if(count == 0) return true;
        *sel = wire_list_step(*sel, count, event->key == InputKeyUp ? -1 : 1);
        loc_pin_current(app);
        loc_list_publish(app);
        return true;
    }

    if(event->key == InputKeyOk && event->type == InputTypeLong) {
        if(app->list_kind == LocListAps) {
            if(app->mode == LocModeDevices && app->shown > 0) {
                const LocAp* ap = &app->aps[app->order[app->ap_sel]];
                if(ap->ssid[0] == '\0') return true;
                if(app->scan_active) loc_cancel_survey(app);
                memcpy(app->sel_bssid, ap->bssid, LOC_MAC_LEN);
                app->sel_flags = ap->flags;
                snprintf(app->sel_ssid, sizeof(app->sel_ssid), "%s", ap->ssid);
                app->pass_buf[0] = '\0';
                app->text_kind = LocTextWifiPass;
                text_input_reset(app->text_in);
                text_input_set_header_text(app->text_in, "Wi-Fi Password");
                text_input_set_minimum_length(app->text_in, 0);
                text_input_set_result_callback(
                    app->text_in, loc_pass_done, app, app->pass_buf, sizeof(app->pass_buf), true);
                loc_switch(app, LocViewPass);
                return true;
            }
            if(app->mode == LocModeRouters) {
                loc_start_survey(app, true);
                return true;
            }
        }
        return true;
    }

    if(event->key == InputKeyOk && event->type == InputTypeShort) {
        if(app->list_kind == LocListAliases) {
            if(app->alias_count == 0) return true;
            uint8_t i = app->alias_sel < app->alias_count ? app->alias_sel : 0;
            loc_open_info(
                app, app->aliases[i].mac, 0, false, 0, 0, NULL, NULL, LocViewList);
            return true;
        }
        if(app->list_kind == LocListArp) {
            if(app->arp_n == 0) return true;
            uint8_t i = app->arp_sel < app->arp_n ? app->arp_sel : 0;
            char ip[20];
            snprintf(
                ip,
                sizeof(ip),
                "%u.%u.%u.%u",
                app->arp[i].ip[0],
                app->arp[i].ip[1],
                app->arp[i].ip[2],
                app->arp[i].ip[3]);
            char sub[28];
            snprintf(sub, sizeof(sub), "IP: %s", ip);
            loc_open_info(app, app->arp[i].mac, 0, false, 0, 0, sub, ip, LocViewList);
            return true;
        }
        if(count == 0) return true;
        if(app->list_kind == LocListStas) {
            const LocSta* sta = &app->stas[app->order[app->sta_sel]];
            uint8_t bf = 0;
            if((sta->flags & WIRE_STA_F_24) != 0) bf |= 1u;
            if((sta->flags & WIRE_STA_F_5) != 0) bf |= 2u;
            if(bf == 0) bf = sta->channel > 14 ? 2u : 1u;
            loc_open_info(
                app, sta->mac, bf, true, sta->rssi, sta->channel, NULL, NULL, LocViewList);
            return true;
        }
        const LocAp* ap = &app->aps[app->order[app->ap_sel]];
        if(app->mode == LocModeDevices) {
            loc_start_listen_ap(app, ap);
        } else {
            uint8_t bf = ((ap->flags & WIRE_AP_F_DUAL) != 0) ? 3u : (ap->channel > 14 ? 2u : 1u);
            loc_open_info(
                app,
                ap->bssid,
                bf,
                true,
                ap->rssi,
                ap->channel,
                NULL,
                ap->ssid[0] != '\0' ? ap->ssid : NULL,
                LocViewList);
        }
        return true;
    }
    return false;
}

static bool loc_input_info(InputEvent* event, void* ctx) {
    LocatorApp* app = ctx;
    if(event->type != InputTypeShort && event->type != InputTypeRepeat &&
       event->type != InputTypeLong) {
        return false;
    }

    if(event->key == InputKeyBack) {
        if(event->type == InputTypeLong) {
            if(app->scan_active) loc_cancel_survey(app);
            if(app->work == LocWorkListen) loc_stop_listen(app);
            return false;
        }
        if(event->type != InputTypeShort) return false;
        loc_switch(app, app->info_return);
        return true;
    }

    const char* alias = loc_alias_find(app, app->info_mac);
    uint8_t n_act = alias != NULL ? 3u : 2u;
    if(app->info_sel >= n_act) app->info_sel = 0;

    if((event->type == InputTypeShort || event->type == InputTypeRepeat) &&
       (event->key == InputKeyUp || event->key == InputKeyDown)) {
        app->info_sel = wire_list_step(app->info_sel, n_act, event->key == InputKeyUp ? -1 : 1);
        view_commit_model(app->info_view, true);
        return true;
    }

    if(event->key == InputKeyOk && event->type == InputTypeShort) {
        if(app->info_sel == 0) {
            if(!app->linked) {
                app->linked = loc_ping(app);
                if(app->linked) app->booting_c5 = false;
            }
            memcpy(app->target, app->info_mac, LOC_MAC_LEN);
            if(alias != NULL) {
                snprintf(app->target_label, sizeof(app->target_label), "%s", alias);
            } else if(app->info_fallback[0] != '\0') {
                snprintf(app->target_label, sizeof(app->target_label), "%s", app->info_fallback);
            } else {
                loc_fmt_mac(app->target_label, sizeof(app->target_label), app->info_mac);
            }
            app->has_target = true;
            app->track_return = LocViewInfo;
            loc_switch(app, LocViewTrack);
            return true;
        }
        if(app->info_sel == 1) {
            app->text_kind = LocTextAlias;
            bool had = (alias != NULL);
            if(had) {
                snprintf(app->alias_buf, sizeof(app->alias_buf), "%s", alias);
            } else {
                app->alias_buf[0] = '\0';
            }
            text_input_reset(app->text_in);
            text_input_set_header_text(app->text_in, had ? "Rename device" : "Device name");
            text_input_set_minimum_length(app->text_in, 1);
            text_input_set_result_callback(
                app->text_in,
                loc_alias_done,
                app,
                app->alias_buf,
                sizeof(app->alias_buf),
                !had);
            loc_switch(app, LocViewPass);
            return true;
        }
        if(app->info_sel == 2 && alias != NULL) {
            loc_alias_del(app, app->info_mac);
            app->info_sel = 0;
            view_commit_model(app->info_view, true);
            return true;
        }
    }
    return false;
}

static bool loc_input_track(InputEvent* event, void* ctx) {
    LocatorApp* app = ctx;
    if(event->key == InputKeyBack &&
       (event->type == InputTypeShort || event->type == InputTypeLong)) {
        if(event->type == InputTypeLong) {
            loc_track_stop(app);
            return false;
        }
        loc_switch(app, app->track_return);
        return true;
    }
    if(event->key == InputKeyOk && event->type == InputTypeShort) {
        app->sound = !app->sound;
        loc_track_publish(app);
        return true;
    }
    return false;
}

static void loc_settings_apply(LocatorApp* app, int dir) {
    if(app->set_row == 0) {
        int next = (int)app->speed + dir;
        if(next < 0) next = 2;
        if(next > 2) next = 0;
        app->speed = (uint8_t)next;
        if(app->linked) {
            uint8_t cmd[5];
            uint16_t n = wire_cmd_rate(cmd, app->speed);
            (void)loc_request(app, cmd, n);
        }
    } else if(app->set_row == 1) {
        int next = (int)app->default_band + dir;
        if(next < 0) next = 2;
        if(next > 2) next = 0;
        app->default_band = (uint8_t)next;
    } else if(app->set_row == 2) {
        app->buzzer = !app->buzzer;
    } else {
        app->vibration = !app->vibration;
    }
    loc_cfg_save(app);
}

static bool loc_input_settings(InputEvent* event, void* ctx) {
    LocatorApp* app = ctx;
    if(event->type != InputTypeShort && event->type != InputTypeRepeat) return false;
    if(event->key == InputKeyBack) {
        if(event->type != InputTypeShort) return false;
        loc_switch(app, LocViewMenu);
        return true;
    }
    if(event->key == InputKeyUp) {
        app->set_row = app->set_row == 0 ? 4u : (uint8_t)(app->set_row - 1u);
    } else if(event->key == InputKeyDown) {
        app->set_row = (uint8_t)((app->set_row + 1u) % 5u);
    } else if((event->key == InputKeyOk || event->key == InputKeyRight) &&
              event->type == InputTypeShort) {
        if(app->set_row == 4u) {
            app->list_kind = LocListAliases;
            app->alias_sel = 0;
            loc_list_publish(app);
            loc_switch(app, LocViewList);
            return true;
        }
        loc_settings_apply(app, 1);
    } else if(event->key == InputKeyLeft && event->type == InputTypeShort) {
        if(app->set_row == 4u) return true;
        loc_settings_apply(app, -1);
    } else {
        return false;
    }
    view_commit_model(app->set_view, true);
    return true;
}

static void loc_enter_menu(void* ctx) {
    LocatorApp* app = ctx;
    app->view = LocViewMenu;
    view_commit_model(app->menu_view, true);
}

static void loc_enter_track(void* ctx) {
    LocatorApp* app = ctx;
    app->view = LocViewTrack;
    app->sound = app->buzzer;
    memset(&app->trk, 0, sizeof(app->trk));
    app->rssi_hist_n = 0;
    app->last_track_tick = 0;
    app->beep_armed = false;
    app->trac_sent = false;
    app->tracking = app->linked && app->has_target;
    loc_track_publish(app);
}

static void loc_exit_track(void* ctx) {
    loc_track_stop(ctx);
}

static void loc_enter_list(void* ctx) {
    LocatorApp* app = ctx;
    app->view = LocViewList;
    app->last_poll_tick = 0;
    loc_list_publish(app);
}

static void loc_exit_list(void* ctx) {
    LocatorApp* app = ctx;
    if(app->view != LocViewList && app->view != LocViewTrack && app->view != LocViewInfo &&
       app->view != LocViewPass && app->scan_active) {
        loc_cancel_survey(app);
    }
}

static void loc_enter_info(void* ctx) {
    LocatorApp* app = ctx;
    app->view = LocViewInfo;
    view_commit_model(app->info_view, true);
}

static bool loc_nav(void* ctx) {
    LocatorApp* app = ctx;
    if(app->view == LocViewPass) {
        if(app->text_kind == LocTextAlias) {
            loc_switch(app, LocViewInfo);
            return true;
        }
        app->list_kind = LocListAps;
        loc_switch(app, LocViewList);
        return true;
    }
    return false;
}

static void loc_gpio_init(void) {
    furi_hal_spi_bus_handle_init(&furi_hal_spi_bus_handle_external);
    furi_hal_gpio_init(&gpio_ext_pb2, GpioModeInput, GpioPullDown, GpioSpeedLow);
}

static void loc_gpio_deinit(void) {
    furi_hal_spi_bus_handle_deinit(&furi_hal_spi_bus_handle_external);
    furi_hal_gpio_init(&gpio_ext_pb2, GpioModeAnalog, GpioPullNo, GpioSpeedLow);
}

static LocatorApp* loc_alloc(void) {
    LocatorApp* app = malloc(sizeof(LocatorApp));
    furi_check(app);
    memset(app, 0, sizeof(LocatorApp));
    loc_cfg_load(app);
    loc_alias_load(app);
    app->band_filter = app->default_band;
    app->sound = app->buzzer;
    app->view = LocViewMenu;
    app->track_return = LocViewMenu;

    app->vd = view_dispatcher_alloc();
    app->gui = furi_record_open(RECORD_GUI);
    app->notifications = furi_record_open(RECORD_NOTIFICATION);
    app->power = furi_record_open(RECORD_POWER);
    view_dispatcher_set_event_callback_context(app->vd, app);
    view_dispatcher_set_navigation_event_callback(app->vd, loc_nav);
    view_dispatcher_set_tick_event_callback(app->vd, loc_tick, furi_ms_to_ticks(LOC_TICK_MS));

    app->menu_view = view_alloc();
    view_allocate_model(app->menu_view, ViewModelTypeLockFree, sizeof(LocatorApp*));
    *(LocatorApp**)view_get_model(app->menu_view) = app;
    view_set_context(app->menu_view, app);
    view_set_draw_callback(app->menu_view, loc_draw_menu);
    view_set_input_callback(app->menu_view, loc_input_menu);
    view_set_enter_callback(app->menu_view, loc_enter_menu);
    view_dispatcher_add_view(app->vd, LocViewMenu, app->menu_view);

    app->list_view = view_alloc();
    view_set_context(app->list_view, app);
    view_allocate_model(app->list_view, ViewModelTypeLocking, sizeof(LocListModel));
    view_set_draw_callback(app->list_view, loc_draw_list);
    view_set_input_callback(app->list_view, loc_input_list);
    view_set_enter_callback(app->list_view, loc_enter_list);
    view_set_exit_callback(app->list_view, loc_exit_list);
    view_dispatcher_add_view(app->vd, LocViewList, app->list_view);

    app->info_view = view_alloc();
    view_allocate_model(app->info_view, ViewModelTypeLockFree, sizeof(LocatorApp*));
    *(LocatorApp**)view_get_model(app->info_view) = app;
    view_set_context(app->info_view, app);
    view_set_draw_callback(app->info_view, loc_draw_info);
    view_set_input_callback(app->info_view, loc_input_info);
    view_set_enter_callback(app->info_view, loc_enter_info);
    view_dispatcher_add_view(app->vd, LocViewInfo, app->info_view);

    app->track_view = view_alloc();
    view_set_context(app->track_view, app);
    view_allocate_model(app->track_view, ViewModelTypeLocking, sizeof(LocTrackModel));
    view_set_draw_callback(app->track_view, loc_draw_track);
    view_set_input_callback(app->track_view, loc_input_track);
    view_set_enter_callback(app->track_view, loc_enter_track);
    view_set_exit_callback(app->track_view, loc_exit_track);
    view_dispatcher_add_view(app->vd, LocViewTrack, app->track_view);

    app->set_view = view_alloc();
    view_allocate_model(app->set_view, ViewModelTypeLockFree, sizeof(LocatorApp*));
    *(LocatorApp**)view_get_model(app->set_view) = app;
    view_set_context(app->set_view, app);
    view_set_draw_callback(app->set_view, loc_draw_settings);
    view_set_input_callback(app->set_view, loc_input_settings);
    view_dispatcher_add_view(app->vd, LocViewSettings, app->set_view);

    app->text_in = text_input_alloc();
    view_dispatcher_add_view(app->vd, LocViewPass, text_input_get_view(app->text_in));
    return app;
}

static void loc_free(LocatorApp* app) {
    view_dispatcher_remove_view(app->vd, LocViewMenu);
    view_dispatcher_remove_view(app->vd, LocViewList);
    view_dispatcher_remove_view(app->vd, LocViewInfo);
    view_dispatcher_remove_view(app->vd, LocViewTrack);
    view_dispatcher_remove_view(app->vd, LocViewSettings);
    view_dispatcher_remove_view(app->vd, LocViewPass);
    text_input_free(app->text_in);
    view_free(app->menu_view);
    view_free(app->set_view);
    view_free(app->list_view);
    view_free(app->info_view);
    view_free(app->track_view);
    view_dispatcher_free(app->vd);
    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_NOTIFICATION);
    loc_gpio_deinit();
    if(!app->otg_was_on) {
        power_enable_otg(app->power, false);
    }
    furi_record_close(RECORD_POWER);
    free(app);
}

int32_t signal_locator_app(void* p) {
    UNUSED(p);
    LocatorApp* app = loc_alloc();

    /* Автоматически включаем 5V на GPIO при запуске приложения */
    app->otg_was_on = power_is_otg_enabled(app->power);
    if(!app->otg_was_on) {
        power_enable_otg(app->power, true);
    }

    loc_gpio_init();

    if(app->otg_was_on) {
        app->linked = loc_ping(app);
        if(!app->linked) {
            app->booting_c5 = true;
            app->boot_retries = 0;
            app->last_ping_tick = furi_get_tick();
        }
    } else {
        /* После включения 5V ESP32-C5 стартует ~1.2 с — подхватим в фоне без зависания меню */
        app->linked = false;
        app->booting_c5 = true;
        app->boot_retries = 0;
        app->last_ping_tick = furi_get_tick();
    }
    FURI_LOG_I(TAG, "%s", app->linked ? "link ok" : "booting/no link");
    view_dispatcher_attach_to_gui(app->vd, app->gui, ViewDispatcherTypeFullscreen);
    loc_switch(app, LocViewMenu);
    view_dispatcher_run(app->vd);
    loc_track_stop(app);
    if(app->work == LocWorkListen) loc_stop_listen(app);
    if(app->scan_active) loc_cancel_survey(app);
    loc_free(app);
    return 0;
}
