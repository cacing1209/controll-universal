#include "eth_uplink.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "controller_log.h"
#include "link_proto.h"

#if !CONFIG_ETH_USE_ESP32_EMAC
#error "eth_uplink needs the internal EMAC (ESP32 / ESP32-P4, e.g. WT32-ETH01); this target has none"
#endif

static const char *TAG = "eth_uplink";

#define BIT_ETH_IP     BIT0
#define BIT_WIFI_IP    BIT1
#define BIT_ANY_IP     (BIT_ETH_IP | BIT_WIFI_IP)
#define BIT_NET_CHANGE BIT2 /* interface gained/lost its IP, or the URL changed: reopen the client */
#define BIT_STA_DOWN   BIT3 /* station reported a disconnect */
/* Below Ethernet (50) so the default route (and its DNS) is Ethernet whenever it has an IP. */
#define WIFI_ROUTE_PRIO 20
#define BACKOFF_MIN_MS 250
#define BACKOFF_MAX_MS 10000
#define RECONNECT_MIN_MS 1000
/* Failed attempts scan all channels, which stalls the setup AP; back off so it stays usable. */
#define RECONNECT_MAX_MS 30000
#define AP_AFTER_NO_IP_S 15
#define AP_MAX_CLIENTS 2
#define NVS_NS "uplink"

static eth_uplink_config_t s_cfg;
static EventGroupHandle_t s_events;
static TaskHandle_t s_task;
static volatile bool s_server_ok; /* last exchange with the server succeeded */
static esp_netif_t *s_eth_netif, *s_sta_netif;
static volatile bool s_eth_link;
static esp_eth_handle_t s_eth_handle;

/* Server URL. s_url changes only in eth_uplink_set_url, under s_api_lock; s_url_def is the
 * compiled-in default the saved value falls back to when it is erased. */
static char s_url[ETH_UPLINK_URL_MAX], s_url_def[ETH_UPLINK_URL_MAX];
static volatile bool s_url_is_default;

/* Station. s_ssid/s_pass change only in eth_uplink_set_wifi, under s_api_lock. */
static SemaphoreHandle_t s_api_lock;
static char s_ssid[33], s_pass[64];
static volatile eth_uplink_wifi_state_t s_wifi_state;
static volatile uint8_t s_wifi_reason;
static volatile bool s_hold_reconnect; /* scan or reconfiguration in progress */
static uint32_t s_reconnect_ms = RECONNECT_MIN_MS;
static esp_timer_handle_t s_reconnect_timer, s_supervisor_timer;

/* Setup AP, switched only from the supervisor timer. */
static char s_ap_ssid[33], s_ap_pass[64];
static volatile bool s_ap_on;
static volatile int s_ap_clients;

static bool password_valid(const char *pw)
{
    size_t n = pw ? strlen(pw) : 0;
    return n == 0 || (n >= 8 && n <= 63);
}

/* Only what esp_http_client can reach: the scheme it is built for, and a host behind it. */
static bool url_valid(const char *url)
{
    size_t n = url ? strlen(url) : 0;
    if (n == 0 || n >= ETH_UPLINK_URL_MAX) {
        return false;
    }
    const char *host = strncmp(url, "http://", 7) == 0    ? url + 7
                       : strncmp(url, "https://", 8) == 0 ? url + 8
                                                          : NULL;
    return host && *host && *host != '/';
}

/* An empty URL means "no server configured": nothing is sent and the LED never shows "server ok". */
static volatile bool s_url_set;

/*
 * IP bits that still mean something right now. A DHCP lease survives the cable being pulled
 * (ESP_NETIF_IP_LOST_TIMER_INTERVAL is 120 s), so an Ethernet IP only counts while the PHY
 * reports link up.
 */
static EventBits_t live_bits(void)
{
    EventBits_t bits = xEventGroupGetBits(s_events);
    return s_eth_link ? bits : bits & ~BIT_ETH_IP;
}

static void ip_lost(EventBits_t bit)
{
    EventBits_t left = xEventGroupClearBits(s_events, bit) & ~bit;
    if ((left & BIT_ANY_IP) == 0) {
        s_server_ok = false;
    }
    xEventGroupSetBits(s_events, BIT_NET_CHANGE);
}

static void sta_connect(void)
{
    if (s_hold_reconnect) {
        return;
    }
    if (s_ssid[0] == '\0') {
        s_wifi_state = ETH_UPLINK_WIFI_OFF;
        return;
    }
    s_wifi_state = ETH_UPLINK_WIFI_CONNECTING;
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        DBG_LOGD(TAG, "wifi connect: %s", esp_err_to_name(err));
    }
}

