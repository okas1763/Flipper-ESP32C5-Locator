#include "link_cmd.h"
#include "wire_client.h"

#include <stdio.h>
#include <string.h>

_Static_assert(LINK_STAT_LEN == WIRE_STAT_LEN, "stat length");
_Static_assert(LINK_STAT_STATE == WIRE_STAT_STATE, "stat state");
_Static_assert(LINK_STAT_AP == WIRE_STAT_AP, "stat ap");
_Static_assert(LINK_STAT_STA == WIRE_STAT_STA, "stat sta");
_Static_assert(LINK_AP_REC_LEN == WIRE_AP_REC, "ap record size");
_Static_assert(LINK_AP_PAGE == WIRE_AP_PAGE, "ap page size");
_Static_assert(LINK_STA_REC_LEN == WIRE_STA_REC, "sta record size");
_Static_assert(LINK_RSSI_LEN == WIRE_RSSI_LEN, "rssi frame size");
_Static_assert(WIRE_AP_REC * WIRE_AP_PAGE <= LINK_PAYLOAD_MAX, "ap page fits");
_Static_assert(WIRE_STA_REC * WIRE_STA_PAGE <= LINK_PAYLOAD_MAX, "sta page fits");

typedef struct {
    int state;
    int done;
    int total;
    int ap_n;
    int sta_n;
    uint8_t rev;
    uint8_t speed;
    int tracking;
    int rssi_seq;
    uint8_t track_mac[6];
    uint8_t aps[15][WIRE_AP_REC];
    uint8_t stas[4][WIRE_STA_REC];
} fake_t;

static fake_t g_fake;
static uint8_t g_slave[576];
static uint8_t g_miso[576];
static int g_fail;

static void expect(int cond, const char* name)
{
    if (!cond) {
        fprintf(stderr, "fail: %s\n", name);
        g_fail++;
    }
}

static void seed_fake(void)
{
    memset(&g_fake, 0, sizeof(g_fake));
    g_fake.state = LINK_ST_DONE;
    g_fake.done = 4;
    g_fake.total = 4;
    g_fake.ap_n = 14;
    g_fake.sta_n = 2;
    g_fake.rev = 7;
    for (int i = 0; i < g_fake.ap_n; i++) {
        uint8_t* rec = g_fake.aps[i];
        rec[0] = 0x02;
        rec[5] = (uint8_t)(i + 1);
        rec[WIRE_AP_RSSI] = (uint8_t)(-35 - i * 2);
        rec[WIRE_AP_CHAN] = (i % 2 == 0) ? 6 : 36;
        rec[WIRE_AP_AUTH] = (i % 2 == 0) ? WIRE_AUTH_WPA2 : WIRE_AUTH_WPA3;
        rec[WIRE_AP_FLAGS] = (i % 2 == 0) ? (WIRE_AP_F_24 | WIRE_AP_F_DUAL) : (WIRE_AP_F_5 | WIRE_AP_F_DUAL);
        rec[WIRE_AP_BW] = (i % 2 == 0) ? 0 : 2;
        rec[WIRE_AP_STAS] = 2;
        snprintf((char*)(rec + WIRE_AP_SSID), WIRE_AP_SSID_N, "Router_%02d_FullSSID_32chars", i);
    }
    for (int i = 0; i < g_fake.sta_n; i++) {
        uint8_t* rec = g_fake.stas[i];
        rec[0] = 0x02;
        rec[1] = 0xAA;
        rec[5] = (uint8_t)(i + 10);
        rec[WIRE_STA_RSSI] = (uint8_t)(-50 - i * 5);
        rec[WIRE_STA_SEEN] = 1;
        memcpy(rec + WIRE_STA_BSSID, g_fake.aps[0], 6);
        rec[WIRE_STA_CHAN] = 6;
        rec[WIRE_STA_FLAGS] = WIRE_STA_F_24 | WIRE_STA_F_5 | WIRE_STA_F_TX;
        rec[WIRE_STA_PKTS] = 12;
        memcpy(rec + WIRE_STA_BSSID2, g_fake.aps[1], 6);
        rec[WIRE_STA_CHAN2] = 36;
    }
}

static void op_start(void* ctx, uint8_t flags, uint8_t speed)
{
    fake_t* f = ctx;
    (void)flags;
    f->speed = speed;
    f->state = LINK_ST_AP;
}

