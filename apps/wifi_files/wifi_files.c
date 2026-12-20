#include "wire_client.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_random.h>
#include <furi_hal_spi.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <power/power_service/power.h>
#include <storage/storage.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const uint8_t u8g2_font_haxrcorp4089_t_cyrillic[];

#define TAG "WiFiFiles"

#define WF_TYPE_CMD  0x01u
#define WF_TYPE_DATA 0x02u
#define WF_TYPE_ACK  0x03u
#define WF_ACK_OK    0x00u
#define WF_WIRE_MAX  520u
#define WF_READY_MS  400u

#define WF_AP_SSID     "Flipper-C5"
#define WF_AP_PASS_LEN 10u

typedef struct {
    bool linked;
    bool booting;
    bool ap_running;
    uint8_t band; /* 0 = 5 ГГц, 1 = 2.4 ГГц */
    uint8_t channel;
    uint8_t clients;
    uint32_t rx_kb;
    uint32_t tx_kb;
    char ap_pass[16];
    char status[44];
} WfViewModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* vd;
    View* main_view;
    Power* power;
    Storage* storage;
    File* open_file;
    FuriThread* worker;

    bool otg_was_on;
    volatile bool quit;
    volatile bool want_running;
    volatile bool want_restart;
    volatile uint8_t want_band; /* 0 = 5 ГГц, 1 = 2.4 ГГц */

    bool linked;
    bool booting;
    bool ap_running;
    uint8_t band;
    uint8_t channel;
    uint8_t clients;
    uint32_t rx_kb;
    uint32_t tx_kb;
    char ap_pass[16];
    char status[44];

    uint8_t spi_tx[WF_WIRE_MAX];
    uint8_t spi_rx[WF_WIRE_MAX];
} WfApp;

typedef struct {
    bool clocked;
    bool spi_ok;
    bool is_ack;
    bool ack_ok;
    uint8_t type;
    uint16_t length;
    uint8_t status;
    const uint8_t* payload;
} WfXfer;

/* --- SPI транспорт ESP Link --- */

