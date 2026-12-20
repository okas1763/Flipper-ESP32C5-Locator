#include "wire_client.h"

#include <string.h>

static uint16_t put_tag(uint8_t* dst, const char tag[4]) {
    memcpy(dst, tag, 4);
    return 4;
}

uint16_t wire_cmd_ping(uint8_t* dst) {
    memcpy(dst, "ping", 4);
    return 4;
}

uint16_t wire_cmd_scan(uint8_t* dst, uint8_t flags) {
    uint16_t n = put_tag(dst, "SCAN");
    dst[n++] = flags;
    return n;
}

uint16_t wire_lost_ds(uint8_t speed) {
    if(speed == WIRE_SPEED_FAST) return 45u; /* 4.5 c */
    if(speed == WIRE_SPEED_QUAL) return 110u; /* 11.0 c */
    return 75u; /* 7.5 c */
}

uint16_t wire_lost_s(uint8_t speed) {
    return (uint16_t)((wire_lost_ds(speed) + 5u) / 10u);
}

int8_t wire_smooth(int8_t prev, int8_t sample, uint8_t speed, bool have) {
    if(!have || speed == WIRE_SPEED_FAST) return sample;
    int diff = (int)sample - (int)prev;
    if(diff < 0) diff = -diff;
    /* Быстрый отклик при резком приближении/удалении, чтобы радар не тормозил. */
    if(diff >= 8) return sample;
    if(speed == WIRE_SPEED_QUAL) {
        return (int8_t)(((int)prev * 3 + (int)sample) / 4);
    }
    return (int8_t)(((int)prev + (int)sample) / 2);
}

void wire_track_note(wire_track_t* track, bool fresh, int8_t rssi, uint8_t age_ds, uint8_t speed) {
    if(track == NULL || !fresh) {
        return;
    }
    track->age_ds = age_ds;
    if(age_ds >= wire_lost_ds(speed)) {
        track->lost = true;
        return;
    }
    track->lost = false;
    if((uint8_t)rssi == WIRE_RSSI_NONE) {
        return;
    }
    /* Сглаживание уже выполнено на стороне ESP32-C5 — двойного лага нет. */
    track->rssi = rssi;
    track->valid = true;
}

int wire_arp_upsert(
    wire_host_t* list,
    uint16_t* count,
    uint16_t cap,
    const uint8_t mac[6],
    const uint8_t ip[4],
    uint8_t flags,
    const uint8_t* own_ip) {
    if(list == NULL || count == NULL || mac == NULL || ip == NULL || cap == 0) {
        return 0;
    }
    if((mac[0] & 1u) != 0) {
        return 0;
    }
    bool zero = true;
    for(int i = 0; i < 6; i++) {
        if(mac[i] != 0) {
            zero = false;
            break;
        }
    }
    if(zero || (own_ip != NULL && memcmp(ip, own_ip, 4) == 0)) {
        return 0;
    }
    int mac_i = -1;
    int ip_i = -1;
    for(uint16_t i = 0; i < *count; i++) {
        if(mac_i < 0 && memcmp(list[i].mac, mac, 6) == 0) mac_i = (int)i;
        if(ip_i < 0 && memcmp(list[i].ip, ip, 4) == 0) ip_i = (int)i;
    }
    int slot = mac_i >= 0 ? mac_i : ip_i;
    if(slot < 0) {
        if(*count >= cap) return 0;
        slot = (int)(*count)++;
        memset(&list[slot], 0, sizeof(list[slot]));
    } else if(mac_i >= 0 && ip_i >= 0 && mac_i != ip_i) {
        flags = (uint8_t)(flags | list[mac_i].flags | list[ip_i].flags);
        int drop = mac_i > ip_i ? mac_i : ip_i;
        int keep = mac_i < ip_i ? mac_i : ip_i;
        memmove(
            &list[drop],
            &list[drop + 1],
            (size_t)(*count - (uint16_t)drop - 1u) * sizeof(list[0]));
        (*count)--;
        slot = keep > drop ? keep - 1 : keep;
    }
    memcpy(list[slot].mac, mac, 6);
    memcpy(list[slot].ip, ip, 4);
    list[slot].flags = (uint8_t)(list[slot].flags | flags);
    return 1;
}

uint8_t wire_list_step(uint8_t selected, uint8_t count, int dir) {
    if(count == 0) return 0;
    if(selected >= count) selected = (uint8_t)(count - 1u);
    if(dir < 0) return selected == 0 ? (uint8_t)(count - 1u) : (uint8_t)(selected - 1u);
    return (uint8_t)((selected + 1u) % count);
}

