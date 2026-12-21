#pragma once

/*
 * Network uplink: brings up the internal EMAC + RMII PHY and a WiFi station as a backup, then
 * forwards every link_msg_t taken from in_queue to the server as an HTTP POST whose body is the
 * device's JSON payload, unchanged.
 *
 * Ethernet is preferred: when both interfaces have an IP, traffic uses Ethernet; when the cable
 * or its DHCP is lost, traffic moves to WiFi and back once Ethernet returns. The HTTP socket is
 * bound to the chosen interface, so this holds even when both sit on the same subnet.
 *
 * The server URL lives in NVS too (set with eth_uplink_set_url, e.g. from the web page); the
 * config value is only the default, used while nothing is saved and restored when the saved URL
 * is erased. A change takes effect on the next exchange, without a reboot.
 *
 * WiFi credentials live in NVS (set with eth_uplink_set_wifi, e.g. from the web page); the config
 * values are only the default used until something is saved. When no interface has an IP for
 * 15 s, a setup access point "Controller-XXXX" (192.168.4.1) comes up; it goes away once an
 * uplink has an IP again and no client is connected to it.
 *
 * A message is removed from the queue only after the server answers 2xx; on network or server
 * errors it is retried with backoff, so ordering is preserved and nothing is lost while the link
 * is down (the producer sees a full queue instead).
 */

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "esp_err.h"
#include "esp_netif_ip_addr.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ETH_UPLINK_URL_MAX 160 /* buffer size, so 159 characters */

typedef struct {
    const char *url;         /* http:// or https:// (certificate bundle), or "" for none; default, copied */
    QueueHandle_t in_queue;  /* items are link_msg_t */
    int core_id;             /* core for the EMAC rx task and the HTTP task */
    UBaseType_t task_prio;
    uint32_t task_stack;
    int http_timeout_ms;
    uint32_t probe_interval_ms; /* idle health check (GET) when no message was sent for this long */
    /* Board wiring */
    int phy_addr;
    int phy_power_gpio;      /* enables the PHY 50 MHz oscillator, -1 if none */
    int mdc_gpio;
    int mdio_gpio;
    int rmii_clk_gpio;       /* external 50 MHz clock input */
    /* WiFi station default, used while NVS holds no saved network. NULL or "" = none. */
    const char *wifi_ssid;     /* max 32 chars */
    const char *wifi_password; /* 8..63 chars, NULL or "" for an open network */
    /* Setup AP password: NULL or "" = open AP, otherwise WPA2 with 8..63 chars. */
    const char *ap_password;
} eth_uplink_config_t;

/* WT32-ETH01: LAN8720 at address 1, oscillator enable on GPIO16, clock in on GPIO0. */
#define ETH_UPLINK_WT32_ETH01_CONFIG(server_url, queue) \
    {                                                   \
        .url = (server_url),                            \
        .in_queue = (queue),                            \
        .core_id = 0,                                   \
        .task_prio = 5,                                 \
        .task_stack = 8192, /* TLS handshake */        \
        .http_timeout_ms = 5000,                        \
        .probe_interval_ms = 5000,                      \
        .phy_addr = 1,                                  \
        .phy_power_gpio = 16,                           \
        .mdc_gpio = 23,                                 \
        .mdio_gpio = 18,                                \
        .rmii_clk_gpio = 0,                             \
    }

typedef enum {
    ETH_UPLINK_IF_NONE,
    ETH_UPLINK_IF_ETH,
    ETH_UPLINK_IF_WIFI,
} eth_uplink_iface_t;

typedef enum {
    ETH_UPLINK_WIFI_OFF,          /* no SSID saved */
    ETH_UPLINK_WIFI_CONNECTING,
    ETH_UPLINK_WIFI_CONNECTED,
    ETH_UPLINK_WIFI_DISCONNECTED, /* last attempt failed (see wifi_reason), retrying */
} eth_uplink_wifi_state_t;

typedef struct {
    eth_uplink_iface_t active;    /* interface the server traffic uses */
    bool eth_link;                /* cable plugged in */
    esp_ip4_addr_t eth_ip;        /* 0 when no IP */
    char wifi_ssid[33];
    eth_uplink_wifi_state_t wifi_state;
    uint8_t wifi_reason;          /* wifi_err_reason_t of the last disconnect */
    int8_t wifi_rssi;             /* dBm, 0 when not connected */
    esp_ip4_addr_t wifi_ip;
    bool ap_on;
    char ap_ssid[33];
    int ap_clients;
    bool server_ok;               /* eth_uplink_server_ok() */
    char server_url[ETH_UPLINK_URL_MAX];
    bool url_default;             /* no URL saved in NVS: the compiled-in default is in use */
    UBaseType_t queued;           /* messages waiting in in_queue */
} eth_uplink_status_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t channel;
    bool secure;
} eth_uplink_ap_t;

/*
 * Must be called from a task running on cfg->core_id: the EMAC driver pins its rx task to the
 * installing core. Initializes NVS, esp_netif and the default event loop. Single instance.
 */
esp_err_t eth_uplink_start(const eth_uplink_config_t *cfg);

/*
 * true when the last exchange with the server succeeded: a POST got 2xx, or the idle probe got
 * any answer below 500. false before the first exchange, after a failure and while no interface has an IP.
 */
bool eth_uplink_server_ok(void);

esp_err_t eth_uplink_get_status(eth_uplink_status_t *out);

/*
 * Blocking WiFi scan (~2 s). *count: capacity of out on entry, entries written on return.
 * ESP_ERR_INVALID_STATE while another scan runs.
 */
esp_err_t eth_uplink_wifi_scan(eth_uplink_ap_t *out, uint16_t *count);

/*
 * Saves the station network to NVS and connects to it right away (no reboot).
 * ssid "" turns the station off. password: "" (open) or 8..63 chars.
 */
esp_err_t eth_uplink_set_wifi(const char *ssid, const char *password);

/*
 * Saves the server URL to NVS and uses it from the next exchange on (no reboot); queued messages
 * are kept and go to the new URL. url "" erases the saved value and restores the compiled-in
 * default, which may itself be empty: then nothing is sent and server_ok stays false until a URL
 * is saved. Must be http:// or https:// and shorter than ETH_UPLINK_URL_MAX.
 */
esp_err_t eth_uplink_set_url(const char *url);

/*
 * Erases the saved WiFi network and server URL from NVS and applies the factory state right away
 * (station off, compiled-in default URL): no reboot needed. The setup AP comes up on its own once
 * no interface has an IP.
 */
esp_err_t eth_uplink_factory_reset(void);

#ifdef __cplusplus
}
#endif
