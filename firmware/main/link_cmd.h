#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Кадр ESP Link: uint16 LE длина, uint8 тип, payload, CRC-16/CCITT-FALSE, паддинг до 4.
 * Ответ кладётся в буфер, который уйдёт следующим обменом. Обработчик не ждёт радио. */

#define LINK_TYPE_CMD  0x01u
#define LINK_TYPE_DATA 0x02u
#define LINK_TYPE_ACK  0x03u
#define LINK_ACK_OK    0x00u
#define LINK_ACK_CRC   0x01u
#define LINK_ACK_LEN   0x02u
#define LINK_ACK_TYPE  0x03u

#define LINK_PAYLOAD_MAX 512u
#define LINK_AP_REC_LEN  48u
#define LINK_AP_PAGE     10u
#define LINK_STA_REC_LEN 32u
#define LINK_STA_PAGE    16u
#define LINK_PAGE_RECS   16u
#define LINK_REC_LEN     32u

#define LINK_ST_IDLE   0u
#define LINK_ST_AP     1u
#define LINK_ST_STA    2u
#define LINK_ST_DONE   3u
#define LINK_ST_CANCEL 4u

#define LINK_STAT_LEN   13u
#define LINK_STAT_STATE 4u
#define LINK_STAT_BANDS 5u
#define LINK_STAT_DONE  6u
#define LINK_STAT_TOTAL 7u
#define LINK_STAT_AP    8u
#define LINK_STAT_STA   10u
#define LINK_STAT_REV   12u

typedef struct {
    uint8_t state;
    uint8_t bands;
    uint8_t done;
    uint8_t total;
    uint16_t ap_count;
    uint16_t sta_count;
    uint8_t rev;
} link_stat_t;

#define LINK_CMD_MAX    LINK_PAYLOAD_MAX
#define LINK_SPEED_FAST 0u
#define LINK_SPEED_MED  1u
#define LINK_SPEED_QUAL 2u

#define LINK_JOIN_IDLE 0u
#define LINK_JOIN_WAIT 1u
#define LINK_JOIN_OK   2u
#define LINK_JOIN_FAIL 3u
#define LINK_JOIN_AUTH 4u
#define LINK_JOIN_NOAP 5u

#define LINK_RSSI_LEN 16u
#define LINK_RSSI_AGE 11u

typedef struct {
    uint8_t state;
    uint16_t done;
    uint16_t total;
    uint16_t found;
} link_arp_t;

typedef struct {
    void *ctx;
    void (*survey_start)(void *ctx, uint8_t flags, uint8_t speed);
    void (*survey_cancel)(void *ctx);
    void (*survey_stat)(void *ctx, link_stat_t *out);
    size_t (*page_ap)(void *ctx, uint16_t offset, uint8_t *dst, size_t cap);
    size_t (*page_sta)(void *ctx, uint16_t offset, uint8_t *dst, size_t cap);
    size_t (*scan_cache)(void *ctx, uint8_t flags, uint8_t *dst, size_t cap);
    size_t (*stas_cache)(void *ctx, const uint8_t bssid[6], uint8_t *dst, size_t cap);
    void (*trac)(void *ctx, const uint8_t mac[6]);
    void (*tras)(void *ctx);
    bool (*rssi)(void *ctx, uint8_t body[LINK_RSSI_LEN]);
    void (*set_speed)(void *ctx, uint8_t speed);
    void (*listen_bssid)(void *ctx, const uint8_t bssid[6]);
    void (*listen_stop)(void *ctx);
    void (*wifi_ssid)(void *ctx, const uint8_t *data, uint8_t n);
    void (*wifi_pass)(void *ctx, const uint8_t *data, uint8_t n);
    void (*wifi_connect)(void *ctx);
    void (*wifi_status)(void *ctx, uint8_t *state, uint8_t *reason);
    bool (*wifi_ip)(void *ctx, uint8_t ip[4]);
    void (*arp_start)(void *ctx);
    void (*arp_stat)(void *ctx, link_arp_t *out);
    size_t (*arp_page)(void *ctx, uint16_t offset, uint8_t *dst, size_t cap);

    /* BLE */
    void (*ble_start)(void *ctx);
    void (*ble_stop)(void *ctx);
    void (*ble_stat)(void *ctx, uint8_t *running, uint8_t *rev, uint16_t *count, uint16_t *pkts);
    size_t (*ble_page)(void *ctx, uint16_t offset, uint8_t *dst, size_t cap);
    void (*ble_trac)(void *ctx, const uint8_t mac[6]);

    /* Zigbee / 802.15.4 */
    void (*zig_start)(void *ctx, uint8_t channel);
    void (*zig_stop)(void *ctx);
    void (*zig_stat)(void *ctx, uint8_t *running, uint8_t *cur_ch, uint8_t *rev, uint16_t *count, uint16_t *pkts);
    size_t (*zig_page)(void *ctx, uint16_t offset, uint8_t *dst, size_t cap);
    void (*zig_trac)(void *ctx, uint8_t ch, uint16_t pan, uint16_t saddr, const uint8_t id6[6]);

    /* WebFS (Беспроводной файловый менеджер) */
    void (*fs_start)(void *ctx, uint8_t band, const char *ssid, const char *pass);
    void (*fs_stop)(void *ctx);
    void (*fs_status)(void *ctx, uint8_t out[20]);
    size_t (*fs_poll_job)(void *ctx, uint8_t *dst, size_t cap);
    void (*fs_submit_resp)(void *ctx, const uint8_t *data, size_t len);
} link_ops_t;

uint16_t link_crc16(const uint8_t *data, size_t len);
size_t link_frame_write(uint8_t *dst, uint8_t type, const uint8_t *payload, uint16_t plen);
bool link_self_check(void);
void link_on_frame(const uint8_t *rx, size_t nbytes, uint8_t *tx, size_t tx_cap, const link_ops_t *ops);
