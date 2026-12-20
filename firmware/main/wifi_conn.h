#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool wifi_conn_init(void);
bool wifi_conn_ready(void);
int wifi_conn_set_ssid(const char *s, uint8_t n);
int wifi_conn_set_pass(const char *s, uint8_t n);
int wifi_conn_connect(void);
int wifi_conn_disconnect(void);
bool wifi_conn_has_ip(void);
bool wifi_conn_radio_idle(void);
void wifi_conn_read(uint8_t *state, uint8_t *reason);
bool wifi_conn_read_ip(uint8_t ip[4]);
void wifi_arp_start(void);
void wifi_arp_stat(uint8_t *state, uint16_t *done, uint16_t *total, uint16_t *found);
size_t wifi_arp_page(uint16_t offset, uint8_t *dst, size_t cap);
