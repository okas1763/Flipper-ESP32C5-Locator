#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link_cmd.h"

bool zigbee_scan_init(void);
void zigbee_scan_start(uint8_t channel);
void zigbee_scan_stop(void);
bool zigbee_scan_is_running(void);
void zigbee_scan_stat(uint8_t *running, uint8_t *cur_ch, uint8_t *rev, uint16_t *count, uint16_t *pkts);
size_t zigbee_scan_page(uint16_t offset, uint8_t *dst, size_t cap);

void zigbee_track_start(uint8_t channel, uint16_t pan_id, uint16_t short_addr, const uint8_t id6[6]);
void zigbee_track_stop(void);
bool zigbee_track_active(void);
bool zigbee_track_pack(uint8_t body[LINK_RSSI_LEN]);
