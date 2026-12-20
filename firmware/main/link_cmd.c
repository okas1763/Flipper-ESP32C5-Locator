#include "link_cmd.h"

#include <string.h>

uint16_t link_crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            if ((crc & 0x8000u) != 0) {
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

size_t link_frame_write(uint8_t *dst, uint8_t type, const uint8_t *payload, uint16_t plen)
{
    if (dst == NULL || plen > LINK_PAYLOAD_MAX) {
        return 0;
    }
    dst[0] = (uint8_t)(plen & 0xFFu);
    dst[1] = (uint8_t)(plen >> 8);
    dst[2] = type;
    if (plen > 0 && payload != NULL) {
        memcpy(dst + 3, payload, plen);
    }
    uint16_t crc = link_crc16(dst + 2, (size_t)plen + 1u);
    size_t raw = 5u + (size_t)plen;
    dst[raw - 2u] = (uint8_t)(crc & 0xFFu);
    dst[raw - 1u] = (uint8_t)(crc >> 8);
    size_t wire = (raw + 3u) & ~3u;
    if (wire > raw) {
        memset(dst + raw, 0, wire - raw);
    }
    return wire;
}

static void write_frame(uint8_t *tx, size_t tx_cap, uint8_t type, const uint8_t *payload, uint16_t plen)
{
    if (tx == NULL || tx_cap < 8u) {
        return;
    }
    memset(tx, 0, tx_cap);
    if (plen > LINK_PAYLOAD_MAX) {
        plen = LINK_PAYLOAD_MAX;
    }
    link_frame_write(tx, type, payload, plen);
}

static void write_ack(uint8_t *tx, size_t tx_cap, uint8_t status)
{
    write_frame(tx, tx_cap, LINK_TYPE_ACK, &status, 1);
}

static void write_records_sz(uint8_t *tx, size_t tx_cap, const uint8_t *recs, size_t n, size_t rec_len)
{
    if (n == 0 || recs == NULL || rec_len == 0 || (n % rec_len) != 0 || n > LINK_PAYLOAD_MAX) {
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    write_frame(tx, tx_cap, LINK_TYPE_DATA, recs, (uint16_t)n);
}

typedef struct {
    bool ok;
    uint8_t type;
    uint16_t plen;
    const uint8_t *payload;
    uint8_t status;
} link_in_t;

static link_in_t parse_cmd(const uint8_t *buf, size_t nbytes)
{
    link_in_t view;
    memset(&view, 0, sizeof(view));
    view.status = LINK_ACK_LEN;
    if (buf == NULL || nbytes < 5u) {
        return view;
    }
    uint16_t plen = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
    if (plen > LINK_PAYLOAD_MAX) {
        return view;
    }
    size_t raw = 5u + (size_t)plen;
    size_t wire = (raw + 3u) & ~3u;
    if (nbytes < wire) {
        return view;
    }
    view.type = buf[2];
    view.plen = plen;
    view.payload = plen > 0 ? buf + 3 : NULL;
    uint16_t got = (uint16_t)buf[raw - 2u] | ((uint16_t)buf[raw - 1u] << 8);
    if (got != link_crc16(buf + 2, (size_t)plen + 1u)) {
        view.status = LINK_ACK_CRC;
        return view;
    }
    for (size_t i = raw; i < wire; i++) {
        if (buf[i] != 0) {
            view.status = LINK_ACK_LEN;
            return view;
        }
    }
    if (view.type == LINK_TYPE_CMD) {
        view.status = plen <= LINK_CMD_MAX ? LINK_ACK_OK : LINK_ACK_LEN;
    } else if (view.type == LINK_TYPE_DATA) {
        view.status = LINK_ACK_OK;
    } else if (view.type == LINK_TYPE_ACK) {
        view.status = plen <= 1u ? LINK_ACK_OK : LINK_ACK_LEN;
    } else {
        view.status = LINK_ACK_TYPE;
    }
    view.ok = view.status == LINK_ACK_OK;
    return view;
}

static bool tagged(const link_in_t *view, const char tag[4], uint16_t need)
{
    return view->plen >= need && view->payload != NULL && memcmp(view->payload, tag, 4) == 0;
}

static uint16_t read_u16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void write_stat(uint8_t *tx, size_t tx_cap, const link_stat_t *st)
{
    uint8_t body[LINK_STAT_LEN];
    memset(body, 0, sizeof(body));
    memcpy(body, "STAT", 4);
    body[LINK_STAT_STATE] = st->state;
    body[LINK_STAT_BANDS] = st->bands;
    body[LINK_STAT_DONE] = st->done;
    body[LINK_STAT_TOTAL] = st->total;
    body[LINK_STAT_AP] = (uint8_t)(st->ap_count & 0xFFu);
    body[LINK_STAT_AP + 1u] = (uint8_t)(st->ap_count >> 8);
    body[LINK_STAT_STA] = (uint8_t)(st->sta_count & 0xFFu);
    body[LINK_STAT_STA + 1u] = (uint8_t)(st->sta_count >> 8);
    body[LINK_STAT_REV] = st->rev;
    write_frame(tx, tx_cap, LINK_TYPE_CMD, body, LINK_STAT_LEN);
}

void link_on_frame(const uint8_t *rx, size_t nbytes, uint8_t *tx, size_t tx_cap, const link_ops_t *ops)
{
    link_in_t view = parse_cmd(rx, nbytes);
    if (!view.ok || view.type != LINK_TYPE_CMD) {
        write_ack(tx, tx_cap, view.status);
        return;
    }

    if (view.plen == 4 && memcmp(view.payload, "ping", 4) == 0) {
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "SURV", 4)) {
        uint8_t flags = view.plen >= 5 ? view.payload[4] : 0x03u;
        uint8_t speed = view.plen >= 6 ? view.payload[5] : LINK_SPEED_MED;
        if (speed > LINK_SPEED_QUAL) {
            speed = LINK_SPEED_MED;
        }
        if (ops != NULL && ops->set_speed != NULL) {
            ops->set_speed(ops->ctx, speed);
        }
        if (ops != NULL && ops->survey_start != NULL) {
            ops->survey_start(ops->ctx, flags, speed);
        }
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "RATE", 5)) {
        uint8_t speed = view.payload[4];
        if (speed > LINK_SPEED_QUAL) {
            speed = LINK_SPEED_MED;
        }
        if (ops != NULL && ops->set_speed != NULL) {
            ops->set_speed(ops->ctx, speed);
        }
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "SLST", 10)) {
        if (ops != NULL && ops->listen_bssid != NULL) {
            ops->listen_bssid(ops->ctx, view.payload + 4);
        }
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "SLND", 4)) {
        if (ops != NULL && ops->listen_stop != NULL) {
            ops->listen_stop(ops->ctx);
        }
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "CNCL", 4)) {
        if (ops != NULL && ops->survey_cancel != NULL) {
            ops->survey_cancel(ops->ctx);
        }
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "STAT", 4)) {
        link_stat_t st;
        memset(&st, 0, sizeof(st));
        if (ops != NULL && ops->survey_stat != NULL) {
            ops->survey_stat(ops->ctx, &st);
        }
        write_stat(tx, tx_cap, &st);
        return;
    }
    if (tagged(&view, "PAGE", 6)) {
        uint8_t recs[LINK_AP_PAGE * LINK_AP_REC_LEN];
        uint16_t off = read_u16(view.payload + 4);
        size_t n = 0;
        if (ops != NULL && ops->page_ap != NULL) {
            n = ops->page_ap(ops->ctx, off, recs, sizeof(recs));
        }
        write_records_sz(tx, tx_cap, recs, n, LINK_AP_REC_LEN);
        return;
    }
    if (tagged(&view, "SPAG", 6)) {
        uint8_t recs[LINK_STA_PAGE * LINK_STA_REC_LEN];
        uint16_t off = read_u16(view.payload + 4);
        size_t n = 0;
        if (ops != NULL && ops->page_sta != NULL) {
            n = ops->page_sta(ops->ctx, off, recs, sizeof(recs));
        }
        write_records_sz(tx, tx_cap, recs, n, LINK_STA_REC_LEN);
        return;
    }
    if (tagged(&view, "SCAN", 4)) {
        uint8_t recs[LINK_AP_PAGE * LINK_AP_REC_LEN];
        uint8_t flags = view.plen >= 5 ? view.payload[4] : 0x03u;
        size_t n = 0;
        if (ops != NULL && ops->scan_cache != NULL) {
            n = ops->scan_cache(ops->ctx, flags, recs, sizeof(recs));
        }
        write_records_sz(tx, tx_cap, recs, n, LINK_AP_REC_LEN);
        return;
    }
    if (tagged(&view, "STAS", 10)) {
        uint8_t recs[LINK_PAYLOAD_MAX];
        size_t n = 0;
        if (ops != NULL && ops->stas_cache != NULL) {
            n = ops->stas_cache(ops->ctx, view.payload + 4, recs, sizeof(recs));
        }
        write_records_sz(tx, tx_cap, recs, n, LINK_STA_REC_LEN);
        return;
    }
    if (tagged(&view, "TRAC", 10)) {
        if (ops != NULL && ops->trac != NULL) {
            ops->trac(ops->ctx, view.payload + 4);
        }
        uint8_t body[LINK_RSSI_LEN];
        if (ops != NULL && ops->rssi != NULL && ops->rssi(ops->ctx, body)) {
            write_frame(tx, tx_cap, LINK_TYPE_CMD, body, LINK_RSSI_LEN);
        } else {
            write_ack(tx, tx_cap, LINK_ACK_OK);
        }
        return;
    }
    if (tagged(&view, "TRAS", 4)) {
        if (ops != NULL && ops->tras != NULL) {
            ops->tras(ops->ctx);
        }
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (view.plen == 0) {
        uint8_t body[LINK_RSSI_LEN];
        if (ops != NULL && ops->rssi != NULL && ops->rssi(ops->ctx, body)) {
            write_frame(tx, tx_cap, LINK_TYPE_CMD, body, LINK_RSSI_LEN);
        } else {
            write_ack(tx, tx_cap, LINK_ACK_OK);
        }
        return;
    }
    if (tagged(&view, "WSID", 5) || tagged(&view, "WPSW", 5)) {
        uint8_t n = view.payload[4];
        bool pass = view.payload[1] == 'P';
        if ((uint16_t)n + 5u != view.plen) {
            write_ack(tx, tx_cap, LINK_ACK_LEN);
            return;
        }
        if (pass) {
            if (ops != NULL && ops->wifi_pass != NULL) {
                ops->wifi_pass(ops->ctx, n ? view.payload + 5 : NULL, n);
            }
        } else if (ops != NULL && ops->wifi_ssid != NULL) {
            ops->wifi_ssid(ops->ctx, view.payload + 5, n);
        }
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "WCON", 4)) {
        if (ops != NULL && ops->wifi_connect != NULL) {
            ops->wifi_connect(ops->ctx);
        }
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "WSTA", 4)) {
        uint8_t state = LINK_JOIN_FAIL;
        uint8_t reason = 0;
        if (ops != NULL && ops->wifi_status != NULL) {
            ops->wifi_status(ops->ctx, &state, &reason);
        }
        uint8_t body[2] = {state, reason};
        write_frame(tx, tx_cap, LINK_TYPE_CMD, body, 2);
        return;
    }
    if (tagged(&view, "WIP0", 4)) {
        uint8_t ip[4];
        memset(ip, 0, sizeof(ip));
        if (ops != NULL && ops->wifi_ip != NULL && ops->wifi_ip(ops->ctx, ip)) {
            write_frame(tx, tx_cap, LINK_TYPE_CMD, ip, 4);
        } else {
            write_ack(tx, tx_cap, LINK_ACK_LEN);
        }
        return;
    }
    if (tagged(&view, "ARPW", 4)) {
        if (ops != NULL && ops->arp_start != NULL) {
            ops->arp_start(ops->ctx);
        }
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "ARPS", 4)) {
        link_arp_t arp;
        memset(&arp, 0, sizeof(arp));
        if (ops != NULL && ops->arp_stat != NULL) {
            ops->arp_stat(ops->ctx, &arp);
        }
        uint8_t body[12];
        memset(body, 0, sizeof(body));
        memcpy(body, "ARPS", 4);
        body[4] = arp.state;
        body[6] = (uint8_t)(arp.done & 0xFFu);
        body[7] = (uint8_t)(arp.done >> 8);
        body[8] = (uint8_t)(arp.total & 0xFFu);
        body[9] = (uint8_t)(arp.total >> 8);
        body[10] = (uint8_t)(arp.found & 0xFFu);
        body[11] = (uint8_t)(arp.found >> 8);
        write_frame(tx, tx_cap, LINK_TYPE_CMD, body, 12);
        return;
    }
    if (tagged(&view, "ARPG", 6)) {
        uint8_t recs[LINK_STA_PAGE * LINK_STA_REC_LEN];
        uint16_t off = read_u16(view.payload + 4);
        size_t n = 0;
        if (ops != NULL && ops->arp_page != NULL) {
            n = ops->arp_page(ops->ctx, off, recs, sizeof(recs));
        }
        write_records_sz(tx, tx_cap, recs, n, LINK_STA_REC_LEN);
        return;
    }

    /* --- BLE --- */
    if (tagged(&view, "BLES", 4)) {
        if (ops != NULL && ops->ble_start != NULL) ops->ble_start(ops->ctx);
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "BLEE", 4)) {
        if (ops != NULL && ops->ble_stop != NULL) ops->ble_stop(ops->ctx);
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "BLST", 4)) {
        uint8_t run = 0, rev = 0;
        uint16_t cnt = 0, pkts = 0;
        if (ops != NULL && ops->ble_stat != NULL) ops->ble_stat(ops->ctx, &run, &rev, &cnt, &pkts);
        uint8_t body[10];
        memcpy(body, "BLST", 4);
        body[4] = run;
        body[5] = rev;
        body[6] = (uint8_t)(cnt & 0xFFu);
        body[7] = (uint8_t)(cnt >> 8);
        body[8] = (uint8_t)(pkts & 0xFFu);
        body[9] = (uint8_t)(pkts >> 8);
        write_frame(tx, tx_cap, LINK_TYPE_CMD, body, sizeof(body));
        return;
    }
    if (tagged(&view, "BLPG", 6)) {
        uint8_t recs[10u * 48u];
        uint16_t off = read_u16(view.payload + 4);
        size_t n = 0;
        if (ops != NULL && ops->ble_page != NULL) n = ops->ble_page(ops->ctx, off, recs, sizeof(recs));
        write_records_sz(tx, tx_cap, recs, n, 48u);
        return;
    }
    if (tagged(&view, "BLTR", 10)) {
        if (ops != NULL && ops->ble_trac != NULL) ops->ble_trac(ops->ctx, view.payload + 4);
        uint8_t body[LINK_RSSI_LEN];
        if (ops != NULL && ops->rssi != NULL && ops->rssi(ops->ctx, body)) {
            write_frame(tx, tx_cap, LINK_TYPE_CMD, body, LINK_RSSI_LEN);
        } else {
            write_ack(tx, tx_cap, LINK_ACK_OK);
        }
        return;
    }

    /* --- Zigbee / IEEE 802.15.4 --- */
    if (tagged(&view, "ZIGS", 4)) {
        uint8_t ch = view.plen >= 5 ? view.payload[4] : 0u;
        if (ops != NULL && ops->zig_start != NULL) ops->zig_start(ops->ctx, ch);
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "ZIGE", 4)) {
        if (ops != NULL && ops->zig_stop != NULL) ops->zig_stop(ops->ctx);
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "ZGST", 4)) {
        uint8_t run = 0, ch = 0, rev = 0;
        uint16_t cnt = 0, pkts = 0;
        if (ops != NULL && ops->zig_stat != NULL) ops->zig_stat(ops->ctx, &run, &ch, &rev, &cnt, &pkts);
        uint8_t body[12];
        memset(body, 0, sizeof(body));
        memcpy(body, "ZGST", 4);
        body[4] = run;
        body[5] = ch;
        body[6] = rev;
        body[8] = (uint8_t)(cnt & 0xFFu);
        body[9] = (uint8_t)(cnt >> 8);
        body[10] = (uint8_t)(pkts & 0xFFu);
        body[11] = (uint8_t)(pkts >> 8);
        write_frame(tx, tx_cap, LINK_TYPE_CMD, body, sizeof(body));
        return;
    }
    if (tagged(&view, "ZGPG", 6)) {
        uint8_t recs[16u * 32u];
        uint16_t off = read_u16(view.payload + 4);
        size_t n = 0;
        if (ops != NULL && ops->zig_page != NULL) n = ops->zig_page(ops->ctx, off, recs, sizeof(recs));
        write_records_sz(tx, tx_cap, recs, n, 32u);
        return;
    }
    if (tagged(&view, "ZGTR", 15)) {
        uint8_t ch = view.payload[4];
        uint16_t pan = read_u16(view.payload + 5);
        uint16_t saddr = read_u16(view.payload + 7);
        if (ops != NULL && ops->zig_trac != NULL) ops->zig_trac(ops->ctx, ch, pan, saddr, view.payload + 9);
        uint8_t body[LINK_RSSI_LEN];
        if (ops != NULL && ops->rssi != NULL && ops->rssi(ops->ctx, body)) {
            write_frame(tx, tx_cap, LINK_TYPE_CMD, body, LINK_RSSI_LEN);
        } else {
            write_ack(tx, tx_cap, LINK_ACK_OK);
        }
        return;
    }

    /* --- WebFS (Беспроводной файловый менеджер) --- */
    if (tagged(&view, "FSAP", 6)) {
        uint8_t band = view.payload[4];
        uint8_t sl = view.payload[5];
        char ssid[33];
        char pass[64];
        memset(ssid, 0, sizeof(ssid));
        memset(pass, 0, sizeof(pass));
        if (6u + sl < view.plen) {
            uint8_t csl = sl > 32u ? 32u : sl;
            memcpy(ssid, view.payload + 6, csl);
            uint8_t pl = view.payload[6u + sl];
            if (7u + sl + pl <= view.plen) {
                uint8_t cpl = pl > 63u ? 63u : pl;
                memcpy(pass, view.payload + 7u + sl, cpl);
            }
        }
        if (ops != NULL && ops->fs_start != NULL) ops->fs_start(ops->ctx, band, ssid, pass);
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "FSTP", 4)) {
        if (ops != NULL && ops->fs_stop != NULL) ops->fs_stop(ops->ctx);
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    if (tagged(&view, "FSTS", 4)) {
        uint8_t body[20];
        memset(body, 0, sizeof(body));
        memcpy(body, "FSTS", 4);
        if (ops != NULL && ops->fs_status != NULL) ops->fs_status(ops->ctx, body);
        write_frame(tx, tx_cap, LINK_TYPE_CMD, body, sizeof(body));
        return;
    }
    if (tagged(&view, "FJOB", 4)) {
        uint8_t job[LINK_PAYLOAD_MAX];
        size_t n = 0;
        if (ops != NULL && ops->fs_poll_job != NULL) n = ops->fs_poll_job(ops->ctx, job, sizeof(job));
        if (n > 0 && n <= LINK_PAYLOAD_MAX) {
            write_frame(tx, tx_cap, LINK_TYPE_DATA, job, (uint16_t)n);
        } else {
            write_ack(tx, tx_cap, LINK_ACK_OK);
        }
        return;
    }
    if (tagged(&view, "FRSP", 6)) {
        if (ops != NULL && ops->fs_submit_resp != NULL) {
            ops->fs_submit_resp(ops->ctx, view.payload + 4, (size_t)(view.plen - 4u));
        }
        write_ack(tx, tx_cap, LINK_ACK_OK);
        return;
    }
    write_ack(tx, tx_cap, LINK_ACK_OK);
}

