#include "webfs_server.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/semphr.h"
#include "rssi_tracker.h"
#include "wifi_conn.h"
#include "wifi_scan.h"

static const char *TAG = "webfs";

#define RPC_TIMEOUT_MS 6000u

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_http_mtx;
static SemaphoreHandle_t s_rpc_done;

static esp_netif_t *s_ap_netif;
static httpd_handle_t s_httpd;
static volatile bool s_running;
static uint8_t s_band;    /* 0=5GHz, 1=2.4GHz */
static uint8_t s_channel; /* 36 или 6 */
static uint8_t s_clients;
static uint32_t s_rx_bytes;
static uint32_t s_tx_bytes;

/* Одиночный синхронный слот RPC HTTP <-> SPI */
static bool s_job_pending;
static uint8_t s_job_seq;
static uint8_t s_job_op;
static uint16_t s_job_len;
static uint8_t s_job_buf[WIRE_FS_MAXDATA + 16u];

static bool s_resp_ready;
static uint8_t s_resp_status;
static uint16_t s_resp_len;
static uint8_t s_resp_buf[WIRE_FS_MAXDATA + 16u];

static void ap_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_AP_STACONNECTED) {
            portENTER_CRITICAL(&s_lock);
            s_clients++;
            portEXIT_CRITICAL(&s_lock);
            ESP_LOGI(TAG, "AP client connected (total=%u)", (unsigned)s_clients);
        } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
            portENTER_CRITICAL(&s_lock);
            if (s_clients > 0) s_clients--;
            portEXIT_CRITICAL(&s_lock);
            ESP_LOGI(TAG, "AP client disconnected (total=%u)", (unsigned)s_clients);
        }
    }
}

void webfs_init(void)
{
    if (s_http_mtx == NULL) {
        s_http_mtx = xSemaphoreCreateMutex();
    }
    if (s_rpc_done == NULL) {
        s_rpc_done = xSemaphoreCreateBinary();
    }
    if (s_ap_netif == NULL) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, ap_event_handler, NULL);
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, ap_event_handler, NULL);
    }
}

/* Вызывается из HTTP-обработчиков (под s_http_mtx) */
static bool rpc_call(
    uint8_t op,
    const uint8_t *arg,
    uint16_t arg_len,
    uint8_t *out_status,
    uint8_t *out_buf,
    uint16_t *out_len,
    uint16_t out_cap)
{
    if (!s_running || arg_len > WIRE_FS_MAXDATA) {
        return false;
    }

    /* Сбрасываем возможный старый сигнал семафора */
    (void)xSemaphoreTake(s_rpc_done, 0);

    portENTER_CRITICAL(&s_lock);
    s_job_seq++;
    if (s_job_seq == 0) s_job_seq = 1;
    s_job_op = op;
    s_job_len = arg_len;
    if (arg_len > 0 && arg != NULL) {
        memcpy(s_job_buf, arg, arg_len);
    }
    s_resp_ready = false;
    s_job_pending = true;
    portEXIT_CRITICAL(&s_lock);

    if (xSemaphoreTake(s_rpc_done, pdMS_TO_TICKS(RPC_TIMEOUT_MS)) != pdTRUE) {
        portENTER_CRITICAL(&s_lock);
        s_job_pending = false;
        portEXIT_CRITICAL(&s_lock);
        return false;
    }

    portENTER_CRITICAL(&s_lock);
    bool ok = s_resp_ready;
    if (out_status) *out_status = s_resp_status;
    uint16_t n = s_resp_len;
    if (n > out_cap) n = out_cap;
    if (out_buf != NULL && n > 0) {
        memcpy(out_buf, s_resp_buf, n);
    }
    if (out_len) *out_len = n;
    s_resp_ready = false;
    portEXIT_CRITICAL(&s_lock);
    return ok;
}

