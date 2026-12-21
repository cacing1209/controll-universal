#include "web_config.h"

#include <stdio.h>
#include <string.h>
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "eth_uplink.h"

static const char *TAG = "web_config";

#define WEB_PORT_DEFAULT 1080
#define SCAN_MAX 24
#define URL_FORM_MAX (ETH_UPLINK_URL_MAX * 3) /* every URL byte may arrive percent-encoded */
#define FORM_MAX (URL_FORM_MAX + 64)          /* largest form: url (or ssid 32 + password 63), plus keys */
#define URL_MAXLEN 159 /* characters the URL field accepts */
_Static_assert(URL_MAXLEN + 1 == ETH_UPLINK_URL_MAX, "URL_MAXLEN must match the uplink buffer");

static httpd_handle_t s_server;
static char s_auth[96]; /* "Basic <base64(admin:password)>", "" = no login */

/*
 * Static page, plain HTML: no stylesheet, no layout rules, nothing the browser has to compute
 * beyond its own defaults. Tables draw their own borders (border=1) and the only colouring is a
 * <font color> around a status value. All data comes from /api/status and /api/scan and is
 * inserted with textContent, so an SSID from the air can never become markup.
 */
static const char PAGE[] =
    "<!DOCTYPE html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'><title>Controller</title>"
    "</head><body>"
    "<h1>Controller <small id=fw></small></h1>"
    "<table border=1 cellspacing=0 cellpadding=4 width=100%>"
    "<tr><th colspan=2 align=left>Status</th></tr><tbody id=st></tbody></table>"
    "<table border=1 cellspacing=0 cellpadding=4 width=100%>"
    "<tr><th align=left>WiFi</th></tr><tr><td>"
    "<button id=scan>Scan jaringan</button><div id=nets></div>"
    "<form id=f><p><input name=ssid id=ssid placeholder=SSID maxlength=32 size=32>"
    "<p><input name=password id=pw type=password placeholder='Password (kosong = jaringan terbuka)' "
    "maxlength=63 size=32>"
    "<p><button>Simpan &amp; connect</button> <span id=msg></span></form>"
    "</td></tr></table>"
    "<p>Ethernet tetap jalur utama; WiFi dipakai saat kabel/DHCP LAN putus. SSID kosong = WiFi mati."
    "<table border=1 cellspacing=0 cellpadding=4 width=100%>"
    "<tr><th align=left>Server</th></tr><tr><td>"
    "<form id=uf><p><input name=url id=url placeholder='http://host:port/path' maxlength=159 size=40>"
    "<p><button>Simpan URL</button> <span id=umsg></span></form>"
    "</td></tr></table>"
    "<p>Harus diawali http:// atau https://. Kosongkan lalu Simpan = kembali ke URL bawaan firmware. "
    "Pesan yang masih mengantri ikut dikirim ke URL baru."
    "<table border=1 cellspacing=0 cellpadding=4 width=100%>"
    "<tr><th align=left>Perangkat</th></tr><tr><td>"
    "<button id=rb>Restart controller</button> <button id=fr>Reset pabrik (hapus WiFi &amp; URL)</button> "
    "<span id=rmsg></span></td></tr></table>"
    "<p>Reset pabrik menghapus SSID, password WiFi dan URL server dari NVS, lalu board restart. "
    "Setelah itu semuanya kosong: atur ulang lewat AP <b>Controller-XXXX</b>."
    "<script>"
    "const $=id=>document.getElementById(id);"
    "const WS=['mati','menghubungkan...','terhubung','gagal, mencoba ulang'];"
    /* c: 'green' or 'red' for a status value, '' for plain text. */
    "function row(k,v,c){const r=$('st').insertRow(),a=r.insertCell(),b=r.insertCell();"
    "a.textContent=k;if(c){const f=document.createElement('font');f.color=c;f.textContent=v;"
    "b.append(f)}else b.textContent=v;return b}"
    "async function status(){try{const s=await(await fetch('/api/status')).json();$('st').innerHTML='';"
    "row('Jalur aktif',{eth:'Ethernet',wifi:'WiFi',none:'tidak ada'}[s.active],s.active=='none'?'red':'green');"
    "row('Ethernet',s.eth_link?(s.eth_ip||'kabel ok, menunggu DHCP'):'kabel lepas',s.eth_ip?'green':'red');"
    "row('WiFi',s.wifi_ssid?s.wifi_ssid+' - '+WS[s.wifi_state]+(s.wifi_state==3?' (reason '+s.wifi_reason+')':''):'mati',"
    "s.wifi_state==2?'green':s.wifi_state==3?'red':'');"
    "if(s.wifi_ip)row('IP WiFi',s.wifi_ip+' ('+s.wifi_rssi+' dBm)');"
    "row('Server',s.server_ok?'ok':'tidak terhubung',s.server_ok?'green':'red');"
    /* The URL is a link so it can be opened; the text is still set with textContent. */
    "const u=row('URL',s.server_url?'':'belum diatur',s.server_url?'':'red');"
    "if(s.server_url){const a=document.createElement('a');a.href=s.server_url;a.textContent=s.server_url;"
    "u.append(a);if(s.url_default)u.append(' (bawaan)')}"
    "if(s.url_default&&s.server_url)$('url').placeholder=s.server_url;"
    "if(!$('url').dataset.set){$('url').value=s.url_default?'':s.server_url;$('url').dataset.set=1}"
    "row('Antrian',s.queued+' pesan');if(s.ap_on)row('Setup AP',s.ap_ssid+' ('+s.ap_clients+' klien)');"
    "row('Firmware',s.fw+' (build '+s.fw_built+', IDF '+s.idf+')');"
    "$('fw').textContent=s.fw;"
    "}catch(e){}}"
    "$('scan').onclick=async()=>{$('scan').disabled=1;$('nets').textContent='scanning...';"
    "try{const r=await fetch('/api/scan');if(!r.ok)throw 0;const l=await r.json();$('nets').textContent='';"
    "if(!l.length)$('nets').textContent='tidak ada jaringan';"
    "for(const n of l){const d=document.createElement('div'),b=document.createElement('button');"
    "b.type='button';b.textContent=n.ssid+'  '+n.rssi+' dBm  ch'+n.ch+(n.secure?'  \\u{1F512}':'');"
    "b.onclick=()=>{$('ssid').value=n.ssid;$('pw').value='';$('pw').focus()};d.append(b);$('nets').append(d)}"
    "}catch(e){$('nets').textContent='scan gagal'}$('scan').disabled=0};"
    "$('f').onsubmit=async e=>{e.preventDefault();$('msg').textContent='menyimpan...';"
    "const r=await fetch('/api/wifi',{method:'POST',body:new URLSearchParams(new FormData($('f')))});"
    "$('msg').textContent=r.ok?'tersimpan, menghubungkan...':'gagal: '+await r.text();status()};"
    "$('uf').onsubmit=async e=>{e.preventDefault();$('umsg').textContent='menyimpan...';"
    "const r=await fetch('/api/url',{method:'POST',body:new URLSearchParams(new FormData($('uf')))});"
    "$('umsg').textContent=r.ok?'tersimpan':'gagal: '+await r.text();status()};"
    "$('rb').onclick=async()=>{if(!confirm('Restart controller sekarang?'))return;"
    "$('rb').disabled=1;$('rmsg').textContent='restarting...';"
    "try{await fetch('/api/restart',{method:'POST'})}catch(e){}"
    "setTimeout(()=>location.reload(),6000)};"
    "$('fr').onclick=async()=>{"
    "if(!confirm('Hapus SSID, password WiFi dan URL server, lalu restart?'))return;"
    "$('fr').disabled=1;$('rmsg').textContent='mereset...';"
    "try{const r=await fetch('/api/reset',{method:'POST'});"
    "$('rmsg').textContent=r.ok?'direset, restarting...':'gagal: '+await r.text()}catch(e){}"
    "setTimeout(()=>location.reload(),6000)};"
    "status();setInterval(status,2000);"
    "</script></body></html>";