static void reconnect_cb(void *arg)
{
    /* Runs in the esp_timer task: the connect may have succeeded after this was scheduled. */
    if (s_wifi_state != ETH_UPLINK_WIFI_CONNECTED) {
        sta_connect();
    }
}

static void schedule_reconnect(void)
{
    if (s_hold_reconnect || s_ssid[0] == '\0') {
        return;
    }
    esp_timer_stop(s_reconnect_timer); /* not running is fine */
    esp_timer_start_once(s_reconnect_timer, (uint64_t)s_reconnect_ms * 1000);
    s_reconnect_ms = s_reconnect_ms * 2 > RECONNECT_MAX_MS ? RECONNECT_MAX_MS : s_reconnect_ms * 2;
}

/* Stop the station (and its retries) so it can be scanned with or reconfigured. */
static void sta_pause(void)
{
    s_hold_reconnect = true;
    esp_timer_stop(s_reconnect_timer);
    xEventGroupClearBits(s_events, BIT_STA_DOWN);
    if (esp_wifi_disconnect() == ESP_OK && s_wifi_state != ETH_UPLINK_WIFI_OFF) {
        xEventGroupWaitBits(s_events, BIT_STA_DOWN, pdTRUE, pdTRUE, pdMS_TO_TICKS(1000));
    }
}

static void sta_resume(void)
{
    s_hold_reconnect = false;
    s_reconnect_ms = RECONNECT_MIN_MS;
    sta_connect();
}

static esp_err_t sta_apply_config(void)
{
    wifi_config_t c = {0};
    memcpy(c.sta.ssid, s_ssid, strlen(s_ssid)); /* 32 chars fill the field without NUL: allowed */
    strcpy((char *)c.sta.password, s_pass);
    return esp_wifi_set_config(WIFI_IF_STA, &c);
}

static void ap_set(bool on)
{
    if (on == s_ap_on) {
        return;
    }
    if (on) {
        wifi_config_t c = {
            .ap = {
                .ssid_len = (uint8_t)strlen(s_ap_ssid),
                .max_connection = AP_MAX_CLIENTS,
                .authmode = s_ap_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
            },
        };
        memcpy(c.ap.ssid, s_ap_ssid, c.ap.ssid_len);
        strcpy((char *)c.ap.password, s_ap_pass);
        esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (err == ESP_OK) {
            err = esp_wifi_set_config(WIFI_IF_AP, &c);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "setup AP: %s", esp_err_to_name(err));
            return;
        }
        ESP_LOGW(TAG, "no uplink for %d s: setup AP \"%s\" up, open http://192.168.4.1", AP_AFTER_NO_IP_S, s_ap_ssid);
    } else {
        esp_wifi_set_mode(WIFI_MODE_STA);
        s_ap_clients = 0;
        ESP_LOGI(TAG, "uplink back: setup AP off");
    }
    s_ap_on = on;
}

/* 1 Hz: setup AP after AP_AFTER_NO_IP_S without any IP, off again once an uplink is back and nobody uses it. */
static void supervisor_cb(void *arg)
{
    static int no_ip_s;
    if (live_bits() & BIT_ANY_IP) {
        no_ip_s = 0;
        if (s_ap_on && s_ap_clients == 0) {
            ap_set(false);
        }
    } else if (++no_ip_s >= AP_AFTER_NO_IP_S) {
        ap_set(true);
    }
}