static uint16_t wf_crc16(const uint8_t* data, size_t len) {
    uint16_t crc = 0xFFFFu;
    for(size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for(uint8_t bit = 0; bit < 8; bit++) {
            if((crc & 0x8000u) != 0) crc = (uint16_t)((crc << 1) ^ 0x1021u);
            else crc = (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static size_t wf_pack(uint8_t* frame, uint8_t type, const uint8_t* payload, uint16_t length) {
    frame[0] = (uint8_t)(length & 0xFFu);
    frame[1] = (uint8_t)((length >> 8) & 0xFFu);
    frame[2] = type;
    if(length > 0 && payload != NULL) memcpy(&frame[3], payload, length);
    uint16_t crc = wf_crc16(&frame[2], (size_t)length + 1u);
    frame[3u + length] = (uint8_t)(crc & 0xFFu);
    frame[4u + length] = (uint8_t)((crc >> 8) & 0xFFu);
    return (size_t)length + 5u;
}

static bool wf_wait_ready(uint32_t timeout_ms) {
    for(uint8_t i = 0; i < 20; i++) {
        if(furi_hal_gpio_read(&gpio_ext_pb2)) return true;
        furi_delay_us(100);
    }
    uint32_t start = furi_get_tick();
    uint32_t limit = furi_ms_to_ticks(timeout_ms);
    while(!furi_hal_gpio_read(&gpio_ext_pb2)) {
        if((furi_get_tick() - start) >= limit) return false;
        furi_delay_ms(1);
    }
    return true;
}

static WfXfer wf_xfer(WfApp* app, const uint8_t* payload, uint16_t length, bool wait_rdy, uint32_t ms) {
    WfXfer res;
    memset(&res, 0, sizeof(res));
    if(wait_rdy && !wf_wait_ready(ms)) return res;

    memset(app->spi_tx, 0, sizeof(app->spi_tx));
    memset(app->spi_rx, 0, sizeof(app->spi_rx));
    size_t logical = wf_pack(app->spi_tx, WF_TYPE_CMD, payload, length);
    if(logical == 0 || logical > 517u) {
        res.clocked = true;
        return res;
    }

    const FuriHalSpiBusHandle* h = &furi_hal_spi_bus_handle_external;
    furi_hal_spi_acquire(h);
    furi_delay_us(2);
    bool ok = furi_hal_spi_bus_trx(h, app->spi_tx, app->spi_rx, 2, 100);

    uint16_t rx_len = (uint16_t)app->spi_rx[0] | ((uint16_t)app->spi_rx[1] << 8);
    bool rx_len_ok = rx_len <= 512u;
    size_t their = rx_len_ok ? (size_t)rx_len + 5u : 0u;
    size_t need = logical > their ? logical : their;
    size_t wire = (need + 3u) & ~3u;
    if(wire < 4u) wire = 4u;
    if(wire > WF_WIRE_MAX) wire = WF_WIRE_MAX;

    if(ok && wire > 2u) {
        ok = furi_hal_spi_bus_trx(h, app->spi_tx + 2, app->spi_rx + 2, wire - 2u, 100) && ok;
    }
    furi_delay_us(2);
    furi_hal_spi_release(h);

    res.clocked = true;
    res.spi_ok = ok;
    if(!ok || !rx_len_ok) return res;

    size_t total = (size_t)rx_len + 5u;
    bool zeros = true;
    for(size_t i = 0; i < total; i++) {
        if(app->spi_rx[i] != 0) {
            zeros = false;
            break;
        }
    }
    if(zeros) return res;

    res.type = app->spi_rx[2];
    res.length = rx_len;
    uint16_t expect = wf_crc16(&app->spi_rx[2], (size_t)rx_len + 1u);
    uint16_t got = (uint16_t)app->spi_rx[3u + rx_len] | ((uint16_t)app->spi_rx[4u + rx_len] << 8);
    if(expect != got) return res;

    res.payload = rx_len > 0 ? &app->spi_rx[3] : NULL;
    if(res.type == WF_TYPE_ACK) {
        res.is_ack = true;
        if(rx_len >= 1 && res.payload != NULL) {
            res.status = res.payload[0];
            res.ack_ok = (res.status == WF_ACK_OK);
        } else if(rx_len == 0) {
            res.ack_ok = true;
        }
    }
    return res;
}

static WfXfer wf_req(WfApp* app, const uint8_t* payload, uint16_t length) {
    WfXfer sent = wf_xfer(app, payload, length, true, WF_READY_MS);
    if(!sent.clocked) {
        WfXfer empty;
        memset(&empty, 0, sizeof(empty));
        return empty;
    }
    return wf_xfer(app, NULL, 0, true, WF_READY_MS);
}

static bool wf_ping(WfApp* app) {
    static const uint8_t ping[] = {'p', 'i', 'n', 'g'};
    (void)wf_xfer(app, NULL, 0, false, WF_READY_MS);
    WfXfer s = wf_xfer(app, ping, sizeof(ping), true, 500);
    if(!s.clocked) return false;
    WfXfer t = wf_xfer(app, NULL, 0, true, 500);
    return t.clocked && t.is_ack && t.length >= 1 && t.status == WF_ACK_OK;
}

/* --- Публикация состояния на экран --- */

static void wf_gen_pass(char* out, size_t len) {
    /* 32 однозначных символа (без 0/o/1/l): ровно 5 бит энтропии TRNG на символ без modulo bias */
    static const char k_alphabet[32] = {
        '2', '3', '4', '5', '6', '7', '8', '9',
        'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h',
        'i', 'j', 'k', 'm', 'n', 'p', 'q', 'r',
        's', 't', 'u', 'v', 'w', 'x', 'y', 'z',
    };
    uint8_t rnd[16];
    if(len > sizeof(rnd)) len = sizeof(rnd);
    furi_hal_random_fill_buf(rnd, (uint32_t)len);
    for(size_t i = 0; i < len; i++) {
        out[i] = k_alphabet[rnd[i] & 0x1Fu];
    }
    out[len] = '\0';
}

static void wf_publish(WfApp* app) {
    WfViewModel* m = view_get_model(app->main_view);
    m->linked = app->linked;
    m->booting = app->booting;
    m->ap_running = app->ap_running;
    m->band = app->band;
    m->channel = app->channel;
    m->clients = app->clients;
    m->rx_kb = app->rx_kb;
    m->tx_kb = app->tx_kb;
    snprintf(m->ap_pass, sizeof(m->ap_pass), "%s", app->ap_pass);
    snprintf(m->status, sizeof(m->status), "%s", app->status);
    view_commit_model(app->main_view, true);
}

/* --- Обработка RPC-запросов к SD-карте Flipper Zero --- */

static void wf_close_file(WfApp* app) {
    if(app->open_file != NULL) {
        storage_file_close(app->open_file);
        storage_file_free(app->open_file);
        app->open_file = NULL;
    }
}

static void wf_ensure_parent_dir(Storage* st, const char* path) {
    char tmp[220];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char* slash = strrchr(tmp, '/');
    if(slash != NULL && slash > tmp + 4) {
        *slash = '\0';
        storage_simply_mkdir(st, tmp);
    }
}

static void wf_send_resp(WfApp* app, uint8_t seq, uint8_t status, const uint8_t* data, uint16_t dlen) {
    uint8_t cmd[512];
    if(dlen > 504u) dlen = 504u;
    memcpy(cmd, "FRSP", 4);
    cmd[4] = seq;
    cmd[5] = status;
    if(dlen > 0 && data != NULL) {
        memcpy(cmd + 6, data, dlen);
    }
    (void)wf_req(app, cmd, (uint16_t)(6u + dlen));
}

static void wf_handle_job(WfApp* app, const uint8_t* job, uint16_t jlen) {
    if(jlen < 4u) return;
    uint8_t seq = job[0];
    uint8_t op = job[1];
    uint16_t alen = (uint16_t)job[2] | ((uint16_t)job[3] << 8);
    if(4u + alen > jlen) alen = (uint16_t)(jlen - 4u);
    const uint8_t* arg = job + 4;

    uint8_t out[WIRE_FS_MAXDATA];

    if(op == WIRE_FS_OP_SDINFO) {
        uint64_t total = 0, free_b = 0;
        if(storage_common_fs_info(app->storage, "/ext", &total, &free_b) == FSE_OK) {
            uint32_t tk = (uint32_t)(total / 1024ULL);
            uint32_t fk = (uint32_t)(free_b / 1024ULL);
            out[0] = (uint8_t)(tk & 0xFFu);
            out[1] = (uint8_t)((tk >> 8) & 0xFFu);
            out[2] = (uint8_t)((tk >> 16) & 0xFFu);
            out[3] = (uint8_t)((tk >> 24) & 0xFFu);
            out[4] = (uint8_t)(fk & 0xFFu);
            out[5] = (uint8_t)((fk >> 8) & 0xFFu);
            out[6] = (uint8_t)((fk >> 16) & 0xFFu);
            out[7] = (uint8_t)((fk >> 24) & 0xFFu);
            wf_send_resp(app, seq, WIRE_FS_OK, out, 8);
        } else {
            wf_send_resp(app, seq, WIRE_FS_ERR, NULL, 0);
        }
        return;
    }

    if(op == WIRE_FS_OP_LIST) {
        /* arg = path\0 + u16 offset */
        size_t plen = 0;
        while(plen < alen && arg[plen] != 0) plen++;
        if(plen == 0 || plen + 3u > alen) {
            wf_send_resp(app, seq, WIRE_FS_ERR, NULL, 0);
            return;
        }
        char path[200];
        size_t cp = plen >= sizeof(path) ? sizeof(path) - 1u : plen;
        memcpy(path, arg, cp);
        path[cp] = '\0';
        uint16_t offset = (uint16_t)arg[plen + 1u] | ((uint16_t)arg[plen + 2u] << 8);

        File* dir = storage_file_alloc(app->storage);
        if(!storage_dir_open(dir, path)) {
            storage_file_free(dir);
            wf_send_resp(app, seq, WIRE_FS_NOENT, NULL, 0);
            return;
        }

        FileInfo fi;
        char name[128];
        uint16_t idx = 0;
        uint16_t pos = 1; /* out[0] = has_more */
        out[0] = 0;

        while(storage_dir_read(dir, &fi, name, sizeof(name))) {
            if(name[0] == '\0') continue;
            if(idx < offset) {
                idx++;
                continue;
            }
            size_t nl = strlen(name);
            if(nl > 120u) nl = 120u;
            if(pos + 6u + nl > WIRE_FS_MAXDATA) {
                out[0] = 1; /* has_more */
                break;
            }
            out[pos++] = file_info_is_dir(&fi) ? 1u : 0u;
            uint32_t sz = (uint32_t)(fi.size > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : fi.size);
            out[pos++] = (uint8_t)(sz & 0xFFu);
            out[pos++] = (uint8_t)((sz >> 8) & 0xFFu);
            out[pos++] = (uint8_t)((sz >> 16) & 0xFFu);
            out[pos++] = (uint8_t)((sz >> 24) & 0xFFu);
            out[pos++] = (uint8_t)nl;
            memcpy(out + pos, name, nl);
            pos = (uint16_t)(pos + nl);
            idx++;
        }

        storage_dir_close(dir);
        storage_file_free(dir);
        wf_send_resp(app, seq, WIRE_FS_OK, out, pos);
        return;
    }

    if(op == WIRE_FS_OP_OPEN_R) {
        wf_close_file(app);
        char path[200];
        size_t cp = alen >= sizeof(path) ? sizeof(path) - 1u : alen;
        memcpy(path, arg, cp);
        path[cp] = '\0';

        app->open_file = storage_file_alloc(app->storage);
        if(!storage_file_open(app->open_file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
            wf_close_file(app);
            wf_send_resp(app, seq, WIRE_FS_NOENT, NULL, 0);
            return;
        }
        uint64_t fsz = storage_file_size(app->open_file);
        uint32_t sz = (uint32_t)(fsz > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : fsz);
        out[0] = (uint8_t)(sz & 0xFFu);
        out[1] = (uint8_t)((sz >> 8) & 0xFFu);
        out[2] = (uint8_t)((sz >> 16) & 0xFFu);
        out[3] = (uint8_t)((sz >> 24) & 0xFFu);

        const char* base = strrchr(path, '/');
        snprintf(app->status, sizeof(app->status), "Чтение: %.24s", base ? base + 1 : path);
        wf_publish(app);
        wf_send_resp(app, seq, WIRE_FS_OK, out, 4);
        return;
    }

    if(op == WIRE_FS_OP_READ) {
        if(app->open_file == NULL || alen < 2u) {
            wf_send_resp(app, seq, WIRE_FS_ERR, NULL, 0);
            return;
        }
        uint16_t want = (uint16_t)arg[0] | ((uint16_t)arg[1] << 8);
        if(want > WIRE_FS_MAXDATA) want = WIRE_FS_MAXDATA;
        uint16_t got = (uint16_t)storage_file_read(app->open_file, out, want);
        wf_send_resp(app, seq, WIRE_FS_OK, out, got);
        return;
    }

    if(op == WIRE_FS_OP_OPEN_W) {
        wf_close_file(app);
        char path[200];
        size_t cp = alen >= sizeof(path) ? sizeof(path) - 1u : alen;
        memcpy(path, arg, cp);
        path[cp] = '\0';

        wf_ensure_parent_dir(app->storage, path);
        app->open_file = storage_file_alloc(app->storage);
        if(!storage_file_open(app->open_file, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
            wf_close_file(app);
            wf_send_resp(app, seq, WIRE_FS_ERR, NULL, 0);
            return;
        }
        const char* base = strrchr(path, '/');
        snprintf(app->status, sizeof(app->status), "Запись: %.24s", base ? base + 1 : path);
        wf_publish(app);
        wf_send_resp(app, seq, WIRE_FS_OK, NULL, 0);
        return;
    }

    if(op == WIRE_FS_OP_WRITE) {
        if(app->open_file == NULL) {
            wf_send_resp(app, seq, WIRE_FS_ERR, NULL, 0);
            return;
        }
        uint16_t wr = (uint16_t)storage_file_write(app->open_file, arg, alen);
        wf_send_resp(app, seq, wr == alen ? WIRE_FS_OK : WIRE_FS_ERR, NULL, 0);
        return;
    }

    if(op == WIRE_FS_OP_CLOSE) {
        wf_close_file(app);
        snprintf(app->status, sizeof(app->status), "Готов к обмену");
        wf_publish(app);
        wf_send_resp(app, seq, WIRE_FS_OK, NULL, 0);
        return;
    }

    if(op == WIRE_FS_OP_MKDIR) {
        char path[200];
        size_t cp = alen >= sizeof(path) ? sizeof(path) - 1u : alen;
        memcpy(path, arg, cp);
        path[cp] = '\0';
        bool ok = storage_simply_mkdir(app->storage, path);
        wf_send_resp(app, seq, ok ? WIRE_FS_OK : WIRE_FS_ERR, NULL, 0);
        return;
    }

    if(op == WIRE_FS_OP_DELETE) {
        char path[200];
        size_t cp = alen >= sizeof(path) ? sizeof(path) - 1u : alen;
        memcpy(path, arg, cp);
        path[cp] = '\0';
        bool ok = storage_simply_remove_recursive(app->storage, path);
        wf_send_resp(app, seq, ok ? WIRE_FS_OK : WIRE_FS_ERR, NULL, 0);
        return;
    }

    if(op == WIRE_FS_OP_RENAME) {
        size_t l1 = 0;
        while(l1 < alen && arg[l1] != 0) l1++;
        if(l1 == 0 || l1 + 2u > alen) {
            wf_send_resp(app, seq, WIRE_FS_ERR, NULL, 0);
            return;
        }
        char p1[180], p2[180];
        size_t c1 = l1 >= sizeof(p1) ? sizeof(p1) - 1u : l1;
        memcpy(p1, arg, c1);
        p1[c1] = '\0';
        size_t l2 = alen - l1 - 1u;
        size_t c2 = l2 >= sizeof(p2) ? sizeof(p2) - 1u : l2;
        memcpy(p2, arg + l1 + 1u, c2);
        p2[c2] = '\0';
        FS_Error err = storage_common_rename(app->storage, p1, p2);
        wf_send_resp(app, seq, err == FSE_OK ? WIRE_FS_OK : WIRE_FS_ERR, NULL, 0);
        return;
    }

    wf_send_resp(app, seq, WIRE_FS_ERR, NULL, 0);
}

/* --- Фоновый поток SPI + WebFS --- */

static int32_t wf_worker_fn(void* ctx) {
    WfApp* app = ctx;
    uint32_t boot_start = furi_get_tick();
    uint32_t last_stat = 0;
    uint8_t cmd[128];

    while(!app->quit) {
        /* 1. Подключение к ESP32-C5 после подачи 5V */
        if(!app->linked) {
            if(furi_hal_gpio_read(&gpio_ext_pb2)) {
                app->linked = wf_ping(app);
            } else if((furi_get_tick() - boot_start) >= furi_ms_to_ticks(3500)) {
                app->linked = wf_ping(app);
                app->booting = false;
                if(!app->linked) {
                    snprintf(app->status, sizeof(app->status), "Нет связи с ESP32-C5");
                    wf_publish(app);
                    furi_delay_ms(300);
                    continue;
                }
            }
            if(!app->linked) {
                furi_delay_ms(80);
                continue;
            }
            app->booting = false;
            app->want_restart = true;
            wf_publish(app);
        }

        /* 2. Запуск / перезапуск / остановка Wi-Fi SoftAP */
        if(app->want_restart) {
            app->want_restart = false;
            wf_close_file(app);
            if(app->want_running) {
                app->band = app->want_band;
                snprintf(app->status, sizeof(app->status), "Запуск Wi-Fi...");
                wf_publish(app);
                uint16_t n = wire_cmd_fsap(cmd, app->band, WF_AP_SSID, app->ap_pass);
                WfXfer r = wf_req(app, cmd, n);
                if(!r.clocked) {
                    app->linked = false;
                    app->ap_running = false;
                    snprintf(app->status, sizeof(app->status), "Потеря связи с C5");
                } else {
                    app->ap_running = true;
                    app->channel = (app->band == 0) ? 36u : 6u;
                    snprintf(app->status, sizeof(app->status), "Готов к подключению");
                }
                wf_publish(app);
            } else {
                uint16_t n = wire_cmd_fstp(cmd);
                (void)wf_req(app, cmd, n);
                app->ap_running = false;
                app->clients = 0;
                snprintf(app->status, sizeof(app->status), "Остановлен (OK - старт)");
                wf_publish(app);
            }
            last_stat = 0;
        }

        if(!app->ap_running) {
            furi_delay_ms(50);
            continue;
        }

        /* 3. Быстрый опрос задач FJOB от браузера */
        uint16_t jn = wire_cmd_fjob(cmd);
        WfXfer jr = wf_req(app, cmd, jn);
        if(!jr.clocked) {
            app->linked = false;
            app->ap_running = false;
            wf_close_file(app);
            snprintf(app->status, sizeof(app->status), "Потеря связи с C5");
            wf_publish(app);
            continue;
        }
        if(!jr.is_ack && jr.type == WF_TYPE_DATA && jr.payload != NULL && jr.length >= 4u) {
            wf_handle_job(app, jr.payload, jr.length);
            /* При активной передаче не спим — сразу забираем следующий чанк! */
            continue;
        }

        /* 4. Периодическое обновление статистики (клиенты, КБ) */
        uint32_t now = furi_get_tick();
        if(last_stat == 0 || (now - last_stat) >= furi_ms_to_ticks(700)) {
            last_stat = now;
            uint16_t sn = wire_cmd_fsts(cmd);
            WfXfer sr = wf_req(app, cmd, sn);
            if(sr.clocked && !sr.is_ack && sr.payload != NULL && sr.length >= WIRE_FSTS_LEN &&
               memcmp(sr.payload, "FSTS", 4) == 0) {
                app->ap_running = sr.payload[WIRE_FSTS_RUN] != 0;
                app->band = sr.payload[WIRE_FSTS_BAND];
                app->channel = sr.payload[WIRE_FSTS_CHAN];
                app->clients = sr.payload[WIRE_FSTS_CLIENTS];
                app->rx_kb = (uint32_t)sr.payload[WIRE_FSTS_RXKB] |
                             ((uint32_t)sr.payload[WIRE_FSTS_RXKB + 1] << 8) |
                             ((uint32_t)sr.payload[WIRE_FSTS_RXKB + 2] << 16) |
                             ((uint32_t)sr.payload[WIRE_FSTS_RXKB + 3] << 24);
                app->tx_kb = (uint32_t)sr.payload[WIRE_FSTS_TXKB] |
                             ((uint32_t)sr.payload[WIRE_FSTS_TXKB + 1] << 8) |
                             ((uint32_t)sr.payload[WIRE_FSTS_TXKB + 2] << 16) |
                             ((uint32_t)sr.payload[WIRE_FSTS_TXKB + 3] << 24);
                wf_publish(app);
            }
        }

        furi_delay_ms(5);
    }

    /* Останавливаем SoftAP при выходе */
    wf_close_file(app);
    if(app->linked && app->ap_running) {
        uint16_t n = wire_cmd_fstp(cmd);
        (void)wf_req(app, cmd, n);
    }
    return 0;
}

/* --- Отрисовка экрана Flipper Zero --- */

static void wf_draw(Canvas* canvas, void* model_ptr) {
    const WfViewModel* m = model_ptr;
    canvas_clear(canvas);

    canvas_set_color(canvas, ColorBlack);
    canvas_draw_box(canvas, 0, 0, 128, 12);
    canvas_set_color(canvas, ColorWhite);
    canvas_set_custom_u8g2_font(canvas, u8g2_font_haxrcorp4089_t_cyrillic);
    canvas_draw_str(canvas, 2, 9, "Wi-Fi Файлы");

    const char* hdr_r = "Нет C5";
    if(m->booting) hdr_r = "Запуск...";
    else if(m->linked) hdr_r = (m->band == 0) ? "5 ГГц" : "2.4 ГГц";
    canvas_draw_str_aligned(canvas, 126, 9, AlignRight, AlignBottom, hdr_r);
    canvas_set_color(canvas, ColorBlack);

    char line[48];
    snprintf(line, sizeof(line), "Сеть: %s", WF_AP_SSID);
    canvas_draw_str(canvas, 2, 22, line);

    if(m->ap_running) {
        snprintf(line, sizeof(line), "Кл:%u", (unsigned)m->clients);
        canvas_draw_str_aligned(canvas, 126, 22, AlignRight, AlignBottom, line);
    }

    snprintf(line, sizeof(line), "Пароль: %s", m->ap_pass);
    canvas_draw_str(canvas, 2, 31, line);

    canvas_draw_str(canvas, 2, 40, "http://192.168.4.1");
    if(m->rx_kb > 0 || m->tx_kb > 0) {
        snprintf(
            line,
            sizeof(line),
            "v%lu ^%luК",
            (unsigned long)m->rx_kb,
            (unsigned long)m->tx_kb);
        canvas_draw_str_aligned(canvas, 126, 40, AlignRight, AlignBottom, line);
    }

    canvas_draw_str(canvas, 2, 50, m->status);

    canvas_draw_line(canvas, 0, 54, 127, 54);
    canvas_draw_str(canvas, 2, 63, "< > 5/2.4");
    canvas_draw_str_aligned(
        canvas,
        126,
        63,
        AlignRight,
        AlignBottom,
        m->ap_running ? "OK стоп  Back" : "OK старт  Back");
}

static bool wf_input(InputEvent* event, void* ctx) {
    WfApp* app = ctx;
    if(event->type != InputTypeShort) return false;

    if(event->key == InputKeyBack) {
        return false; /* выход из приложения */
    }
    if(event->key == InputKeyLeft || event->key == InputKeyRight) {
        app->want_band = app->want_band == 0 ? 1u : 0u;
        app->band = app->want_band;
        app->want_running = true;
        app->want_restart = true;
        wf_publish(app);
        return true;
    }
    if(event->key == InputKeyOk) {
        app->want_running = !app->want_running;
        app->want_restart = true;
        wf_publish(app);
        return true;
    }
    return false;
}

static bool wf_nav(void* ctx) {
    UNUSED(ctx);
    return false;
}

int32_t wifi_files_app(void* p) {
    UNUSED(p);
    WfApp* app = malloc(sizeof(WfApp));
    furi_check(app);
    memset(app, 0, sizeof(WfApp));

    app->want_running = true;
    app->want_band = 0; /* 5 ГГц по умолчанию! */
    app->band = 0;
    app->booting = true;
    wf_gen_pass(app->ap_pass, WF_AP_PASS_LEN);
    snprintf(app->status, sizeof(app->status), "Включение ESP32-C5...");

    app->gui = furi_record_open(RECORD_GUI);
    app->power = furi_record_open(RECORD_POWER);
    app->storage = furi_record_open(RECORD_STORAGE);

    /* Авто-включение 5V на GPIO */
    app->otg_was_on = power_is_otg_enabled(app->power);
    if(!app->otg_was_on) {
        power_enable_otg(app->power, true);
    }

    furi_hal_spi_bus_handle_init(&furi_hal_spi_bus_handle_external);
    furi_hal_gpio_init(&gpio_ext_pb2, GpioModeInput, GpioPullDown, GpioSpeedLow);

    app->vd = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->vd, app);
    view_dispatcher_set_navigation_event_callback(app->vd, wf_nav);

    app->main_view = view_alloc();
    view_set_context(app->main_view, app);
    view_allocate_model(app->main_view, ViewModelTypeLocking, sizeof(WfViewModel));
    view_set_draw_callback(app->main_view, wf_draw);
    view_set_input_callback(app->main_view, wf_input);
    view_dispatcher_add_view(app->vd, 0, app->main_view);
    wf_publish(app);

    app->worker = furi_thread_alloc_ex("WfWorker", 4096, wf_worker_fn, app);
    furi_thread_start(app->worker);

    view_dispatcher_attach_to_gui(app->vd, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_switch_to_view(app->vd, 0);
    view_dispatcher_run(app->vd);

    app->quit = true;
    furi_thread_join(app->worker);
    furi_thread_free(app->worker);

    view_dispatcher_remove_view(app->vd, 0);
    view_free(app->main_view);
    view_dispatcher_free(app->vd);

    furi_hal_spi_bus_handle_deinit(&furi_hal_spi_bus_handle_external);
    furi_hal_gpio_init(&gpio_ext_pb2, GpioModeAnalog, GpioPullNo, GpioSpeedLow);

    if(!app->otg_was_on) {
        power_enable_otg(app->power, false);
    }

    furi_record_close(RECORD_STORAGE);
    furi_record_close(RECORD_POWER);
    furi_record_close(RECORD_GUI);
    free(app);
    return 0;
}
