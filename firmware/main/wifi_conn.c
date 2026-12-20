#include "wifi_conn.h"

#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/etharp.h"
#include "lwip/ip4_addr.h"
#include "rssi_tracker.h"
#include "wifi_scan.h"
#include "wire_client.h"

static const char *TAG = "wifi";

#define WIFI_SSID_MAX 32u
#define WIFI_PASS_MAX 63u
#define WIFI_WPA_MIN  8u

#define WSTA_IDLE       0u
#define WSTA_CONNECTING 1u
#define WSTA_UP         2u
#define WSTA_FAIL       3u

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_ready;
static uint8_t s_state = WSTA_IDLE;
static uint8_t s_reason;
static uint8_t s_ip[4];
static bool s_have_ip;
static bool s_user_disc;
static void arp_task(void *arg);
static TaskHandle_t s_arp_task;
static char s_ssid[WIFI_SSID_MAX + 1];
static uint8_t s_ssid_len;
static char s_pass[WIFI_PASS_MAX + 1];
static uint8_t s_pass_len;

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *ev = data;
        uint8_t reason = 0;
        portENTER_CRITICAL(&s_lock);
        s_have_ip = false;
        memset(s_ip, 0, sizeof s_ip);
        if (s_user_disc) {
            s_state = WSTA_IDLE;
            s_reason = 0;
            s_user_disc = false;
        } else {
            reason = (uint8_t)(ev->reason & 0xff);
            s_reason = reason;
            s_state = WSTA_FAIL;
        }
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "sta down reason=%u", (unsigned)ev->reason);
        return;
    }
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        uint8_t ip[4];
        ip[0] = esp_ip4_addr1(&ev->ip_info.ip);
        ip[1] = esp_ip4_addr2(&ev->ip_info.ip);
        ip[2] = esp_ip4_addr3(&ev->ip_info.ip);
        ip[3] = esp_ip4_addr4(&ev->ip_info.ip);
        portENTER_CRITICAL(&s_lock);
        memcpy(s_ip, ip, 4);
        s_have_ip = true;
        s_state = WSTA_UP;
        s_reason = 0;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "sta ip %u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    }
}

bool wifi_conn_init(void)
{
    if (esp_netif_init() != ESP_OK) {
        ESP_LOGE(TAG, "netif");
        return false;
    }
    if (esp_event_loop_create_default() != ESP_OK) {
        ESP_LOGE(TAG, "event loop");
        return false;
    }
    if (esp_netif_create_default_wifi_sta() == NULL) {
        ESP_LOGE(TAG, "sta netif");
        return false;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&cfg) != ESP_OK) {
        ESP_LOGE(TAG, "wifi init");
        return false;
    }
    if (esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL) != ESP_OK ||
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "handlers");
        return false;
    }
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK) {
        ESP_LOGE(TAG, "mode");
        return false;
    }

    wifi_country_t country = {
        .cc = "01",
        .schan = 1,
        .nchan = 13,
        .max_tx_power = 20,
        .policy = WIFI_COUNTRY_POLICY_MANUAL,
        .wifi_5g_channel_mask = wifi_band5_mask(),
    };
    if (esp_wifi_set_country(&country) != ESP_OK) {
        ESP_LOGE(TAG, "country");
    }
    if (esp_wifi_start() != ESP_OK) {
        ESP_LOGE(TAG, "start");
        return false;
    }
    if (esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO) != ESP_OK) {
        ESP_LOGE(TAG, "band mode");
    }
    if (esp_wifi_set_ps(WIFI_PS_NONE) != ESP_OK) {
        ESP_LOGE(TAG, "power save");
    }
    if (esp_wifi_set_max_tx_power(80) != ESP_OK) {
        ESP_LOGE(TAG, "tx power");
    }
    s_ready = true;
    if (s_arp_task == NULL && xTaskCreate(arp_task, "arp", 4096, NULL, 3, &s_arp_task) != pdPASS) {
        s_arp_task = NULL;
        ESP_LOGE(TAG, "arp task");
    }
    ESP_LOGI(TAG, "sta ready, 2.4G (1-13) + 5G (36-165)");
    return true;
}

