#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Контракт обмена Flipper Zero <-> ESP32-C5 поверх кадра ESP Link.
 * AP запись: 48 байт (полный 32-байтный SSID, диапазон, dual-band, шифрование, ширина, число клиентов).
 * STA запись: 32 байта (MAC, RSSI, возраст, BSSID, канал, флаги 2.4/5/2+5, счётчик кадров, второй BSSID).
 * ARP запись: 32 байта (MAC, IPv4, флаг шлюза). */

#define WIRE_AP_REC  48u
#define WIRE_AP_PAGE 10u /* 10 * 48 = 480 <= 512 */

#define WIRE_REC      32u
#define WIRE_STA_REC  32u
#define WIRE_STA_PAGE 16u /* 16 * 32 = 512 */
#define WIRE_PAGE     16u

/* Поля 48-байтной записи точки доступа (AP): */
#define WIRE_AP_BSSID   0u  /* 6 байт */
#define WIRE_AP_RSSI    6u  /* int8 */
#define WIRE_AP_CHAN    7u  /* uint8 */
#define WIRE_AP_AUTH    8u  /* uint8: WIRE_AUTH_* */
#define WIRE_AP_FLAGS   9u  /* uint8: WIRE_AP_F_* */
#define WIRE_AP_BW      10u /* uint8: 0=20M, 1=40M, 2=80M */
#define WIRE_AP_STAS    11u /* uint8: обнаружено клиентов в этой сети */
#define WIRE_AP_SSID    12u /* 32 байта (полный SSID) */
#define WIRE_AP_SSID_N  32u
#define WIRE_AP_SEC     44u /* secondary channel (внутр.) */
#define WIRE_AP_AGE     45u /* секунд с последнего обнаружения */

#define WIRE_AUTH_OPEN      0u
#define WIRE_AUTH_WEP       1u
#define WIRE_AUTH_WPA       2u
#define WIRE_AUTH_WPA2      3u
#define WIRE_AUTH_WPA_WPA2  4u
#define WIRE_AUTH_WPA3      5u
#define WIRE_AUTH_WPA2_WPA3 6u
#define WIRE_AUTH_ENT       7u
#define WIRE_AUTH_OTHER     8u

#define WIRE_AP_F_24     0x01u
#define WIRE_AP_F_5      0x02u
#define WIRE_AP_F_DUAL   0x04u /* сеть/роутер одновременно в 2.4 и 5 ГГц */
#define WIRE_AP_F_HIDDEN 0x08u
#define WIRE_AP_F_AX     0x10u /* Wi-Fi 6 (802.11ax) */

/* Поля 32-байтной записи устройства (STA): */
#define WIRE_STA_MAC    0u  /* 6 байт */
#define WIRE_STA_RSSI   6u  /* int8 */
#define WIRE_STA_SEEN   7u  /* uint8: секунд с последнего кадра */
#define WIRE_STA_BSSID  8u  /* 6 байт: основной BSSID */
#define WIRE_STA_CHAN   14u /* uint8: последний канал */
#define WIRE_STA_FLAGS  15u /* uint8: WIRE_STA_F_* */
#define WIRE_STA_PKTS   16u /* uint16 LE: счётчик кадров */
#define WIRE_STA_BSSID2 18u /* 6 байт: BSSID второго диапазона (если 2+5) */
#define WIRE_STA_CHAN2  24u /* uint8: канал второго диапазона */

#define WIRE_STA_F_24      0x01u
#define WIRE_STA_F_5       0x02u
#define WIRE_STA_F_TX      0x04u /* RSSI измерен по передаче самого клиента */
#define WIRE_STA_F_RAND    0x08u /* приватный (LAA) MAC-адрес */
#define WIRE_STA_F_DUAL_AP 0x10u