static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id) {
    case ETHERNET_EVENT_CONNECTED: {
        /*
         * Half duplex on a switch port that runs full duplex collides on every simultaneous
         * transmission: broadcasts (ARP, DHCP) still get through while unicast replies are lost,
         * which looks like a dead web server on a board whose uplink still works now and then.
         */
        eth_speed_t speed = ETH_SPEED_10M;
        eth_duplex_t duplex = ETH_DUPLEX_HALF;
        esp_eth_ioctl(s_eth_handle, ETH_CMD_G_SPEED, &speed);
        esp_eth_ioctl(s_eth_handle, ETH_CMD_G_DUPLEX_MODE, &duplex);
        ESP_LOGI(TAG, "eth link up: %s Mbps %s duplex", speed == ETH_SPEED_100M ? "100" : "10",
                 duplex == ETH_DUPLEX_FULL ? "full" : "half");
        if (duplex != ETH_DUPLEX_FULL) {
            ESP_LOGW(TAG, "half duplex: unicast replies will be lost; check the cable and the switch port");
        }
        s_eth_link = true;
        break;
    }
    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "eth link down");
        s_eth_link = false;
        ip_lost(BIT_ETH_IP);
        break;
    default:
        break;
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id) {
    case WIFI_EVENT_STA_START:
        sta_connect();
        break;
    case WIFI_EVENT_STA_CONNECTED:
        ESP_LOGI(TAG, "wifi connected to %s", s_ssid);
        s_wifi_state = ETH_UPLINK_WIFI_CONNECTED;
        s_wifi_reason = 0;
        s_reconnect_ms = RECONNECT_MIN_MS;
        /* A retry scheduled by an earlier failed attempt would kick this connection. */
        esp_timer_stop(s_reconnect_timer);
        break;
    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *ev = data;
        bool was_connected = s_wifi_state == ETH_UPLINK_WIFI_CONNECTED;
        if (was_connected) {
            ip_lost(BIT_WIFI_IP);
        }
        xEventGroupSetBits(s_events, BIT_STA_DOWN);
        if (s_hold_reconnect) {
            break; /* our own disconnect: sta_resume reconnects */
        }
        s_wifi_state = ETH_UPLINK_WIFI_DISCONNECTED;
        s_wifi_reason = ev->reason;
        if (was_connected) {
            ESP_LOGW(TAG, "wifi disconnected (reason %d), reconnecting", ev->reason);
        } else {
            DBG_LOGD(TAG, "wifi connect to %s failed (reason %d), retry in %" PRIu32 " ms", s_ssid, ev->reason,
                     s_reconnect_ms);
        }
        schedule_reconnect();
        break;
    }
    case WIFI_EVENT_AP_STACONNECTED:
        s_ap_clients++;
        DBG_LOGI(TAG, "setup AP: client joined (%d)", s_ap_clients);
        break;
    case WIFI_EVENT_AP_STADISCONNECTED:
        if (s_ap_clients > 0) {
            s_ap_clients--;
        }
        DBG_LOGI(TAG, "setup AP: client left (%d)", s_ap_clients);
        break;
    default:
        break;
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id) {
    case IP_EVENT_ETH_GOT_IP:
    case IP_EVENT_STA_GOT_IP: {
        const ip_event_got_ip_t *ev = data;
        ESP_LOGI(TAG, "%s got ip " IPSTR " gw " IPSTR, id == IP_EVENT_ETH_GOT_IP ? "eth" : "wifi",
                 IP2STR(&ev->ip_info.ip), IP2STR(&ev->ip_info.gw));
        xEventGroupSetBits(s_events, (id == IP_EVENT_ETH_GOT_IP ? BIT_ETH_IP : BIT_WIFI_IP) | BIT_NET_CHANGE);
        break;
    }
    case IP_EVENT_ETH_LOST_IP:
        ESP_LOGW(TAG, "eth lost ip");
        ip_lost(BIT_ETH_IP);
        break;
    case IP_EVENT_STA_LOST_IP:
        ESP_LOGW(TAG, "wifi lost ip");
        ip_lost(BIT_WIFI_IP);
        break;
    default:
        break;
    }
}

static esp_err_t eth_driver_start(void)
{
    if (s_cfg.phy_power_gpio >= 0) {
        gpio_config_t io = {.pin_bit_mask = BIT64(s_cfg.phy_power_gpio), .mode = GPIO_MODE_OUTPUT};
        ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "phy power gpio");
        gpio_set_level(s_cfg.phy_power_gpio, 1);
        vTaskDelay(pdMS_TO_TICKS(10)); /* oscillator start-up */
    }

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    mac_cfg.flags |= ETH_MAC_FLAG_PIN_TO_CORE;
    eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_cfg.smi_gpio.mdc_num = s_cfg.mdc_gpio;
    emac_cfg.smi_gpio.mdio_num = s_cfg.mdio_gpio;
    emac_cfg.clock_config.rmii.clock_mode = EMAC_CLK_EXT_IN;
    emac_cfg.clock_config.rmii.clock_gpio = s_cfg.rmii_clk_gpio;

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = s_cfg.phy_addr;
    phy_cfg.reset_gpio_num = -1;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);
    ESP_RETURN_ON_FALSE(mac, ESP_FAIL, TAG, "create MAC failed");
    esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_cfg);
    if (phy == NULL) {
        mac->del(mac);
        ESP_LOGE(TAG, "create PHY failed");
        return ESP_FAIL;
    }
    esp_eth_handle_t eth = NULL;
    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_err_t err = esp_eth_driver_install(&eth_cfg, &eth);
    if (err != ESP_OK) {
        mac->del(mac);
        phy->del(phy);
        ESP_LOGE(TAG, "driver install: %s", esp_err_to_name(err));
        return err;
    }
    s_eth_handle = eth; /* ETHERNET_EVENT_CONNECTED reads the negotiated speed/duplex from it */

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    s_eth_netif = esp_netif_new(&netif_cfg);
    ESP_RETURN_ON_FALSE(s_eth_netif, ESP_FAIL, TAG, "netif new");
    ESP_RETURN_ON_ERROR(esp_netif_attach(s_eth_netif, esp_eth_new_netif_glue(eth)), TAG, "netif attach");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL), TAG, "eth evt");
    return esp_eth_start(eth);
}