static bool authorized(httpd_req_t *req)
{
    if (s_auth[0] == '\0') {
        return true;
    }
    char got[sizeof(s_auth)];
    if (httpd_req_get_hdr_value_str(req, "Authorization", got, sizeof(got)) == ESP_OK && strcmp(got, s_auth) == 0) {
        return true;
    }
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"Controller\"");
    httpd_resp_sendstr(req, "login required");
    return false;
}

/* Appends s as a JSON string literal; SSIDs are arbitrary bytes from the air. */
static void json_str(char **p, char *end, const char *s)
{
    char *o = *p;
    if (o < end) {
        *o++ = '"';
    }
    for (; *s && o + 7 < end; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            *o++ = '\\';
            *o++ = (char)c;
        } else if (c < 0x20) {
            o += sprintf(o, "\\u%04x", c);
        } else {
            *o++ = (char)c;
        }
    }
    if (o < end) {
        *o++ = '"';
    }
    *p = o;
}

static void json_ip(char **p, char *end, esp_ip4_addr_t ip)
{
    char buf[16] = "";
    if (ip.addr) {
        snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip));
    }
    json_str(p, end, buf);
}

static esp_err_t send_json(httpd_req_t *req, const char *json, size_t len)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, len);
}

static esp_err_t page_get(httpd_req_t *req)
{
    if (!authorized(req)) {
        return ESP_OK;
    }
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, PAGE, sizeof(PAGE) - 1);
}