size_t webfs_poll_job(uint8_t *dst, size_t cap)
{
    if (dst == NULL || cap < 8u) return 0;
    portENTER_CRITICAL(&s_lock);
    if (!s_job_pending) {
        portEXIT_CRITICAL(&s_lock);
        return 0;
    }
    uint16_t n = s_job_len;
    if ((size_t)n + 4u > cap) {
        n = (uint16_t)(cap - 4u);
    }
    dst[0] = s_job_seq;
    dst[1] = s_job_op;
    dst[2] = (uint8_t)(n & 0xFFu);
    dst[3] = (uint8_t)(n >> 8);
    if (n > 0) {
        memcpy(dst + 4, s_job_buf, n);
    }
    s_job_pending = false;
    portEXIT_CRITICAL(&s_lock);
    return (size_t)n + 4u;
}

void webfs_submit_resp(const uint8_t *data, size_t len)
{
    if (data == NULL || len < 2u) return;
    uint8_t seq = data[0];
    uint8_t status = data[1];
    size_t dlen = len - 2u;
    if (dlen > sizeof(s_resp_buf)) dlen = sizeof(s_resp_buf);

    bool wake = false;
    portENTER_CRITICAL(&s_lock);
    if (seq == s_job_seq) {
        s_resp_status = status;
        s_resp_len = (uint16_t)dlen;
        if (dlen > 0) {
            memcpy(s_resp_buf, data + 2, dlen);
        }
        s_resp_ready = true;
        wake = true;
    }
    portEXIT_CRITICAL(&s_lock);

    if (wake && s_rpc_done != NULL) {
        xSemaphoreGive(s_rpc_done);
    }
}

/* --- URL & path helpers --- */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t cap)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < cap; i++) {
        if (src[i] == '%' && src[i + 1] != '\0' && src[i + 2] != '\0') {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[j++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        } else if (src[i] == '+') {
            dst[j++] = ' ';
            continue;
        }
        dst[j++] = src[i];
    }
    dst[j] = '\0';
}

static bool get_query_path(httpd_req_t *req, const char *key, char *out, size_t cap)
{
    char qbuf[384];
    char raw[256];
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) != ESP_OK) {
        return false;
    }
    if (httpd_query_key_value(qbuf, key, raw, sizeof(raw)) != ESP_OK) {
        return false;
    }
    url_decode(raw, out, cap);
    if (strncmp(out, "/ext", 4) != 0) return false;
    if (strstr(out, "..") != NULL) return false;
    size_t l = strlen(out);
    while (l > 4 && out[l - 1] == '/') {
        out[--l] = '\0';
    }
    return true;
}

static void json_escape(const char *src, char *dst, size_t cap)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 2 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 0x20) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

/* --- Встроенный веб-интерфейс (адаптивный, на русском) --- */