/* Saved network wins over the config default; an empty saved SSID means "station off". */
static void load_wifi_credentials(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(s_ssid);
        bool found = nvs_get_str(h, "ssid", s_ssid, &n) == ESP_OK;
        n = sizeof(s_pass);
        if (!found || nvs_get_str(h, "pass", s_pass, &n) != ESP_OK) {
            s_pass[0] = '\0';
        }
        nvs_close(h);
        if (found) {
            ESP_LOGI(TAG, "wifi network from nvs: \"%s\"", s_ssid);
            return;
        }
    }
    strcpy(s_ssid, s_cfg.wifi_ssid ? s_cfg.wifi_ssid : "");
    strcpy(s_pass, s_cfg.wifi_password ? s_cfg.wifi_password : "");
}

/* A saved URL wins over the config default; no saved key means the default is in use. */
static void load_server_url(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof(s_url);
        bool found = nvs_get_str(h, "url", s_url, &n) == ESP_OK && url_valid(s_url);
        nvs_close(h);
        if (found) {
            s_url_is_default = false;
            s_url_set = true;
            ESP_LOGI(TAG, "server url from nvs: %s", s_url);
            return;
        }
    }
    strcpy(s_url, s_url_def);
    s_url_is_default = true;
    s_url_set = s_url[0] != '\0';
    if (!s_url_set) {
        ESP_LOGW(TAG, "no server url set: messages stay queued until one is saved from the web page");
    }
}

/* Station (backup uplink, DHCP, lower route priority) plus the on-demand setup AP. */
static esp_err_t wifi_start(void)
{
    load_wifi_credentials();

    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_WIFI_STA();
    base.route_prio = WIFI_ROUTE_PRIO;
    s_sta_netif = esp_netif_create_wifi(WIFI_IF_STA, &base);
    ESP_RETURN_ON_FALSE(s_sta_netif, ESP_FAIL, TAG, "wifi sta netif");
    ESP_RETURN_ON_FALSE(esp_netif_create_default_wifi_ap(), ESP_FAIL, TAG, "wifi ap netif");
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "wifi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_default_wifi_sta_handlers(), TAG, "wifi handlers");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL), TAG,
                        "wifi evt");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "wifi storage"); /* we keep our own NVS copy */
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "wifi mode");
    ESP_RETURN_ON_ERROR(sta_apply_config(), TAG, "wifi config");

    uint8_t mac[6];
    ESP_RETURN_ON_ERROR(esp_wifi_get_mac(WIFI_IF_AP, mac), TAG, "ap mac");
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "Controller-%02X%02X", mac[4], mac[5]);

    const esp_timer_create_args_t reconnect = {.callback = reconnect_cb, .name = "wifi_retry"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&reconnect, &s_reconnect_timer), TAG, "timer");
    const esp_timer_create_args_t supervisor = {.callback = supervisor_cb, .name = "uplink_sup"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&supervisor, &s_supervisor_timer), TAG, "timer");

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "wifi start");
    /* Gateway is mains powered; modem sleep would add up to a beacon interval of latency. */
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "wifi ps");
    return esp_timer_start_periodic(s_supervisor_timer, 1000 * 1000);
}

/*
 * A TLS handshake costs ~2 s on this chip (see sdkconfig.defaults), so a connection is worth far
 * more than one message. esp_http_client_perform() fails both when the socket is dead and when the
 * server merely answered too slowly; closing on the first failure throws away a healthy session
 * for every hiccup and stalls the queue for the next handshake.
 *
 * So a failure is tolerated once: the next message retries on the same connection. Only when that
 * retry fails too is the socket assumed dead and closed, which also bounds the damage -- after a
 * close the client reconnects on the following perform() and never loops on a stale socket.
 */