bool wifi_conn_ready(void)
{
    return s_ready;
}

int wifi_conn_set_ssid(const char *s, uint8_t n)
{
    if (!s_ready || s == NULL || n < 1 || n > WIFI_SSID_MAX) {
        return s_ready ? 1 : 3;
    }
    portENTER_CRITICAL(&s_lock);
    memset(s_ssid, 0, sizeof s_ssid);
    memcpy(s_ssid, s, n);
    s_ssid_len = n;
    portEXIT_CRITICAL(&s_lock);
    return 0;
}

int wifi_conn_set_pass(const char *s, uint8_t n)
{
    if (!s_ready || (n != 0 && (s == NULL || n < WIFI_WPA_MIN || n > WIFI_PASS_MAX))) {
        return s_ready ? 1 : 3;
    }
    portENTER_CRITICAL(&s_lock);
    memset(s_pass, 0, sizeof s_pass);
    if (n != 0) {
        memcpy(s_pass, s, n);
    }
    s_pass_len = n;
    portEXIT_CRITICAL(&s_lock);
    return 0;
}

int wifi_conn_connect(void)
{
    if (!s_ready) {
        return 3;
    }
    char ssid[WIFI_SSID_MAX + 1];
    char pass[WIFI_PASS_MAX + 1];
    uint8_t ssid_len;
    uint8_t pass_len;
    portENTER_CRITICAL(&s_lock);
    if (s_ssid_len == 0) {
        portEXIT_CRITICAL(&s_lock);
        return 1;
    }
    memcpy(ssid, s_ssid, sizeof ssid);
    memcpy(pass, s_pass, sizeof pass);
    ssid_len = s_ssid_len;
    pass_len = s_pass_len;
    s_user_disc = false;
    s_state = WSTA_CONNECTING;
    s_have_ip = false;
    memset(s_ip, 0, sizeof s_ip);
    portEXIT_CRITICAL(&s_lock);

    rssi_tracker_stop();
    wifi_scan_promisc_set(false);

    wifi_config_t cfg = { 0 };
    memcpy(cfg.sta.ssid, ssid, ssid_len);
    if (pass_len != 0) {
        memcpy(cfg.sta.password, pass, pass_len);
    }
    cfg.sta.threshold.authmode = pass_len ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.required = false;

    if (esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_OK) {
        portENTER_CRITICAL(&s_lock);
        s_state = WSTA_FAIL;
        portEXIT_CRITICAL(&s_lock);
        return 3;
    }
    esp_wifi_disconnect();
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "connect %s", esp_err_to_name(err));
        portENTER_CRITICAL(&s_lock);
        s_state = WSTA_FAIL;
        portEXIT_CRITICAL(&s_lock);
        return 3;
    }
    return 0;
}

int wifi_conn_disconnect(void)
{
    if (!s_ready) {
        return 3;
    }
    portENTER_CRITICAL(&s_lock);
    s_user_disc = true;
    portEXIT_CRITICAL(&s_lock);
    esp_err_t err = esp_wifi_disconnect();
    if (err == ESP_ERR_WIFI_NOT_CONNECT || err == ESP_ERR_WIFI_NOT_STARTED) {
        portENTER_CRITICAL(&s_lock);
        s_state = WSTA_IDLE;
        s_reason = 0;
        s_user_disc = false;
        s_have_ip = false;
        memset(s_ip, 0, sizeof s_ip);
        portEXIT_CRITICAL(&s_lock);
        return 0;
    }
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_lock);
        s_user_disc = false;
        portEXIT_CRITICAL(&s_lock);
        return 3;
    }
    return 0;
}

bool wifi_conn_has_ip(void)
{
    bool have;
    portENTER_CRITICAL(&s_lock);
    have = s_have_ip;
    portEXIT_CRITICAL(&s_lock);
    return have;
}