uint16_t wire_cmd_surv(uint8_t* dst, uint8_t flags) {
    uint16_t n = put_tag(dst, "SURV");
    dst[n++] = flags;
    dst[n++] = WIRE_SPEED_MED;
    return n;
}

uint16_t wire_cmd_surv_speed(uint8_t* dst, uint8_t flags, uint8_t speed) {
    uint16_t n = put_tag(dst, "SURV");
    dst[n++] = flags;
    dst[n++] = speed;
    return n;
}

uint16_t wire_cmd_rate(uint8_t* dst, uint8_t speed) {
    uint16_t n = put_tag(dst, "RATE");
    dst[n++] = speed;
    return n;
}

uint16_t wire_cmd_slst(uint8_t* dst, const uint8_t bssid[6]) {
    uint16_t n = put_tag(dst, "SLST");
    memcpy(dst + n, bssid, 6);
    return (uint16_t)(n + 6u);
}

uint16_t wire_cmd_slnd(uint8_t* dst) {
    return put_tag(dst, "SLND");
}

uint16_t wire_cmd_text(uint8_t* dst, const char tag[4], const uint8_t* data, uint8_t n) {
    uint16_t len = put_tag(dst, tag);
    dst[len++] = n;
    if(n > 0 && data != NULL) {
        memcpy(dst + len, data, n);
        len = (uint16_t)(len + n);
    }
    return len;
}

uint16_t wire_cmd_arpw(uint8_t* dst) {
    return put_tag(dst, "ARPW");
}

uint16_t wire_cmd_arps(uint8_t* dst) {
    return put_tag(dst, "ARPS");
}

uint16_t wire_cmd_arpg(uint8_t* dst, uint16_t offset) {
    uint16_t n = put_tag(dst, "ARPG");
    dst[n++] = (uint8_t)(offset & 0xFFu);
    dst[n++] = (uint8_t)(offset >> 8);
    return n;
}

bool wire_join_parse(const uint8_t* payload, uint16_t length, uint8_t* state) {
    if(payload == NULL || state == NULL || length < 1 || payload[0] > WIRE_JOIN_NOAP) {
        return false;
    }
    if(length >= 4 && memcmp(payload, "STAT", 4) == 0) {
        return false;
    }
    *state = payload[0];
    return true;
}

bool wire_arp_parse(
    const uint8_t* payload,
    uint16_t length,
    uint8_t* state,
    uint16_t* done,
    uint16_t* total,
    uint16_t* found) {
    if(payload == NULL || length < 12 || memcmp(payload, "ARPS", 4) != 0) {
        return false;
    }
    if(state != NULL) *state = payload[4];
    if(done != NULL) *done = (uint16_t)payload[6] | ((uint16_t)payload[7] << 8);
    if(total != NULL) *total = (uint16_t)payload[8] | ((uint16_t)payload[9] << 8);
    if(found != NULL) *found = (uint16_t)payload[10] | ((uint16_t)payload[11] << 8);
    return true;
}

uint16_t wire_cmd_stat(uint8_t* dst) {
    return put_tag(dst, "STAT");
}

uint16_t wire_cmd_page(uint8_t* dst, uint16_t offset) {
    uint16_t n = put_tag(dst, "PAGE");
    dst[n++] = (uint8_t)(offset & 0xFFu);
    dst[n++] = (uint8_t)(offset >> 8);
    return n;
}

uint16_t wire_cmd_spag(uint8_t* dst, uint16_t offset) {
    uint16_t n = put_tag(dst, "SPAG");
    dst[n++] = (uint8_t)(offset & 0xFFu);
    dst[n++] = (uint8_t)(offset >> 8);
    return n;
}

uint16_t wire_cmd_cncl(uint8_t* dst) {
    return put_tag(dst, "CNCL");
}

bool wire_stat_parse(const uint8_t* payload, uint16_t length, wire_stat_t* out) {
    if(payload == NULL || out == NULL || length < WIRE_STAT_LEN) {
        return false;
    }
    if(memcmp(payload, "STAT", 4) != 0) {
        return false;
    }
    out->state = payload[WIRE_STAT_STATE];
    out->bands = payload[WIRE_STAT_BANDS];
    out->done = payload[WIRE_STAT_DONE];
    out->total = payload[WIRE_STAT_TOTAL];
    out->ap_count = (uint16_t)payload[WIRE_STAT_AP] | ((uint16_t)payload[WIRE_STAT_AP + 1] << 8);
    out->sta_count = (uint16_t)payload[WIRE_STAT_STA] | ((uint16_t)payload[WIRE_STAT_STA + 1] << 8);
    out->rev = payload[WIRE_STAT_REV];
    return true;
}

