#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link_cmd.h"

bool ble_scan_init(void);
void ble_scan_start(void);
void ble_scan_stop(void);
bool ble_scan_is_running(void);
void ble_scan_stat(uint8_t *running, uint8_t *rev, uint16_t *count, uint16_t *pkts);
size_t ble_scan_page(uint16_t offset, uint8_t *dst, size_t cap);

void ble_track_start(const uint8_t mac[6]);
void ble_track_stop(void);
bool ble_track_active(void);
bool ble_track_pack(uint8_t body[LINK_RSSI_LEN]);