static int s_post_fails;

static void transport_failed(esp_http_client_handle_t http, const char *what)
{
    if (++s_post_fails >= 2) {
        DBG_LOGW(TAG, "%s: second failure in a row, dropping the connection", what);
        esp_http_client_close(http);
        s_post_fails = 0;
    }
    s_server_ok = false;
}

/* Returns true when the server acknowledged the message with 2xx. */
static bool post_msg(esp_http_client_handle_t http, const link_msg_t *msg)
{
    esp_http_client_set_post_field(http, msg->payload, msg->len);
    esp_err_t err = esp_http_client_perform(http);
    if (err != ESP_OK) {
        DBG_LOGW(TAG, "POST %s failed: %s", msg->payload, esp_err_to_name(err));
        transport_failed(http, "post");
        return false;
    }
    int status = esp_http_client_get_status_code(http);
    if (status < 200 || status >= 300) {
        DBG_LOGW(TAG, "POST %s -> HTTP %d", msg->payload, status);
        s_post_fails = 0; /* the server answered: the connection is fine, the message is not */
        s_server_ok = false;
        return false;
    }
    DBG_LOGD(TAG, "POST %s -> %d", msg->payload, status);
    s_post_fails = 0;
    s_server_ok = true;
    return true;
}

/*
 * Idle health check: GET on the same URL. Any answer below 500 means the server itself replied
 * (the test server answers 405); 5xx comes from a proxy/tunnel whose backend is down.
 */
static void probe_server(esp_http_client_handle_t http)
{
    esp_http_client_set_method(http, HTTP_METHOD_GET);
    esp_http_client_set_post_field(http, NULL, 0);
    esp_err_t err = esp_http_client_perform(http);
    int status = err == ESP_OK ? esp_http_client_get_status_code(http) : 0;
    esp_http_client_set_method(http, HTTP_METHOD_POST);
    esp_http_client_set_header(http, "Content-Type", "application/json");
    bool ok = err == ESP_OK && status > 0 && status < 500;
    if (ok != s_server_ok) {
        if (ok) {
            ESP_LOGI(TAG, "server reachable (HTTP %d)", status);
        } else {
            ESP_LOGW(TAG, "server unreachable: %s, HTTP %d", esp_err_to_name(err), status);
        }
    }
    if (err != ESP_OK) {
        transport_failed(http, "probe");
        return; /* transport_failed already cleared s_server_ok */
    }
    s_post_fails = 0; /* the server answered, whatever the status */
    s_server_ok = ok;
}

/*
 * HTTP client whose socket is bound to one interface. The default route alone is not enough:
 * when Ethernet and WiFi share a subnet, lwIP sends LAN destinations out of whichever interface
 * matches the subnet first, which is WiFi (added last).
 *
 * IPv4 only: SO_BINDTODEVICE picks the interface, but on a dual-stack host getaddrinfo(AF_UNSPEC)
 * may hand back the AAAA record of a server that is reachable over IPv4 from this LAN. The board
 * has no global IPv6 address (LWIP_IPV6_AUTOCONFIG off), so connect() to it only ever ends in the
 * 5 s "select() timeout" seen in the logs, one lost exchange per attempt.
 */
static esp_http_client_handle_t http_open(eth_uplink_iface_t iface)
{
    struct ifreq ifr = {0};
    char url[ETH_UPLINK_URL_MAX];
    esp_netif_get_netif_impl_name(iface == ETH_UPLINK_IF_ETH ? s_eth_netif : s_sta_netif, ifr.ifr_name);
    xSemaphoreTake(s_api_lock, portMAX_DELAY);
    strcpy(url, s_url);
    xSemaphoreGive(s_api_lock);
    esp_http_client_config_t http_cfg = {
        .url = url, /* parsed and copied by esp_http_client_init */
        .method = HTTP_METHOD_POST,
        .timeout_ms = s_cfg.http_timeout_ms,
        .keep_alive_enable = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .if_name = &ifr, /* copied by the client */
        .addr_type = HTTP_ADDR_TYPE_INET,
#if CONFIG_ESP_TLS_CLIENT_SESSION_TICKETS
        /* Keep the TLS session across reconnects: the client stores the ticket after the first
         * handshake and resumes with it, skipping the ~2 s ECC key exchange. Ignored for http://
         * URLs and by servers that do not offer a ticket, which then fall back to a full handshake. */
        .save_client_session = true,
#endif
    };
    esp_http_client_handle_t http = esp_http_client_init(&http_cfg);
    if (http) {
        esp_http_client_set_header(http, "Content-Type", "application/json");
        ESP_LOGI(TAG, "server traffic via %s (%s) to %s", iface == ETH_UPLINK_IF_ETH ? "ethernet" : "wifi",
                 ifr.ifr_name, url);
    }
    return http;
}