static uint8_t join_public(uint8_t state, uint8_t reason)
{
    if (state != WSTA_FAIL) {
        return state;
    }
    if (reason == WIFI_REASON_NO_AP_FOUND || reason == WIFI_REASON_BEACON_TIMEOUT) {
        return WIRE_JOIN_NOAP;
    }
    if (reason == WIFI_REASON_AUTH_FAIL || reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
        reason == WIFI_REASON_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_AUTH_EXPIRE ||
        reason == WIFI_REASON_MIC_FAILURE) {
        return WIRE_JOIN_AUTH;
    }
    return WIRE_JOIN_FAIL;
}

void wifi_conn_read(uint8_t *state, uint8_t *reason)
{
    uint8_t st;
    uint8_t why;
    portENTER_CRITICAL(&s_lock);
    st = s_ready ? s_state : WSTA_FAIL;
    why = s_reason;
    portEXIT_CRITICAL(&s_lock);
    if (state != NULL) {
        *state = join_public(st, why);
    }
    if (reason != NULL) {
        *reason = why;
    }
}

bool wifi_conn_read_ip(uint8_t ip[4])
{
    bool have;
    portENTER_CRITICAL(&s_lock);
    have = s_have_ip;
    if (have && ip != NULL) {
        memcpy(ip, s_ip, 4);
    }
    portEXIT_CRITICAL(&s_lock);
    return have;
}

#define ARP_MAX   64u
#define ARP_BATCH 6u
static wire_host_t s_hosts[ARP_MAX];
static uint16_t s_arp_n;
static uint16_t s_arp_done;
static uint16_t s_arp_total;
static uint8_t s_arp_state;
static volatile uint32_t s_arp_job;

static void ip_bytes(uint32_t host, uint8_t out[4])
{
    out[0] = (uint8_t)((host >> 24) & 0xFFu);
    out[1] = (uint8_t)((host >> 16) & 0xFFu);
    out[2] = (uint8_t)((host >> 8) & 0xFFu);
    out[3] = (uint8_t)(host & 0xFFu);
}

static void arp_harvest(struct netif *lw, const uint8_t own[4], const uint8_t gw[4])
{
    wire_host_t batch[32];
    uint16_t n = 0;
    bool gw_set = gw[0] != 0 || gw[1] != 0 || gw[2] != 0 || gw[3] != 0;
    for (size_t i = 0; i < 32; i++) {
        ip4_addr_t *ip = NULL;
        struct netif *nif = NULL;
        struct eth_addr *eth = NULL;
        if (!etharp_get_entry(i, &ip, &nif, &eth) || eth == NULL || ip == NULL || nif != lw) {
            continue;
        }
        uint8_t addr[4];
        ip_bytes(lwip_ntohl(ip->addr), addr);
        uint8_t flags = (gw_set && memcmp(addr, gw, 4) == 0) ? WIRE_ARP_F_GW : 0;
        (void)wire_arp_upsert(batch, &n, 32, eth->addr, addr, flags, own);
    }
    portENTER_CRITICAL(&s_lock);
    for (uint16_t i = 0; i < n; i++) {
        (void)wire_arp_upsert(s_hosts, &s_arp_n, ARP_MAX, batch[i].mac, batch[i].ip, batch[i].flags, own);
    }
    portEXIT_CRITICAL(&s_lock);
}