static esp_err_t status_get(httpd_req_t *req)
{
    if (!authorized(req)) {
        return ESP_OK;
    }
    eth_uplink_status_t s;
    if (eth_uplink_get_status(&s) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "uplink not running");
    }
    static const char *const ACTIVE[] = {"none", "eth", "wifi"};
    char buf[1024], *p = buf, *end = buf + sizeof(buf) - 1;
    p += sprintf(p, "{\"active\":\"%s\",\"eth_link\":%s,\"eth_ip\":", ACTIVE[s.active], s.eth_link ? "true" : "false");
    json_ip(&p, end, s.eth_ip);
    p += sprintf(p, ",\"wifi_ssid\":");
    json_str(&p, end, s.wifi_ssid);
    p += sprintf(p, ",\"wifi_state\":%d,\"wifi_reason\":%u,\"wifi_rssi\":%d,\"wifi_ip\":", s.wifi_state, s.wifi_reason,
                 s.wifi_rssi);
    json_ip(&p, end, s.wifi_ip);
    p += sprintf(p, ",\"ap_on\":%s,\"ap_ssid\":", s.ap_on ? "true" : "false");
    json_str(&p, end, s.ap_ssid);
    p += sprintf(p, ",\"ap_clients\":%d,\"server_ok\":%s,\"url_default\":%s,\"server_url\":", s.ap_clients,
                 s.server_ok ? "true" : "false", s.url_default ? "true" : "false");
    json_str(&p, end, s.server_url);
    const esp_app_desc_t *app = esp_app_get_description();
    p += snprintf(p, end - p, ",\"queued\":%u,\"fw\":", (unsigned)s.queued);
    json_str(&p, end, app->version);
    p += sprintf(p, ",\"fw_built\":");
    char built[40];
    snprintf(built, sizeof(built), "%s %s", app->date, app->time);
    json_str(&p, end, built);
    p += sprintf(p, ",\"idf\":");
    json_str(&p, end, app->idf_ver);
    *p++ = '}';
    return send_json(req, buf, p - buf);
}

/*
 * Identity for network discovery (server/scan_controller.py): answered without login so a scan
 * can tell this controller apart from any other device that happens to listen on the same port.
 */
static esp_err_t id_get(httpd_req_t *req)
{
    eth_uplink_status_t s;
    if (eth_uplink_get_status(&s) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "uplink not running");
    }
    const esp_app_desc_t *app = esp_app_get_description();
    char buf[256], *p = buf, *end = buf + sizeof(buf) - 1;
    p += sprintf(p, "{\"device\":\"controller_master\",\"fw\":");
    json_str(&p, end, app->version);
    p += sprintf(p, ",\"name\":");
    json_str(&p, end, app->project_name);
    p += snprintf(p, end - p, ",\"server_ok\":%s,\"queued\":%u,\"eth_ip\":", s.server_ok ? "true" : "false",
                  (unsigned)s.queued);
    json_ip(&p, end, s.eth_ip);
    p += sprintf(p, ",\"wifi_ip\":");
    json_ip(&p, end, s.wifi_ip);
    *p++ = '}';
    return send_json(req, buf, p - buf);
}