bool link_self_check(void)
{
    uint8_t buf[16];
    static const uint8_t empty_ack[] = {0x00, 0x00, 0x03, 0x93, 0xd1, 0x00, 0x00, 0x00};
    static const uint8_t ack00[] = {0x01, 0x00, 0x03, 0x00, 0x5c, 0x48, 0x00, 0x00};
    static const uint8_t ping_wire[] = {
        0x04, 0x00, 0x01, 0x70, 0x69, 0x6e, 0x67, 0xb6, 0xc8, 0x00, 0x00, 0x00};
    static const uint8_t ping[] = {'p', 'i', 'n', 'g'};
    static const uint8_t sample[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    memset(buf, 0xA5, sizeof(buf));
    size_t n = link_frame_write(buf, LINK_TYPE_ACK, NULL, 0);
    if (n != 8 || memcmp(buf, empty_ack, 8) != 0) {
        return false;
    }
    uint8_t status = LINK_ACK_OK;
    memset(buf, 0xA5, sizeof(buf));
    n = link_frame_write(buf, LINK_TYPE_ACK, &status, 1);
    if (n != 8 || memcmp(buf, ack00, 8) != 0) {
        return false;
    }
    memset(buf, 0xA5, sizeof(buf));
    n = link_frame_write(buf, LINK_TYPE_CMD, ping, 4);
    if (n != 12 || memcmp(buf, ping_wire, 12) != 0) {
        return false;
    }
    return link_crc16(sample, sizeof(sample)) == 0x29B1u;
}