static void uplink_task(void *arg)
{
    esp_http_client_handle_t http = NULL;
    uint32_t backoff_ms = BACKOFF_MIN_MS;
    TickType_t last_contact = xTaskGetTickCount();
    const TickType_t probe_every = pdMS_TO_TICKS(s_cfg.probe_interval_ms);
    link_msg_t msg;
    for (;;) {
        /* Re-checked every second: a stale lease on an unplugged cable must not keep the task running. */
        if ((live_bits() & BIT_ANY_IP) == 0 || !s_url_set) {
            if (http) {
                esp_http_client_cleanup(http);
                http = NULL;
            }
            s_post_fails = 0;
            s_server_ok = false;
            xEventGroupClearBits(s_events, BIT_NET_CHANGE);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if ((xEventGroupClearBits(s_events, BIT_NET_CHANGE) & BIT_NET_CHANGE) || http == NULL) {
            if (http) {
                esp_http_client_cleanup(http);
                http = NULL;
            }
            s_post_fails = 0; /* a fresh client starts with a clean slate */
            EventBits_t bits = live_bits();
            if ((bits & BIT_ANY_IP) == 0) {
                continue;
            }
            http = http_open(bits & BIT_ETH_IP ? ETH_UPLINK_IF_ETH : ETH_UPLINK_IF_WIFI);
            if (http == NULL) {
                ESP_LOGE(TAG, "http client init failed");
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
        }
        if (xQueuePeek(s_cfg.in_queue, &msg, probe_every) != pdTRUE) {
            if (xTaskGetTickCount() - last_contact >= probe_every) {
                probe_server(http);
                last_contact = xTaskGetTickCount();
            }
            continue;
        }
        last_contact = xTaskGetTickCount();
        if (post_msg(http, &msg)) {
            xQueueReceive(s_cfg.in_queue, &msg, 0); /* single consumer: same item as peeked */
            backoff_ms = BACKOFF_MIN_MS;
        } else {
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            backoff_ms = backoff_ms * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : backoff_ms * 2;
        }
    }
}

bool eth_uplink_server_ok(void)
{
    return s_server_ok;
}

static uint32_t netif_ip(esp_netif_t *netif, bool has_ip)
{
    esp_netif_ip_info_t info;
    return has_ip && esp_netif_get_ip_info(netif, &info) == ESP_OK ? info.ip.addr : 0;
}

esp_err_t eth_uplink_get_status(eth_uplink_status_t *out)
{
    ESP_RETURN_ON_FALSE(out, ESP_ERR_INVALID_ARG, TAG, "out required");
    ESP_RETURN_ON_FALSE(s_task, ESP_ERR_INVALID_STATE, TAG, "not started");
    EventBits_t bits = live_bits();
    *out = (eth_uplink_status_t){
        .active = bits & BIT_ETH_IP ? ETH_UPLINK_IF_ETH : bits & BIT_WIFI_IP ? ETH_UPLINK_IF_WIFI : ETH_UPLINK_IF_NONE,
        .eth_link = s_eth_link,
        .eth_ip.addr = netif_ip(s_eth_netif, bits & BIT_ETH_IP),
        .wifi_state = s_wifi_state,
        .wifi_reason = s_wifi_reason,
        .wifi_ip.addr = netif_ip(s_sta_netif, bits & BIT_WIFI_IP),
        .ap_on = s_ap_on,
        .ap_clients = s_ap_clients,
        .server_ok = s_server_ok,
        .url_default = s_url_is_default,
        .queued = uxQueueMessagesWaiting(s_cfg.in_queue),
    };
    wifi_ap_record_t ap;
    if (out->wifi_state == ETH_UPLINK_WIFI_CONNECTED && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        out->wifi_rssi = ap.rssi;
    }
    strcpy(out->ap_ssid, s_ap_ssid);
    xSemaphoreTake(s_api_lock, portMAX_DELAY);
    strcpy(out->wifi_ssid, s_ssid);
    strcpy(out->server_url, s_url);
    xSemaphoreGive(s_api_lock);
    return ESP_OK;
}

esp_err_t eth_uplink_wifi_scan(eth_uplink_ap_t *out, uint16_t *count)
{
    ESP_RETURN_ON_FALSE(out && count, ESP_ERR_INVALID_ARG, TAG, "out/count required");
    ESP_RETURN_ON_FALSE(s_task, ESP_ERR_INVALID_STATE, TAG, "not started");
    if (xSemaphoreTake(s_api_lock, 0) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }
    /* A station that is still trying to connect makes the driver refuse to scan. */
    bool paused = s_wifi_state != ETH_UPLINK_WIFI_CONNECTED;
    if (paused) {
        sta_pause();
    }
    wifi_scan_config_t scan_cfg = {0};
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    uint16_t found = 0;
    wifi_ap_record_t *recs = NULL;
    if (err == ESP_OK) {
        esp_wifi_scan_get_ap_num(&found);
        recs = calloc(found ? found : 1, sizeof(*recs));
        if (recs == NULL) {
            esp_wifi_clear_ap_list();
            err = ESP_ERR_NO_MEM;
        } else {
            err = esp_wifi_scan_get_ap_records(&found, recs);
        }
    }
    uint16_t n = 0;
    for (uint16_t i = 0; err == ESP_OK && i < found && n < *count; i++) {
        const char *ssid = (const char *)recs[i].ssid;
        bool dup = ssid[0] == '\0'; /* hidden */
        for (uint16_t j = 0; j < n && !dup; j++) {
            dup = strcmp(out[j].ssid, ssid) == 0; /* records come strongest first: keep that one */
        }
        if (!dup) {
            strlcpy(out[n].ssid, ssid, sizeof(out[n].ssid));
            out[n].rssi = recs[i].rssi;
            out[n].channel = recs[i].primary;
            out[n].secure = recs[i].authmode != WIFI_AUTH_OPEN;
            n++;
        }
    }
    *count = n;
    free(recs);
    if (paused) {
        sta_resume();
    }
    xSemaphoreGive(s_api_lock);
    if (err != ESP_OK) {
        DBG_LOGW(TAG, "wifi scan: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t eth_uplink_set_wifi(const char *ssid, const char *password)
{
    ESP_RETURN_ON_FALSE(ssid && password && strlen(ssid) < sizeof(s_ssid) && password_valid(password),
                        ESP_ERR_INVALID_ARG, TAG, "ssid max 32 chars, password empty or 8..63 chars");
    ESP_RETURN_ON_FALSE(s_task, ESP_ERR_INVALID_STATE, TAG, "not started");
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NS, NVS_READWRITE, &h), TAG, "nvs open");
    esp_err_t err = nvs_set_str(h, "ssid", ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(h, "pass", password);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    ESP_RETURN_ON_ERROR(err, TAG, "nvs save");

    xSemaphoreTake(s_api_lock, portMAX_DELAY);
    sta_pause();
    strcpy(s_ssid, ssid);
    strcpy(s_pass, password);
    err = sta_apply_config();
    s_wifi_reason = 0;
    sta_resume();
    xSemaphoreGive(s_api_lock);
    ESP_LOGI(TAG, "wifi network set to \"%s\"", ssid);
    return err;
}

esp_err_t eth_uplink_set_url(const char *url)
{
    bool to_default = url && url[0] == '\0';
    ESP_RETURN_ON_FALSE(to_default || url_valid(url), ESP_ERR_INVALID_ARG, TAG,
                        "url must be http:// or https:// with a host, under %d chars", ETH_UPLINK_URL_MAX);
    ESP_RETURN_ON_FALSE(s_task, ESP_ERR_INVALID_STATE, TAG, "not started");
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NS, NVS_READWRITE, &h), TAG, "nvs open");
    esp_err_t err = to_default ? nvs_erase_key(h, "url") : nvs_set_str(h, "url", url);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK; /* erasing what was never saved: already the default */
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    ESP_RETURN_ON_ERROR(err, TAG, "nvs save");

    xSemaphoreTake(s_api_lock, portMAX_DELAY);
    strcpy(s_url, to_default ? s_url_def : url);
    s_url_is_default = to_default;
    s_url_set = s_url[0] != '\0';
    xSemaphoreGive(s_api_lock);
    /* Drop the client bound to the old URL; the queue keeps every unsent message. */
    xEventGroupSetBits(s_events, BIT_NET_CHANGE);
    s_server_ok = false;
    ESP_LOGI(TAG, "server url set to %s%s", s_url[0] ? s_url : "(none)", to_default ? " (default)" : "");
    return ESP_OK;
}

/*
 * Factory state: no saved WiFi network, no saved server URL. The station is stopped and the
 * uplink idles (the setup AP comes up by itself once no interface has an IP), so the board can
 * be commissioned again from the web page without a reboot.
 */
esp_err_t eth_uplink_factory_reset(void)
{
    ESP_RETURN_ON_FALSE(s_task, ESP_ERR_INVALID_STATE, TAG, "not started");
    nvs_handle_t h;
    ESP_RETURN_ON_ERROR(nvs_open(NVS_NS, NVS_READWRITE, &h), TAG, "nvs open");
    esp_err_t err = nvs_erase_all(h);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    ESP_RETURN_ON_ERROR(err, TAG, "nvs erase");

    xSemaphoreTake(s_api_lock, portMAX_DELAY);
    sta_pause();
    s_ssid[0] = '\0';
    s_pass[0] = '\0';
    err = sta_apply_config();
    s_wifi_reason = 0;
    s_wifi_state = ETH_UPLINK_WIFI_OFF;
    sta_resume(); /* empty SSID: sta_connect leaves the station off */
    strcpy(s_url, s_url_def);
    s_url_is_default = true;
    s_url_set = s_url[0] != '\0';
    xSemaphoreGive(s_api_lock);
    xEventGroupSetBits(s_events, BIT_NET_CHANGE);
    s_server_ok = false;
    ESP_LOGW(TAG, "factory reset: wifi and server url cleared");
    return err;
}

esp_err_t eth_uplink_start(const eth_uplink_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg && cfg->in_queue, ESP_ERR_INVALID_ARG, TAG, "in_queue required");
    /* "" is allowed: a board ships with no server configured and is set up from the web page. */
    ESP_RETURN_ON_FALSE(!cfg->url || cfg->url[0] == '\0' || url_valid(cfg->url), ESP_ERR_INVALID_ARG, TAG,
                        "url must be empty, or http:// or https:// with a host, under %d chars", ETH_UPLINK_URL_MAX);
    ESP_RETURN_ON_FALSE(!cfg->wifi_ssid || strlen(cfg->wifi_ssid) < sizeof(s_ssid), ESP_ERR_INVALID_ARG, TAG,
                        "wifi ssid max 32 chars");
    ESP_RETURN_ON_FALSE(password_valid(cfg->wifi_password) && password_valid(cfg->ap_password), ESP_ERR_INVALID_ARG,
                        TAG, "wifi/ap password must be empty or 8..63 chars");
    ESP_RETURN_ON_FALSE(cfg->core_id == xPortGetCoreID(), ESP_ERR_INVALID_STATE, TAG,
                        "call from core %d (EMAC task pins to the installing core)", cfg->core_id);
    ESP_RETURN_ON_FALSE(s_task == NULL, ESP_ERR_INVALID_STATE, TAG, "already started");

    s_cfg = *cfg;
    s_cfg.url = NULL; /* the live URL is s_url; the default is kept in s_url_def */
    strcpy(s_url_def, cfg->url ? cfg->url : "");
    strcpy(s_ap_pass, cfg->ap_password ? cfg->ap_password : "");
    s_events = xEventGroupCreate();
    s_api_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_events && s_api_lock, ESP_ERR_NO_MEM, TAG, "no mem");

    /* NVS holds the saved WiFi network and the radio calibration data. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs erase");
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "nvs init");
    load_server_url();
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif init");
    err = esp_event_loop_create_default();
    ESP_RETURN_ON_FALSE(err == ESP_OK || err == ESP_ERR_INVALID_STATE, err, TAG, "event loop");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_ip_event, NULL), TAG, "ip evt");
    ESP_RETURN_ON_ERROR(eth_driver_start(), TAG, "ethernet start");
    ESP_RETURN_ON_ERROR(wifi_start(), TAG, "wifi start");
    ESP_RETURN_ON_FALSE(xTaskCreatePinnedToCore(uplink_task, "eth_uplink", cfg->task_stack, NULL, cfg->task_prio,
                                                &s_task, cfg->core_id) == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "task create");
    ESP_LOGI(TAG, "forwarding to %s%s on core %d, wifi \"%s\"", s_url[0] ? s_url : "(no server url set)",
             s_url[0] && s_url_is_default ? " (default)" : "", cfg->core_id, s_ssid[0] ? s_ssid : "(none)");
    return ESP_OK;
}