int wire_record_count_sz(const uint8_t* payload, uint16_t length, uint16_t rec_size) {
    if(payload == NULL || rec_size == 0 || length < rec_size || (length % rec_size) != 0) {
        return -1;
    }
    if(length >= 4 && (memcmp(payload, "APL0", 4) == 0 || memcmp(payload, "STL0", 4) == 0 ||
                       memcmp(payload, "STAT", 4) == 0)) {
        return -1;
    }
    return (int)(length / rec_size);
}

const uint8_t* wire_record_at_sz(const uint8_t* payload, int index, uint16_t rec_size) {
    if(payload == NULL || index < 0 || rec_size == 0) {
        return NULL;
    }
    return payload + (size_t)index * rec_size;
}

int wire_record_count(const uint8_t* payload, uint16_t length) {
    return wire_record_count_sz(payload, length, WIRE_STA_REC);
}

const uint8_t* wire_record_at(const uint8_t* payload, int index) {
    return wire_record_at_sz(payload, index, WIRE_STA_REC);
}

int wire_ap_count(const uint8_t* payload, uint16_t length) {
    return wire_record_count_sz(payload, length, WIRE_AP_REC);
}

const uint8_t* wire_ap_at(const uint8_t* payload, int index) {
    return wire_record_at_sz(payload, index, WIRE_AP_REC);
}

uint16_t wire_cmd_bles(uint8_t* dst) {
    return put_tag(dst, "BLES");
}

uint16_t wire_cmd_blee(uint8_t* dst) {
    return put_tag(dst, "BLEE");
}

uint16_t wire_cmd_blst(uint8_t* dst) {
    return put_tag(dst, "BLST");
}

uint16_t wire_cmd_blpg(uint8_t* dst, uint16_t offset) {
    uint16_t n = put_tag(dst, "BLPG");
    dst[n++] = (uint8_t)(offset & 0xFFu);
    dst[n++] = (uint8_t)(offset >> 8);
    return n;
}

uint16_t wire_cmd_bltr(uint8_t* dst, const uint8_t mac[6]) {
    uint16_t n = put_tag(dst, "BLTR");
    memcpy(dst + n, mac, 6);
    return (uint16_t)(n + 6u);
}

uint16_t wire_cmd_zigs(uint8_t* dst, uint8_t channel) {
    uint16_t n = put_tag(dst, "ZIGS");
    dst[n++] = channel;
    return n;
}

uint16_t wire_cmd_zige(uint8_t* dst) {
    return put_tag(dst, "ZIGE");
}

uint16_t wire_cmd_zgst(uint8_t* dst) {
    return put_tag(dst, "ZGST");
}

uint16_t wire_cmd_zgpg(uint8_t* dst, uint16_t offset) {
    uint16_t n = put_tag(dst, "ZGPG");
    dst[n++] = (uint8_t)(offset & 0xFFu);
    dst[n++] = (uint8_t)(offset >> 8);
    return n;
}

uint16_t wire_cmd_zgtr(
    uint8_t* dst,
    uint8_t channel,
    uint16_t pan_id,
    uint16_t short_addr,
    const uint8_t id6[6]) {
    uint16_t n = put_tag(dst, "ZGTR");
    dst[n++] = channel;
    dst[n++] = (uint8_t)(pan_id & 0xFFu);
    dst[n++] = (uint8_t)(pan_id >> 8);
    dst[n++] = (uint8_t)(short_addr & 0xFFu);
    dst[n++] = (uint8_t)(short_addr >> 8);
    memcpy(dst + n, id6, 6);
    return (uint16_t)(n + 6u);
}

uint16_t wire_cmd_fsap(
    uint8_t* dst,
    uint8_t band,
    const char* ssid,
    const char* pass) {
    uint16_t n = put_tag(dst, "FSAP");
    dst[n++] = band;
    uint8_t sl = 0;
    if(ssid != NULL) {
        size_t l = strlen(ssid);
        sl = l > 32u ? 32u : (uint8_t)l;
    }
    dst[n++] = sl;
    if(sl > 0) {
        memcpy(dst + n, ssid, sl);
        n = (uint16_t)(n + sl);
    }
    uint8_t pl = 0;
    if(pass != NULL) {
        size_t l = strlen(pass);
        pl = l > 63u ? 63u : (uint8_t)l;
    }
    dst[n++] = pl;
    if(pl > 0) {
        memcpy(dst + n, pass, pl);
        n = (uint16_t)(n + pl);
    }
    return n;
}

uint16_t wire_cmd_fstp(uint8_t* dst) {
    return put_tag(dst, "FSTP");
}

uint16_t wire_cmd_fsts(uint8_t* dst) {
    return put_tag(dst, "FSTS");
}

uint16_t wire_cmd_fjob(uint8_t* dst) {
    return put_tag(dst, "FJOB");
}