static esp_err_t scan_get(httpd_req_t *req)
{
    if (!authorized(req)) {
        return ESP_OK;
    }
    eth_uplink_ap_t aps[SCAN_MAX];
    uint16_t n = SCAN_MAX;
    esp_err_t err = eth_uplink_wifi_scan(aps, &n);
    if (err != ESP_OK) {
        httpd_resp_set_status(req, err == ESP_ERR_INVALID_STATE ? "409 Conflict" : "500 Internal Server Error");
        return httpd_resp_sendstr(req, esp_err_to_name(err));
    }
    /* Each entry: escaped SSID (<= 32 * 6) + fixed fields. */
    char *buf = malloc(SCAN_MAX * 256 + 4);
    if (buf == NULL) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no mem");
    }
    char *p = buf, *end = buf + SCAN_MAX * 256 + 3;
    *p++ = '[';
    for (uint16_t i = 0; i < n; i++) {
        p += sprintf(p, "%s{\"ssid\":", i ? "," : "");
        json_str(&p, end, aps[i].ssid);
        p += sprintf(p, ",\"rssi\":%d,\"ch\":%u,\"secure\":%s}", aps[i].rssi, aps[i].channel,
                     aps[i].secure ? "true" : "false");
    }
    *p++ = ']';
    err = send_json(req, buf, p - buf);
    free(buf);
    return err;
}

static int hex(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/* application/x-www-form-urlencoded value: '+' is space, %XX a byte. In place. */
static bool url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') {
            *o++ = ' ';
        } else if (*s == '%') {
            int h = hex(s[1]), l = h < 0 ? -1 : hex(s[2]);
            if (l < 0) {
                return false;
            }
            *o++ = (char)(h << 4 | l);
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = '\0';
    return true;
}

/* Reads the whole body into out (caller sized it to FORM_MAX + 1 and checked content_len). */
static bool recv_form(httpd_req_t *req, char *out)
{
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, out + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return false;
        }
        got += r;
    }
    out[got] = '\0';
    return true;
}

static esp_err_t wifi_post(httpd_req_t *req)
{
    if (!authorized(req)) {
        return ESP_OK;
    }
    char body[FORM_MAX + 1];
    if (req->content_len > FORM_MAX) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "form too large");
    }
    if (!recv_form(req, body)) {
        return ESP_FAIL;
    }

    char ssid[32 * 3 + 1] = "", pass[63 * 3 + 1] = "";
    esp_err_t e1 = httpd_query_key_value(body, "ssid", ssid, sizeof(ssid));
    esp_err_t e2 = httpd_query_key_value(body, "password", pass, sizeof(pass));
    if ((e1 != ESP_OK && e1 != ESP_ERR_NOT_FOUND) || (e2 != ESP_OK && e2 != ESP_ERR_NOT_FOUND) || !url_decode(ssid) ||
        !url_decode(pass)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad form");
    }
    if (strlen(ssid) > 32 || (pass[0] && (strlen(pass) < 8 || strlen(pass) > 63))) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "SSID maks 32 karakter, password kosong atau 8-63 karakter");
    }
    esp_err_t err = eth_uplink_set_wifi(ssid, pass);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t url_post(httpd_req_t *req)
{
    if (!authorized(req)) {
        return ESP_OK;
    }
    char body[FORM_MAX + 1];
    if (req->content_len > FORM_MAX) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "form too large");
    }
    if (!recv_form(req, body)) {
        return ESP_FAIL;
    }

    char url[URL_FORM_MAX + 1] = "";
    esp_err_t e = httpd_query_key_value(body, "url", url, sizeof(url));
    if ((e != ESP_OK && e != ESP_ERR_NOT_FOUND) || !url_decode(url)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad form");
    }
    /* An empty field erases the saved URL and brings back the firmware default. */
    esp_err_t err = eth_uplink_set_url(url);
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "URL harus http:// atau https:// dengan host, maks 159 karakter");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }
    return httpd_resp_sendstr(req, "ok");
}

static void restart_now(void *arg)
{
    ESP_LOGW(TAG, "restart requested from the web page");
    esp_restart();
}