static void arp_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint32_t job = s_arp_job;
        esp_netif_ip_info_t info;
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        struct netif *lw = netif != NULL ? (struct netif *)esp_netif_get_netif_impl(netif) : NULL;
        if (netif == NULL || lw == NULL || esp_netif_get_ip_info(netif, &info) != ESP_OK ||
            info.ip.addr == 0) {
            s_arp_state = 2;
            continue;
        }
        uint32_t ip = lwip_ntohl(info.ip.addr);
        uint32_t mask = lwip_ntohl(info.netmask.addr);
        uint32_t gw = lwip_ntohl(info.gw.addr);
        if (mask == 0) {
            mask = 0xFFFFFF00u;
        }
        uint32_t prefix = ip & mask;
        uint32_t hosts = (~mask) & 0xFFFFFFFFu;
        if (hosts > 254u) {
            prefix = ip & 0xFFFFFF00u;
            hosts = 254u;
        }
        uint8_t own[4];
        uint8_t gw_b[4];
        ip_bytes(ip, own);
        ip_bytes(gw, gw_b);
        portENTER_CRITICAL(&s_lock);
        s_arp_total = (uint16_t)hosts;
        s_arp_done = 0;
        s_arp_n = 0;
        s_arp_state = 1;
        portEXIT_CRITICAL(&s_lock);

        int batch = 0;
        for (uint32_t host = 1; host <= hosts; host++) {
            if (job != s_arp_job) {
                break;
            }
            uint32_t probe = prefix | host;
            uint8_t last = (uint8_t)(probe & 0xFFu);
            if (probe == ip || last == 0 || last == 255) {
                portENTER_CRITICAL(&s_lock);
                s_arp_done++;
                portEXIT_CRITICAL(&s_lock);
                continue;
            }
            ip4_addr_t dest;
            dest.addr = lwip_htonl(probe);
            etharp_request(lw, &dest);
            batch++;
            vTaskDelay(pdMS_TO_TICKS(batch >= ARP_BATCH || host == hosts ? 85 : 5));
            if (batch >= ARP_BATCH || host == hosts) {
                arp_harvest(lw, own, gw_b);
                batch = 0;
            }
            portENTER_CRITICAL(&s_lock);
            s_arp_done++;
            portEXIT_CRITICAL(&s_lock);
        }
        if (job == s_arp_job) {
            arp_harvest(lw, own, gw_b);
            s_arp_state = 2;
        }
    }
}

void wifi_arp_start(void)
{
    if (!wifi_conn_has_ip()) {
        s_arp_state = 2;
        s_arp_total = 0;
        s_arp_done = 0;
        s_arp_n = 0;
        return;
    }
    s_arp_state = 1;
    s_arp_done = 0;
    s_arp_n = 0;
    s_arp_total = 254;
    s_arp_job++;
    if (s_arp_task != NULL) {
        xTaskNotifyGive(s_arp_task);
    }
}

void wifi_arp_stat(uint8_t *state, uint16_t *done, uint16_t *total, uint16_t *found)
{
    if (state != NULL) *state = s_arp_state;
    if (done != NULL) *done = s_arp_done;
    if (total != NULL) *total = s_arp_total;
    if (found != NULL) *found = s_arp_n;
}

size_t wifi_arp_page(uint16_t offset, uint8_t *dst, size_t cap)
{
    if (dst == NULL || cap < 32) {
        return 0;
    }
    portENTER_CRITICAL(&s_lock);
    if (offset >= s_arp_n) {
        portEXIT_CRITICAL(&s_lock);
        return 0;
    }
    uint16_t n = (uint16_t)(cap / 32u);
    if (n > 16) n = 16;
    if ((uint32_t)offset + n > s_arp_n) {
        n = (uint16_t)(s_arp_n - offset);
    }
    for (uint16_t i = 0; i < n; i++) {
        uint8_t *rec = dst + (size_t)i * 32u;
        memset(rec, 0, 32);
        memcpy(rec, s_hosts[offset + i].mac, 6);
        memcpy(rec + WIRE_ARP_IP, s_hosts[offset + i].ip, 4);
        rec[WIRE_ARP_FLAG] = s_hosts[offset + i].flags;
    }
    portEXIT_CRITICAL(&s_lock);
    return (size_t)n * 32u;
}

bool wifi_conn_radio_idle(void)
{
    uint8_t state;
    portENTER_CRITICAL(&s_lock);
    state = s_state;
    portEXIT_CRITICAL(&s_lock);
    return state == WSTA_IDLE || state == WSTA_FAIL;
}