/* STAT payload (13 байт): */
#define WIRE_STAT_LEN   13u
#define WIRE_STAT_STATE 4u
#define WIRE_STAT_BANDS 5u
#define WIRE_STAT_DONE  6u
#define WIRE_STAT_TOTAL 7u
#define WIRE_STAT_AP    8u
#define WIRE_STAT_STA   10u
#define WIRE_STAT_REV   12u

#define WIRE_ST_IDLE   0u
#define WIRE_ST_AP     1u
#define WIRE_ST_STA    2u
#define WIRE_ST_DONE   3u
#define WIRE_ST_CANCEL 4u

typedef struct {
    uint8_t state;
    uint8_t bands;
    uint8_t done;
    uint8_t total;
    uint16_t ap_count;
    uint16_t sta_count;
    uint8_t rev;
} wire_stat_t;

#define WIRE_SPEED_FAST 0u
#define WIRE_SPEED_MED  1u
#define WIRE_SPEED_QUAL 2u

/* RSSI payload (16 байт): */
#define WIRE_RSSI_LEN   16u
#define WIRE_RSSI_DBM   4u
#define WIRE_RSSI_MAC   5u
#define WIRE_RSSI_AGE   11u /* в десятых долях секунды (0.1с), 0..255 */
#define WIRE_RSSI_CHAN  12u
#define WIRE_RSSI_FLAGS 13u
#define WIRE_RSSI_PKTS  14u /* uint16 LE */

#define WIRE_TRK_F_24     0x01u
#define WIRE_TRK_F_5      0x02u
#define WIRE_TRK_F_ROAM   0x04u
#define WIRE_TRK_F_FRESH  0x08u
#define WIRE_TRK_F_BLE    0x10u
#define WIRE_TRK_F_ZIGBEE 0x20u

/* --- BLE записи (48 байт, до 10 записей в 512-байтном кадре) --- */
#define WIRE_BLE_REC    48u
#define WIRE_BLE_PAGE   10u
#define WIRE_BLE_MAC    0u  /* 6 байт (MSB-first) */
#define WIRE_BLE_RSSI   6u  /* int8 */
#define WIRE_BLE_ATYPE  7u  /* uint8: 0=public, 1=random */
#define WIRE_BLE_FLAGS  8u  /* uint8: WIRE_BLE_F_* */
#define WIRE_BLE_AGE    9u  /* uint8: секунд с последнего пакета */
#define WIRE_BLE_COMP   10u /* uint16 LE: Company ID (0xFFFF если нет) */
#define WIRE_BLE_PKTS   12u /* uint16 LE */
#define WIRE_BLE_NAME   14u /* 32 байта UTF-8/ASCII */
#define WIRE_BLE_NAME_N 32u

#define WIRE_BLE_F_APPLE   0x01u
#define WIRE_BLE_F_TRACKER 0x02u /* AirTag / FindMy / SmartTag / Tile */
#define WIRE_BLE_F_AUDIO   0x04u /* AirPods / наушники / колонка */
#define WIRE_BLE_F_NAMED   0x08u /* имя из рекламы */
#define WIRE_BLE_F_SAMSUNG 0x10u
#define WIRE_BLE_F_SENSOR  0x20u /* Xiaomi / Ruuvi / датчик */

/* BLST payload (10 байт): "BLST" + running + rev + count(u16) + pkts(u16) */
#define WIRE_BLST_LEN   10u
#define WIRE_BLST_RUN   4u
#define WIRE_BLST_REV   5u
#define WIRE_BLST_COUNT 6u
#define WIRE_BLST_PKTS  8u

/* --- Zigbee / IEEE 802.15.4 записи (32 байта, до 16 в 512-байтном кадре) --- */
#define WIRE_ZIG_REC   32u
#define WIRE_ZIG_PAGE  16u
#define WIRE_ZIG_ID6   0u  /* 6 байт ключ для памяти имён и радара */
#define WIRE_ZIG_RSSI  6u  /* int8 */
#define WIRE_ZIG_CHAN  7u  /* uint8: 11..26 */
#define WIRE_ZIG_PAN   8u  /* uint16 LE */
#define WIRE_ZIG_SHORT 10u /* uint16 LE (0xFFFF если нет) */
#define WIRE_ZIG_FLAGS 12u /* uint8: WIRE_ZIG_F_* */
#define WIRE_ZIG_AGE   13u /* uint8: секунд */
#define WIRE_ZIG_PKTS  14u /* uint16 LE */
#define WIRE_ZIG_EXT   16u /* 8 байт 64-битный IEEE-адрес */
#define WIRE_ZIG_LQI   24u /* uint8 */

