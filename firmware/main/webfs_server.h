#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wire_client.h"

void webfs_init(void);
bool webfs_start(uint8_t band, const char *ssid, const char *pass);
void webfs_stop(void);
bool webfs_is_running(void);
void webfs_get_status(uint8_t out[WIRE_FSTS_LEN]);

/* Вызывается из SPI-задачи по командам FJOB и FRSP (без блокировок!) */
size_t webfs_poll_job(uint8_t *dst, size_t cap);
void webfs_submit_resp(const uint8_t *data, size_t len);