static void op_stat(void* ctx, link_stat_t* out)
{
    fake_t* f = ctx;
    out->state = (uint8_t)f->state;
    out->bands = 0x03;
    out->done = (uint8_t)f->done;
    out->total = (uint8_t)f->total;
    out->ap_count = (uint16_t)f->ap_n;
    out->sta_count = (uint16_t)f->sta_n;
    out->rev = f->rev;
}

static size_t op_page_ap(void* ctx, uint16_t offset, uint8_t* dst, size_t cap)
{
    fake_t* f = ctx;
    if (offset >= f->ap_n || cap < WIRE_AP_REC) return 0;
    uint16_t n = (uint16_t)(cap / WIRE_AP_REC);
    if (n > WIRE_AP_PAGE) n = WIRE_AP_PAGE;
    if (offset + n > f->ap_n) n = (uint16_t)(f->ap_n - offset);
    memcpy(dst, f->aps[offset], (size_t)n * WIRE_AP_REC);
    return (size_t)n * WIRE_AP_REC;
}

static size_t op_page_sta(void* ctx, uint16_t offset, uint8_t* dst, size_t cap)
{
    fake_t* f = ctx;
    if (offset >= f->sta_n || cap < WIRE_STA_REC) return 0;
    uint16_t n = (uint16_t)(cap / WIRE_STA_REC);
    if (n > WIRE_STA_PAGE) n = WIRE_STA_PAGE;
    if (offset + n > f->sta_n) n = (uint16_t)(f->sta_n - offset);
    memcpy(dst, f->stas[offset], (size_t)n * WIRE_STA_REC);
    return (size_t)n * WIRE_STA_REC;
}

static void op_trac(void* ctx, const uint8_t mac[6])
{
    fake_t* f = ctx;
    memcpy(f->track_mac, mac, 6);
    f->tracking = 1;
    f->rssi_seq = 0;
}

static void op_tras(void* ctx)
{
    fake_t* f = ctx;
    f->tracking = 0;
}

static bool op_rssi(void* ctx, uint8_t body[LINK_RSSI_LEN])
{
    fake_t* f = ctx;
    if (!f->tracking) return false;
    memset(body, 0, LINK_RSSI_LEN);
    memcpy(body, "RSSI", 4);
    body[WIRE_RSSI_DBM] = (uint8_t)(-75 + f->rssi_seq * 4);
    memcpy(body + WIRE_RSSI_MAC, f->track_mac, 6);
    body[WIRE_RSSI_AGE] = 2; /* 0.2s */
    body[WIRE_RSSI_CHAN] = 36;
    body[WIRE_RSSI_FLAGS] = WIRE_TRK_F_5 | WIRE_TRK_F_FRESH | WIRE_TRK_F_ROAM;
    uint16_t pkts = (uint16_t)(f->rssi_seq + 1);
    body[WIRE_RSSI_PKTS] = (uint8_t)(pkts & 0xFFu);
    body[WIRE_RSSI_PKTS + 1u] = (uint8_t)(pkts >> 8);
    f->rssi_seq++;
    return true;
}

static const link_ops_t g_ops = {
    .ctx = &g_fake,
    .survey_start = op_start,
    .survey_stat = op_stat,
    .page_ap = op_page_ap,
    .page_sta = op_page_sta,
    .trac = op_trac,
    .tras = op_tras,
    .rssi = op_rssi,
};

typedef struct {
    int crc_ok;
    int is_ack;
    int ack_ok;
    uint8_t type;
    uint8_t status;
    uint16_t len;
    const uint8_t* payload;
} view_t;

static view_t parse_buf(const uint8_t* buf)
{
    view_t v;
    memset(&v, 0, sizeof(v));
    v.len = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
    v.type = buf[2];
    size_t raw = 5u + v.len;
    uint16_t got = (uint16_t)buf[raw - 2] | ((uint16_t)buf[raw - 1] << 8);
    v.crc_ok = got == link_crc16(buf + 2, (size_t)v.len + 1u);
    v.payload = v.len > 0 ? buf + 3 : NULL;
    v.is_ack = v.type == LINK_TYPE_ACK;
    if (v.is_ack && v.len >= 1 && v.payload != NULL) {
        v.status = v.payload[0];
        v.ack_ok = v.status == LINK_ACK_OK;
    }
    return v;
}

static view_t xfer(const uint8_t* payload, uint16_t len)
{
    uint8_t mosi[576];
    memset(mosi, 0, sizeof(mosi));
    link_frame_write(mosi, LINK_TYPE_CMD, payload, len);
    memcpy(g_miso, g_slave, sizeof(g_miso));
    link_on_frame(mosi, sizeof(mosi), g_slave, sizeof(g_slave), &g_ops);
    return parse_buf(g_miso);
}