#define WIRE_ZIG_F_EXT64  0x01u
#define WIRE_ZIG_F_COORD  0x02u
#define WIRE_ZIG_F_BEACON 0x04u

/* ZGST payload (12 байт): "ZGST" + running + ch + rev + rsv + count(u16) + pkts(u16) */
#define WIRE_ZGST_LEN   12u
#define WIRE_ZGST_RUN   4u
#define WIRE_ZGST_CHAN  5u
#define WIRE_ZGST_REV   6u
#define WIRE_ZGST_COUNT 8u
#define WIRE_ZGST_PKTS  10u

/* --- WebFS (Беспроводной файловый менеджер) RPC поверх SPI --- */
#define WIRE_FS_OP_NONE   0u
#define WIRE_FS_OP_LIST   1u /* path\0 + u16 offset */
#define WIRE_FS_OP_OPEN_R 2u /* path\0 -> u32 size */
#define WIRE_FS_OP_READ   3u /* u16 max_len -> raw bytes */
#define WIRE_FS_OP_OPEN_W 4u /* path\0 -> ok */
#define WIRE_FS_OP_WRITE  5u /* raw bytes -> ok */
#define WIRE_FS_OP_CLOSE  6u /* (empty) -> ok */
#define WIRE_FS_OP_DELETE 7u /* path\0 -> ok */
#define WIRE_FS_OP_MKDIR  8u /* path\0 -> ok */
#define WIRE_FS_OP_RENAME 9u /* old\0new\0 -> ok */
#define WIRE_FS_OP_SDINFO 10u /* (empty) -> u32 total_kb + u32 free_kb */

#define WIRE_FS_OK      0u
#define WIRE_FS_ERR     1u
#define WIRE_FS_NOENT   2u
#define WIRE_FS_BUSY    3u
#define WIRE_FS_MAXDATA 480u

/* FSTS payload (20 байт): "FSTS" + running + band(0=5G,1=2.4G) + ch + clients + ip[4] + rx_kb(u32) + tx_kb(u32) */
#define WIRE_FSTS_LEN     20u
#define WIRE_FSTS_RUN     4u
#define WIRE_FSTS_BAND    5u
#define WIRE_FSTS_CHAN    6u
#define WIRE_FSTS_CLIENTS 7u
#define WIRE_FSTS_IP      8u
#define WIRE_FSTS_RXKB    12u
#define WIRE_FSTS_TXKB    16u

/* Нет измерения: модуль ещё не видел кадр цели. Настоящий dBm таким не бывает. */
#define WIRE_RSSI_NONE 127

#define WIRE_JOIN_IDLE 0u
#define WIRE_JOIN_WAIT 1u
#define WIRE_JOIN_OK   2u
#define WIRE_JOIN_FAIL 3u
#define WIRE_JOIN_AUTH 4u
#define WIRE_JOIN_NOAP 5u

#define WIRE_ARP_IP   6u
#define WIRE_ARP_FLAG 10u
#define WIRE_ARP_F_GW 1u

/* Порог потери сигнала в десятых долях секунды (4.0с / 7.0с / 11.0с). */
uint16_t wire_lost_ds(uint8_t speed);
uint16_t wire_lost_s(uint8_t speed);
int8_t wire_smooth(int8_t prev, int8_t sample, uint8_t speed, bool have);