/* Answers first, then reboots from a timer so the browser sees the response. */
static esp_err_t restart_post(httpd_req_t *req)
{
    if (!authorized(req)) {
        return ESP_OK;
    }
    esp_err_t err = httpd_resp_sendstr(req, "restarting");
    const esp_timer_create_args_t args = {.callback = restart_now, .name = "restart"};
    esp_timer_handle_t t;
    if (esp_timer_create(&args, &t) == ESP_OK) {
        esp_timer_start_once(t, 500 * 1000);
    } else {
        esp_restart();
    }
    return err;
}

static void reset_now(void *arg)
{
    ESP_LOGW(TAG, "factory reset requested from the web page");
    esp_restart();
}

/* Erases the saved WiFi network and server URL, answers, then reboots into the factory state. */
static esp_err_t reset_post(httpd_req_t *req)
{
    if (!authorized(req)) {
        return ESP_OK;
    }
    esp_err_t err = eth_uplink_factory_reset();
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
    }
    err = httpd_resp_sendstr(req, "reset");
    const esp_timer_create_args_t args = {.callback = reset_now, .name = "factory_reset"};
    esp_timer_handle_t t;
    if (esp_timer_create(&args, &t) == ESP_OK) {
        esp_timer_start_once(t, 500 * 1000);
    } else {
        esp_restart();
    }
    return err;
}

/* Unknown paths (/login, /index.html, ...) land on the page instead of a bare 404. */
static esp_err_t not_found(httpd_req_t *req, httpd_err_code_t err)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    return httpd_resp_send(req, NULL, 0);
}

esp_err_t web_config_start(const web_config_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg, ESP_ERR_INVALID_ARG, TAG, "cfg required");
    ESP_RETURN_ON_FALSE(s_server == NULL, ESP_ERR_INVALID_STATE, TAG, "already started");
    if (cfg->password && cfg->password[0]) {
        char cred[80];
        int n = snprintf(cred, sizeof(cred), "admin:%s", cfg->password);
        ESP_RETURN_ON_FALSE(n > 0 && n < (int)sizeof(cred), ESP_ERR_INVALID_ARG, TAG, "password too long");
        size_t olen;
        strcpy(s_auth, "Basic ");
        ESP_RETURN_ON_FALSE(mbedtls_base64_encode((unsigned char *)s_auth + 6, sizeof(s_auth) - 6, &olen,
                                                  (const unsigned char *)cred, n) == 0,
                            ESP_ERR_INVALID_ARG, TAG, "password too long");
    }

    uint16_t port = cfg->port ? cfg->port : WEB_PORT_DEFAULT;
    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.core_id = cfg->core_id;
    http_cfg.server_port = port;
    /* Default ctrl port 32768 is fine, but keep it distinct from a user-chosen server port. */
    http_cfg.ctrl_port = port == ESP_HTTPD_DEF_CTRL_PORT ? ESP_HTTPD_DEF_CTRL_PORT + 1 : ESP_HTTPD_DEF_CTRL_PORT;
    http_cfg.stack_size = 6144;    /* scan handler keeps SCAN_MAX records on the stack */
    http_cfg.max_open_sockets = 4; /* leave lwIP sockets for the uplink client */
    http_cfg.lru_purge_enable = true;
    http_cfg.max_uri_handlers = 8;
    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &http_cfg), TAG, "httpd start");

    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_get},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_get},
        {.uri = "/api/scan", .method = HTTP_GET, .handler = scan_get},
        {.uri = "/api/id", .method = HTTP_GET, .handler = id_get},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = wifi_post},
        {.uri = "/api/url", .method = HTTP_POST, .handler = url_post},
        {.uri = "/api/restart", .method = HTTP_POST, .handler = restart_post},
        {.uri = "/api/reset", .method = HTTP_POST, .handler = reset_post},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_server, &uris[i]), TAG, "register %s", uris[i].uri);
    }
    ESP_RETURN_ON_ERROR(httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, not_found), TAG, "404 handler");
    ESP_LOGI(TAG, "web config on port %u%s", port, s_auth[0] ? " (login admin)" : " (no login)");
    return ESP_OK;
}