static view_t request(const uint8_t* payload, uint16_t len)
{
    (void)xfer(payload, len);
    return xfer(NULL, 0);
}

int main(void)
{
    expect(link_self_check(), "vectors");
    memset(g_slave, 0, sizeof(g_slave));
    link_frame_write(g_slave, LINK_TYPE_ACK, NULL, 0);

    /* 1. Ping */
    uint8_t cmd[16];
    view_t first = xfer(NULL, 0);
    expect(first.crc_ok && first.is_ack && first.len == 0, "empty ack");
    wire_cmd_ping(cmd);
    view_t pong = request(cmd, 4);
    expect(pong.crc_ok && pong.is_ack && pong.ack_ok, "ping ack 00");

    /* 2. STAT + 48-byte AP pages + 32-byte dual-band STA pages */
    seed_fake();
    wire_cmd_stat(cmd);
    view_t stv = request(cmd, 4);
    wire_stat_t st;
    expect(stv.crc_ok && !stv.is_ack && wire_stat_parse(stv.payload, stv.len, &st), "stat parse");
    expect(st.ap_count == 14 && st.sta_count == 2 && st.rev == 7, "stat values");

    wire_cmd_page(cmd, 0);
    view_t p1 = request(cmd, 6);
    expect(p1.crc_ok && p1.type == LINK_TYPE_DATA && wire_ap_count(p1.payload, p1.len) == 10, "ap page 1");
    expect((wire_ap_at(p1.payload, 0)[WIRE_AP_FLAGS] & WIRE_AP_F_DUAL) != 0, "ap dual flag");

    wire_cmd_page(cmd, 10);
    view_t p2 = request(cmd, 6);
    expect(p2.crc_ok && p2.type == LINK_TYPE_DATA && wire_ap_count(p2.payload, p2.len) == 4, "ap page 2");

    wire_cmd_spag(cmd, 0);
    view_t sp = request(cmd, 6);
    expect(sp.crc_ok && sp.type == LINK_TYPE_DATA && wire_record_count(sp.payload, sp.len) == 2, "sta page");
    const uint8_t* sta0 = wire_record_at(sp.payload, 0);
    expect((sta0[WIRE_STA_FLAGS] & (WIRE_STA_F_24 | WIRE_STA_F_5)) == (WIRE_STA_F_24 | WIRE_STA_F_5), "sta dual band");

    /* 3. 16-byte RSSI stream + signal loss logic */
    memcpy(cmd, "TRAC", 4);
    memcpy(cmd + 4, g_fake.stas[0], 6);
    view_t r0 = request(cmd, 10);
    expect(r0.crc_ok && !r0.is_ack && r0.len == WIRE_RSSI_LEN, "rssi len 16");
    expect(r0.payload[WIRE_RSSI_CHAN] == 36, "rssi chan");

    wire_track_t trk;
    memset(&trk, 0, sizeof(trk));
    wire_track_note(&trk, true, -55, 2, WIRE_SPEED_FAST);
    expect(trk.valid && !trk.lost && trk.rssi == -55, "track ok");
    wire_track_note(&trk, true, -55, 45, WIRE_SPEED_FAST);
    expect(trk.lost, "track lost at 4.5s");
    wire_track_note(&trk, true, -48, 0, WIRE_SPEED_FAST);
    expect(!trk.lost && trk.rssi == -48, "track recovered");

    /* 4. ARP dedup & wrapping */
    wire_host_t hosts[4];
    uint16_t hn = 0;
    uint8_t m1[6] = {0x02, 1, 2, 3, 4, 5};
    uint8_t ip1[4] = {192, 168, 1, 1};
    uint8_t own[4] = {192, 168, 1, 50};
    expect(wire_arp_upsert(hosts, &hn, 4, m1, ip1, WIRE_ARP_F_GW, own) == 1, "arp insert");
    expect(wire_arp_upsert(hosts, &hn, 4, m1, own, 0, own) == 0, "arp skip own");
    expect(hn == 1 && hosts[0].flags == WIRE_ARP_F_GW, "arp gw kept");
    expect(wire_list_step(0, 3, -1) == 2 && wire_list_step(2, 3, 1) == 0, "list wrap");

    if (g_fail != 0) {
        fprintf(stderr, "%d failed\n", g_fail);
        return 1;
    }
    printf("ALL HOST TESTS PASSED!\n");
    return 0;
}