static const char k_index_html[] =
    "<!DOCTYPE html><html lang='ru'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Flipper Zero Wi-Fi Файлы</title>"
    "<style>"
    ":root{--bg:#0f1419;--card:#182028;--bd:#283442;--acc:#ff8200;--txt:#e8eef5;--mut:#8b9bb0;--red:#e5534b}"
    "*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--txt);font:14px/1.45 system-ui,-apple-system,sans-serif;padding:12px}"
    ".wrap{max-width:860px;margin:0 auto}"
    ".top{display:flex;flex-wrap:wrap;justify-content:space-between;align-items:center;gap:8px;margin-bottom:10px}"
    "h1{margin:0;font-size:18px;color:var(--acc)}#sd{font-size:12px;color:var(--mut)}"
    ".chips{display:flex;flex-wrap:wrap;gap:6px;margin-bottom:10px}"
    "button,.btn{background:var(--card);color:var(--txt);border:1px solid var(--bd);border-radius:8px;padding:7px 11px;cursor:pointer;font:inherit}"
    "button:hover,.btn:hover{border-color:var(--acc)}.pri{background:var(--acc);color:#111;border-color:var(--acc);font-weight:600}"
    ".del{color:var(--red)}"
    ".bar{display:flex;flex-wrap:wrap;gap:8px;align-items:center;background:var(--card);border:1px solid var(--bd);border-radius:10px;padding:10px;margin-bottom:10px}"
    "#path{flex:1;min-width:160px;font-family:monospace;font-size:13px;color:var(--acc);word-break:break-all}"
    ".drop{border:2px dashed var(--bd);border-radius:10px;padding:14px;text-align:center;margin-bottom:10px;color:var(--mut);cursor:pointer}"
    ".drop.over{border-color:var(--acc);color:var(--txt)}"
    "#prog{height:6px;background:var(--bd);border-radius:4px;overflow:hidden;margin-top:8px;display:none}"
    "#pbar{height:100%;width:0;background:var(--acc);transition:width .1s}"
    "#status{font-size:12px;color:var(--mut);margin-top:6px}"
    ".list{background:var(--card);border:1px solid var(--bd);border-radius:10px;overflow:hidden}"
    ".row{display:flex;align-items:center;gap:8px;padding:9px 10px;border-bottom:1px solid var(--bd)}"
    ".row:last-child{border-bottom:0}.name{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;cursor:pointer}"
    ".dir{font-weight:600;color:#7ec8ff}.sz{font-size:12px;color:var(--mut);white-space:nowrap}"
    ".acts{display:flex;gap:4px}.acts button{padding:4px 8px;font-size:12px}"
    ".modal{position:fixed;inset:0;background:rgba(0,0,0,.75);display:none;align-items:center;justify-content:center;padding:12px;z-index:9}"
    ".mbox{background:var(--card);border:1px solid var(--bd);border-radius:10px;max-width:760px;width:100%;max-height:86vh;display:flex;flex-direction:column}"
    ".mhdr{display:flex;justify-content:space-between;align-items:center;padding:10px 12px;border-bottom:1px solid var(--bd)}"
    "pre{margin:0;padding:12px;overflow:auto;font:12px/1.45 monospace;white-space:pre-wrap;word-break:break-word;flex:1}"
    "</style></head><body><div class='wrap'>"
    "<div class='top'><h1>Flipper Zero • Wi-Fi Файлы</h1><div id='sd'>SD: загрузка...</div></div>"
    "<div class='chips'>"
    "<button onclick=\"go('/ext')\">SD</button>"
    "<button onclick=\"go('/ext/apps')\">Apps</button>"
    "<button onclick=\"go('/ext/apps/My')\">My</button>"
    "<button onclick=\"go('/ext/subghz')\">Sub-GHz</button>"
    "<button onclick=\"go('/ext/infrared')\">Infrared</button>"
    "<button onclick=\"go('/ext/nfc')\">NFC</button>"
    "<button onclick=\"go('/ext/lfrfid')\">RFID</button>"
    "<button onclick=\"go('/ext/badusb')\">BadUSB</button>"
    "</div>"
    "<div class='bar'>"
    "<button onclick='up()'>.. Назад</button>"
    "<div id='path'>/ext</div>"
    "<button onclick='mkDir()'>+ Папка</button>"
    "<button onclick='load()'>Обновить</button>"
    "</div>"
    "<div class='drop' id='drop' onclick=\"document.getElementById('fi').click()\">"
    "<b>Загрузить файлы сюда</b> (перетащите или нажмите — .fap, .ir, .sub, .nfc, .txt)"
    "<input id='fi' type='file' multiple style='display:none'>"
    "<div id='prog'><div id='pbar'></div></div><div id='status'></div></div>"
    "<div class='list' id='list'><div class='row'>Загрузка...</div></div></div>"
    "<div class='modal' id='mod' onclick=\"if(event.target.id=='mod')closeM()\">"
    "<div class='mbox'><div class='mhdr'><b id='mt'></b><button onclick='closeM()'>Закрыть</button></div>"
    "<pre id='mc'></pre></div></div>"
    "<script>"
    "let cur='/ext';const $=id=>document.getElementById(id);"
    "function fmt(b){if(b<1024)return b+' Б';if(b<1048576)return(b/1024).toFixed(1)+' КБ';return(b/1048576).toFixed(2)+' МБ';}"
    "function enc(p){return encodeURIComponent(p);}"
    "async function info(){try{let r=await fetch('/api/info');let j=await r.json();if(j.total_kb)$('sd').textContent='SD: свободно '+fmt(j.free_kb*1024)+' из '+fmt(j.total_kb*1024);}catch(e){}}"
    "function go(p){cur=p;load();}"
    "function up(){if(cur==='/ext')return;let i=cur.lastIndexOf('/');cur=i<=4?'/ext':cur.slice(0,i);load();}"
    "function isTxt(n){return /\\.(txt|log|ir|sub|nfc|rfid|js|json|csv|md|ini|conf|cfg|ibtn|u2f)$/i.test(n);}"
    "async function load(){$('path').textContent=cur;$('list').innerHTML='<div class=\"row\">Загрузка...</div>';"
    "try{let r=await fetch('/api/list?path='+enc(cur));if(!r.ok)throw new Error(await r.text());let a=await r.json();"
    "a.sort((x,y)=>(y.dir-x.dir)||x.name.localeCompare(y.name));"
    "if(!a.length){$('list').innerHTML='<div class=\"row\">Папка пуста</div>';return;}"
    "$('list').innerHTML=a.map(f=>{let fp=cur+'/'+f.name;let nm=f.name.replace(/&/g,'&amp;').replace(/</g,'&lt;');"
    "if(f.dir)return `<div class='row'><div class='name dir' onclick=\"go('${fp.replace(/'/g,\"\\\\'\")}')\">[Папка] ${nm}</div>"
    "<div class='acts'><button onclick=\"ren('${fp.replace(/'/g,\"\\\\'\")}')\">Имя</button>"
    "<button class='del' onclick=\"del('${fp.replace(/'/g,\"\\\\'\")}')\">Удалить</button></div></div>`;"
    "let clk=isTxt(f.name)?`view('${fp.replace(/'/g,\"\\\\'\")}','${nm}')`:`dl('${fp.replace(/'/g,\"\\\\'\")}')`;"
    "return `<div class='row'><div class='name' onclick=\"${clk}\">${nm}</div><div class='sz'>${fmt(f.size)}</div>"
    "<div class='acts'>${isTxt(f.name)?`<button onclick=\"view('${fp.replace(/'/g,\"\\\\'\")}','${nm}')\">Чтение</button>`:''}"
    "<button onclick=\"dl('${fp.replace(/'/g,\"\\\\'\")}')\">Скачать</button>"
    "<button onclick=\"ren('${fp.replace(/'/g,\"\\\\'\")}')\">Имя</button>"
    "<button class='del' onclick=\"del('${fp.replace(/'/g,\"\\\\'\")}')\">X</button></div></div>`;}).join('');"
    "}catch(e){$('list').innerHTML='<div class=\"row\">Ошибка: '+e.message+'</div>';}}"
    "function dl(p){location.href='/api/download?path='+enc(p);}"
    "async function view(p,n){$('mt').textContent=n;$('mc').textContent='Загрузка...';$('mod').style.display='flex';"
    "try{let r=await fetch('/api/download?inline=1&path='+enc(p));$('mc').textContent=await r.text();}catch(e){$('mc').textContent='Ошибка: '+e.message;}}"
    "function closeM(){$('mod').style.display='none';}"
    "async function mkDir(){let n=prompt('Имя новой папки:');if(!n)return;await fetch('/api/mkdir?path='+enc(cur+'/'+n),{method:'POST'});load();}"
    "async function del(p){if(!confirm('Удалить '+p+'?'))return;await fetch('/api/delete?path='+enc(p),{method:'POST'});load();info();}"
    "async function ren(p){let old=p.slice(p.lastIndexOf('/')+1);let n=prompt('Новое имя:',old);if(!n||n===old)return;"
    "let to=p.slice(0,p.lastIndexOf('/')+1)+n;await fetch('/api/rename?from='+enc(p)+'&to='+enc(to),{method:'POST'});load();}"
    "function uploadFiles(files){if(!files.length)return;(async()=>{$('prog').style.display='block';"
    "for(let i=0;i<files.length;i++){let f=files[i];$('status').textContent=`Загрузка ${f.name} (${i+1}/${files.length})...`;"
    "await new Promise((res,rej)=>{let x=new XMLHttpRequest();x.open('POST','/api/upload?path='+enc(cur+'/'+f.name));"
    "x.upload.onprogress=e=>{if(e.lengthComputable)$('pbar').style.width=Math.round(e.loaded*100/e.total)+'%';};"
    "x.onload=()=>x.status<300?res():rej(new Error(x.responseText||'HTTP '+x.status));x.onerror=()=>rej(new Error('Сбой сети'));x.send(f);});}"
    "$('status').textContent='Загружено успешно!';$('pbar').style.width='100%';setTimeout(()=>{$('prog').style.display='none';$('status').textContent='';},1500);load();info();"
    "})().catch(e=>{$('status').textContent='Ошибка: '+e.message;});}"
    "$('fi').onchange=e=>{uploadFiles(e.target.files);e.target.value='';};"
    "const dr=$('drop');dr.ondragover=e=>{e.preventDefault();dr.classList.add('over');};"
    "dr.ondragleave=()=>dr.classList.remove('over');"
    "dr.ondrop=e=>{e.preventDefault();dr.classList.remove('over');uploadFiles(e.dataTransfer.files);};"
    "info();load();"
    "</script></body></html>";