typedef struct {
    bool valid;
    bool lost;
    int8_t rssi;
    uint8_t age_ds;
    uint8_t channel;
    uint8_t flags;
    uint16_t pkts;
} wire_track_t;

void wire_track_note(wire_track_t* track, bool fresh, int8_t rssi, uint8_t age_ds, uint8_t speed);

typedef struct {
    uint8_t mac[6];
    uint8_t ip[4];
    uint8_t flags;
} wire_host_t;

int wire_arp_upsert(
    wire_host_t* list,
    uint16_t* count,
    uint16_t cap,
    const uint8_t mac[6],
    const uint8_t ip[4],
    uint8_t flags,
    const uint8_t* own_ip);

uint8_t wire_list_step(uint8_t selected, uint8_t count, int dir);

uint16_t wire_cmd_ping(uint8_t* dst);
uint16_t wire_cmd_scan(uint8_t* dst, uint8_t flags);
uint16_t wire_cmd_surv(uint8_t* dst, uint8_t flags);
uint16_t wire_cmd_surv_speed(uint8_t* dst, uint8_t flags, uint8_t speed);
uint16_t wire_cmd_rate(uint8_t* dst, uint8_t speed);
uint16_t wire_cmd_slst(uint8_t* dst, const uint8_t bssid[6]);
uint16_t wire_cmd_slnd(uint8_t* dst);
uint16_t wire_cmd_text(uint8_t* dst, const char tag[4], const uint8_t* data, uint8_t n);
uint16_t wire_cmd_arpw(uint8_t* dst);
uint16_t wire_cmd_arps(uint8_t* dst);
uint16_t wire_cmd_arpg(uint8_t* dst, uint16_t offset);
uint16_t wire_cmd_stat(uint8_t* dst);
uint16_t wire_cmd_page(uint8_t* dst, uint16_t offset);
uint16_t wire_cmd_spag(uint8_t* dst, uint16_t offset);
uint16_t wire_cmd_cncl(uint8_t* dst);

bool wire_join_parse(const uint8_t* payload, uint16_t length, uint8_t* state);
bool wire_arp_parse(
    const uint8_t* payload,
    uint16_t length,
    uint8_t* state,
    uint16_t* done,
    uint16_t* total,
    uint16_t* found);
bool wire_stat_parse(const uint8_t* payload, uint16_t length, wire_stat_t* out);

int wire_record_count_sz(const uint8_t* payload, uint16_t length, uint16_t rec_size);
const uint8_t* wire_record_at_sz(const uint8_t* payload, int index, uint16_t rec_size);
int wire_record_count(const uint8_t* payload, uint16_t length);
const uint8_t* wire_record_at(const uint8_t* payload, int index);
int wire_ap_count(const uint8_t* payload, uint16_t length);
const uint8_t* wire_ap_at(const uint8_t* payload, int index);

uint16_t wire_cmd_bles(uint8_t* dst);
uint16_t wire_cmd_blee(uint8_t* dst);
uint16_t wire_cmd_blst(uint8_t* dst);
uint16_t wire_cmd_blpg(uint8_t* dst, uint16_t offset);
uint16_t wire_cmd_bltr(uint8_t* dst, const uint8_t mac[6]);

uint16_t wire_cmd_zigs(uint8_t* dst, uint8_t channel);
uint16_t wire_cmd_zige(uint8_t* dst);
uint16_t wire_cmd_zgst(uint8_t* dst);
uint16_t wire_cmd_zgpg(uint8_t* dst, uint16_t offset);
uint16_t wire_cmd_zgtr(
    uint8_t* dst,
    uint8_t channel,
    uint16_t pan_id,
    uint16_t short_addr,
    const uint8_t id6[6]);

uint16_t wire_cmd_fsap(
    uint8_t* dst,
    uint8_t band,
    const char* ssid,
    const char* pass);
uint16_t wire_cmd_fstp(uint8_t* dst);
uint16_t wire_cmd_fsts(uint8_t* dst);
uint16_t wire_cmd_fjob(uint8_t* dst);
