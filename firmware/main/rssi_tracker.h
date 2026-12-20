#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "link_cmd.h"

bool rssi_tracker_init(void);
void rssi_tracker_on_ta(const uint8_t *addr2, int8_t rssi, uint8_t channel);
int rssi_tracker_start(const uint8_t mac[6]);
void rssi_tracker_stop(void);
bool rssi_tracker_active(void);
void rssi_tracker_set_speed(uint8_t speed);
bool rssi_tracker_pack(uint8_t body[LINK_RSSI_LEN]);
void rssi_tracker_retune(void);
/* Проверка роуминга цели между 2.4 и 5 ГГц (вызывается из survey_task). */
void rssi_tracker_service_roam(void);