/* --- HTTP обработчики --- */

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, k_index_html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_info(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    if (xSemaphoreTake(s_http_mtx, pdMS_TO_TICKS(RPC_TIMEOUT_MS)) != pdTRUE) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy");
    }
    uint8_t st = WIRE_FS_ERR;
    uint8_t buf[16];
    uint16_t len = 0;
    bool ok = rpc_call(WIRE_FS_OP_SDINFO, NULL, 0, &st, buf, &len, sizeof(buf));
    xSemaphoreGive(s_http_mtx);

    if (!ok || st != WIRE_FS_OK || len < 8) {
        return httpd_resp_sendstr(req, "{\"total_kb\":0,\"free_kb\":0}");
    }
    uint32_t total_kb = (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
                        ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
    uint32_t free_kb = (uint32_t)buf[4] | ((uint32_t)buf[5] << 8) |
                       ((uint32_t)buf[6] << 16) | ((uint32_t)buf[7] << 24);
    char json[64];
    snprintf(json, sizeof(json), "{\"total_kb\":%lu,\"free_kb\":%lu}", (unsigned long)total_kb, (unsigned long)free_kb);
    return httpd_resp_sendstr(req, json);
}

static esp_err_t h_list(httpd_req_t *req)
{
    char path[200];
    if (!get_query_path(req, "path", path, sizeof(path))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    if (xSemaphoreTake(s_http_mtx, pdMS_TO_TICKS(RPC_TIMEOUT_MS)) != pdTRUE) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy");
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_sendstr_chunk(req, "[");

    bool first = true;
    uint16_t offset = 0;
    uint8_t resp[WIRE_FS_MAXDATA];
    bool failed = false;

    for (int page = 0; page < 64; page++) {
        uint8_t arg[210];
        size_t plen = strlen(path);
        memcpy(arg, path, plen + 1u);
        arg[plen + 1u] = (uint8_t)(offset & 0xFFu);
        arg[plen + 2u] = (uint8_t)(offset >> 8);

        uint8_t st = WIRE_FS_ERR;
        uint16_t rlen = 0;
        if (!rpc_call(WIRE_FS_OP_LIST, arg, (uint16_t)(plen + 3u), &st, resp, &rlen, sizeof(resp)) ||
            st != WIRE_FS_OK || rlen < 1) {
            failed = true;
            break;
        }
        uint8_t more = resp[0];
        size_t pos = 1;
        uint16_t got = 0;
        while (pos + 6u <= rlen) {
            uint8_t is_dir = resp[pos++];
            uint32_t sz = (uint32_t)resp[pos] | ((uint32_t)resp[pos + 1] << 8) |
                          ((uint32_t)resp[pos + 2] << 16) | ((uint32_t)resp[pos + 3] << 24);
            pos += 4;
            uint8_t nlen = resp[pos++];
            if (pos + nlen > rlen) break;
            char name[128];
            size_t cn = nlen >= sizeof(name) ? sizeof(name) - 1u : nlen;
            memcpy(name, resp + pos, cn);
            name[cn] = '\0';
            pos += nlen;
            got++;

            char esc[256];
            json_escape(name, esc, sizeof(esc));
            char item[320];
            snprintf(
                item,
                sizeof(item),
                "%s{\"name\":\"%s\",\"dir\":%s,\"size\":%lu}",
                first ? "" : ",",
                esc,
                is_dir ? "true" : "false",
                (unsigned long)sz);
            first = false;
            if (httpd_resp_sendstr_chunk(req, item) != ESP_OK) {
                failed = true;
                break;
            }
        }
        if (failed || !more || got == 0) break;
        offset = (uint16_t)(offset + got);
    }

    xSemaphoreGive(s_http_mtx);
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t h_download(httpd_req_t *req)
{
    char path[200];
    if (!get_query_path(req, "path", path, sizeof(path))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    char qbuf[384], inl[8];
    bool inline_view = false;
    if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK &&
        httpd_query_key_value(qbuf, "inline", inl, sizeof(inl)) == ESP_OK && inl[0] == '1') {
        inline_view = true;
    }

    if (xSemaphoreTake(s_http_mtx, pdMS_TO_TICKS(RPC_TIMEOUT_MS)) != pdTRUE) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy");
    }

    uint8_t st = WIRE_FS_ERR;
    uint8_t resp[WIRE_FS_MAXDATA];
    uint16_t rlen = 0;
    if (!rpc_call(
            WIRE_FS_OP_OPEN_R,
            (const uint8_t *)path,
            (uint16_t)(strlen(path) + 1u),
            &st,
            resp,
            &rlen,
            sizeof(resp)) ||
        st != WIRE_FS_OK) {
        xSemaphoreGive(s_http_mtx);
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Cannot open file");
    }

    const char *base = strrchr(path, '/');
    base = base != NULL ? base + 1 : path;
    char disp[240];
    if (inline_view) {
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
    } else {
        httpd_resp_set_type(req, "application/octet-stream");
        snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", base);
        httpd_resp_set_hdr(req, "Content-Disposition", disp);
    }

    uint8_t rarg[2] = {(uint8_t)(WIRE_FS_MAXDATA & 0xFFu), (uint8_t)(WIRE_FS_MAXDATA >> 8)};
    for (;;) {
        rlen = 0;
        if (!rpc_call(WIRE_FS_OP_READ, rarg, 2, &st, resp, &rlen, sizeof(resp)) || st != WIRE_FS_OK) {
            break;
        }
        if (rlen == 0) {
            break;
        }
        portENTER_CRITICAL(&s_lock);
        s_tx_bytes += rlen;
        portEXIT_CRITICAL(&s_lock);
        if (httpd_resp_send_chunk(req, (const char *)resp, rlen) != ESP_OK) {
            break;
        }
    }

    (void)rpc_call(WIRE_FS_OP_CLOSE, NULL, 0, &st, NULL, NULL, 0);
    xSemaphoreGive(s_http_mtx);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t h_upload(httpd_req_t *req)
{
    char path[200];
    if (!get_query_path(req, "path", path, sizeof(path))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    if (xSemaphoreTake(s_http_mtx, pdMS_TO_TICKS(RPC_TIMEOUT_MS)) != pdTRUE) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy");
    }

    uint8_t st = WIRE_FS_ERR;
    if (!rpc_call(
            WIRE_FS_OP_OPEN_W,
            (const uint8_t *)path,
            (uint16_t)(strlen(path) + 1u),
            &st,
            NULL,
            NULL,
            0) ||
        st != WIRE_FS_OK) {
        xSemaphoreGive(s_http_mtx);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot create file");
    }

    uint8_t buf[WIRE_FS_MAXDATA];
    int remaining = req->content_len;
    bool ok = true;
    while (remaining > 0) {
        int want = remaining > (int)WIRE_FS_MAXDATA ? (int)WIRE_FS_MAXDATA : remaining;
        int got = httpd_req_recv(req, (char *)buf, want);
        if (got <= 0) {
            if (got == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ok = false;
            break;
        }
        if (!rpc_call(WIRE_FS_OP_WRITE, buf, (uint16_t)got, &st, NULL, NULL, 0) || st != WIRE_FS_OK) {
            ok = false;
            break;
        }
        portENTER_CRITICAL(&s_lock);
        s_rx_bytes += (uint32_t)got;
        portEXIT_CRITICAL(&s_lock);
        remaining -= got;
    }

    (void)rpc_call(WIRE_FS_OP_CLOSE, NULL, 0, &st, NULL, NULL, 0);
    xSemaphoreGive(s_http_mtx);

    if (!ok) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Write failed");
    }
    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t h_simple_path_op(httpd_req_t *req, uint8_t op)
{
    char path[200];
    if (!get_query_path(req, "path", path, sizeof(path))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    if (xSemaphoreTake(s_http_mtx, pdMS_TO_TICKS(RPC_TIMEOUT_MS)) != pdTRUE) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy");
    }
    uint8_t st = WIRE_FS_ERR;
    bool ok = rpc_call(op, (const uint8_t *)path, (uint16_t)(strlen(path) + 1u), &st, NULL, NULL, 0);
    xSemaphoreGive(s_http_mtx);
    if (!ok || st != WIRE_FS_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Operation failed");
    }
    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t h_mkdir(httpd_req_t *req) { return h_simple_path_op(req, WIRE_FS_OP_MKDIR); }
static esp_err_t h_delete(httpd_req_t *req) { return h_simple_path_op(req, WIRE_FS_OP_DELETE); }

static esp_err_t h_rename(httpd_req_t *req)
{
    char p1[180], p2[180];
    if (!get_query_path(req, "from", p1, sizeof(p1)) || !get_query_path(req, "to", p2, sizeof(p2))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad path");
    }
    uint8_t arg[380];
    size_t l1 = strlen(p1) + 1u;
    size_t l2 = strlen(p2) + 1u;
    if (l1 + l2 > WIRE_FS_MAXDATA) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Path too long");
    }
    memcpy(arg, p1, l1);
    memcpy(arg + l1, p2, l2);

    if (xSemaphoreTake(s_http_mtx, pdMS_TO_TICKS(RPC_TIMEOUT_MS)) != pdTRUE) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Busy");
    }
    uint8_t st = WIRE_FS_ERR;
    bool ok = rpc_call(WIRE_FS_OP_RENAME, arg, (uint16_t)(l1 + l2), &st, NULL, NULL, 0);
    xSemaphoreGive(s_http_mtx);
    if (!ok || st != WIRE_FS_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Rename failed");
    }
    return httpd_resp_sendstr(req, "OK");
}

static bool start_httpd(void)
{
    if (s_httpd != NULL) return true;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 10;
    cfg.stack_size = 6144;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;

    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        s_httpd = NULL;
        return false;
    }

    static const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = h_index},
        {.uri = "/api/info", .method = HTTP_GET, .handler = h_info},
        {.uri = "/api/list", .method = HTTP_GET, .handler = h_list},
        {.uri = "/api/download", .method = HTTP_GET, .handler = h_download},
        {.uri = "/api/upload", .method = HTTP_POST, .handler = h_upload},
        {.uri = "/api/mkdir", .method = HTTP_POST, .handler = h_mkdir},
        {.uri = "/api/delete", .method = HTTP_POST, .handler = h_delete},
        {.uri = "/api/rename", .method = HTTP_POST, .handler = h_rename},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_httpd, &uris[i]);
    }
    return true;
}

