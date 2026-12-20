#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link_cmd.h"

typedef struct {
    uint8_t channel;
    uint8_t second;
    uint8_t bw;
} wifi_radio_cfg_t;

bool wifi_scan_init(void);

void wifi_survey_start(uint8_t flags, uint8_t speed);
void wifi_survey_set_speed(uint8_t speed);
void wifi_survey_listen(const uint8_t bssid[6]);
void wifi_survey_listen_stop(void);
bool wifi_survey_is_listening(void);
void wifi_survey_cancel(void);
void wifi_survey_pause_for_track(void);
void wifi_survey_release_track(void);
void wifi_survey_wake(void);

void wifi_survey_stat(link_stat_t *out);
size_t wifi_survey_page_ap(uint16_t offset, uint8_t *dst, size_t cap);
size_t wifi_survey_page_sta(uint16_t offset, uint8_t *dst, size_t cap);
size_t wifi_survey_scan_cache(uint8_t flags, uint8_t *dst, size_t cap);
size_t wifi_survey_stas_cache(const uint8_t bssid[6], uint8_t *dst, size_t cap);

void wifi_scan_promisc_set(bool on);
bool wifi_scan_find_radio(const uint8_t mac[6], uint8_t *channel, uint8_t *second, uint8_t *bw);
/* Находит основной и (если сеть двухдиапазонная) альтернативный канал для цели. */
bool wifi_scan_find_radio_pair(const uint8_t mac[6], wifi_radio_cfg_t *primary, wifi_radio_cfg_t *alt, bool *has_alt);
int wifi_radio_tune(uint8_t channel);
int wifi_radio_apply(uint8_t channel, uint8_t second, uint8_t bw);

uint16_t wifi_band24_mask(void);
uint32_t wifi_band5_mask(void);