bool webfs_start(uint8_t band, const char *ssid, const char *pass)
{
    webfs_init();
    if (s_running) {
        webfs_stop();
    }

    wifi_survey_cancel();
    rssi_tracker_stop();
    wifi_scan_promisc_set(false);
    wifi_conn_disconnect();

    const char *use_ssid = (ssid != NULL && ssid[0] != '\0') ? ssid : "Flipper-C5";
    const char *use_pass = (pass != NULL && strlen(pass) >= 8u) ? pass : "12345678";
    uint8_t ch = (band == 0) ? 36u : 6u;

    esp_wifi_stop();
    esp_wifi_set_mode(WIFI_MODE_AP);
    esp_err_t err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ap wifi_start %s", esp_err_to_name(err));
        goto fail;
    }
    esp_wifi_set_band_mode(band == 0 ? WIFI_BAND_MODE_5G_ONLY : WIFI_BAND_MODE_2G_ONLY);

    wifi_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strncpy((char *)cfg.ap.ssid, use_ssid, sizeof(cfg.ap.ssid) - 1);
    cfg.ap.ssid_len = (uint8_t)strlen((const char *)cfg.ap.ssid);
    strncpy((char *)cfg.ap.password, use_pass, sizeof(cfg.ap.password) - 1);
    cfg.ap.channel = ch;
    cfg.ap.max_connection = 4;
    cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.ap.pmf_cfg.required = false;

    err = esp_wifi_set_config(WIFI_IF_AP, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ap set_config %s", esp_err_to_name(err));
        goto fail;
    }
    esp_wifi_set_ps(WIFI_PS_NONE);

    if (!start_httpd()) {
        goto fail;
    }

    portENTER_CRITICAL(&s_lock);
    s_band = band;
    s_channel = ch;
    s_clients = 0;
    s_rx_bytes = 0;
    s_tx_bytes = 0;
    s_job_pending = false;
    s_resp_ready = false;
    s_running = true;
    portEXIT_CRITICAL(&s_lock);

    ESP_LOGI(TAG, "WebFS AP started: SSID=%s %s ch=%u http://192.168.4.1", use_ssid, band == 0 ? "5GHz" : "2.4GHz", ch);
    return true;

fail:
    esp_wifi_stop();
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();
    esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
    return false;
}

void webfs_stop(void)
{
    if (!s_running && s_httpd == NULL) {
        return;
    }
    s_running = false;
    portENTER_CRITICAL(&s_lock);
    s_job_pending = false;
    s_resp_ready = false;
    s_clients = 0;
    portEXIT_CRITICAL(&s_lock);
    if (s_rpc_done != NULL) {
        xSemaphoreGive(s_rpc_done);
    }

    if (s_httpd != NULL) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }

    esp_wifi_stop();
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();
    esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
    esp_wifi_set_ps(WIFI_PS_NONE);
    ESP_LOGI(TAG, "WebFS AP stopped, Wi-Fi back to STA");
}

bool webfs_is_running(void)
{
    return s_running;
}

void webfs_get_status(uint8_t out[WIRE_FSTS_LEN])
{
    memset(out, 0, WIRE_FSTS_LEN);
    memcpy(out, "FSTS", 4);
    portENTER_CRITICAL(&s_lock);
    out[WIRE_FSTS_RUN] = s_running ? 1u : 0u;
    out[WIRE_FSTS_BAND] = s_band;
    out[WIRE_FSTS_CHAN] = s_channel;
    out[WIRE_FSTS_CLIENTS] = s_clients;
    out[WIRE_FSTS_IP + 0] = 192;
    out[WIRE_FSTS_IP + 1] = 168;
    out[WIRE_FSTS_IP + 2] = 4;
    out[WIRE_FSTS_IP + 3] = 1;
    uint32_t rx_kb = s_rx_bytes / 1024u;
    uint32_t tx_kb = s_tx_bytes / 1024u;
    portEXIT_CRITICAL(&s_lock);

    out[WIRE_FSTS_RXKB + 0] = (uint8_t)(rx_kb & 0xFFu);
    out[WIRE_FSTS_RXKB + 1] = (uint8_t)((rx_kb >> 8) & 0xFFu);
    out[WIRE_FSTS_RXKB + 2] = (uint8_t)((rx_kb >> 16) & 0xFFu);
    out[WIRE_FSTS_RXKB + 3] = (uint8_t)((rx_kb >> 24) & 0xFFu);
    out[WIRE_FSTS_TXKB + 0] = (uint8_t)(tx_kb & 0xFFu);
    out[WIRE_FSTS_TXKB + 1] = (uint8_t)((tx_kb >> 8) & 0xFFu);
    out[WIRE_FSTS_TXKB + 2] = (uint8_t)((tx_kb >> 16) & 0xFFu);
    out[WIRE_FSTS_TXKB + 3] = (uint8_t)((tx_kb >> 24) & 0xFFu);
}
