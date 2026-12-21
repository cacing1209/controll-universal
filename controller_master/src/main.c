#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_check.h"
#include "esp_chip_info.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "sdkconfig.h"

#include "controller_log.h"
#include "eth_uplink.h"
#include "link_proto.h"
#include "spi_link_slave.h"
#include "web_config.h"

#define PING_PONG 0
#define PING_PERIOD_MS 2000

#define TAG_BOARD "board"

/* 1 = task LED status jalan. IO12 = MTDI (strapping tegangan flash): level pin saat reset
 * ditentukan wiring (3V3 -> LED -> 330R -> IO12), bukan firmware, jadi wiring active low
 * di README tetap syarat. Lihat revisi.txt kalau LED biru dipindah ke IO5/IO17. */
#define LED_STATUS 1

#define INTERVAL_LED_FLIPFLOP 250
#define LED_RED_GPIO 2
#define LED_BLUE_GPIO 12
#define LED_ACTIVE_LOW 1
#define SLAVE_TIMEOUT_MS 2000

#if LED_STATUS

static void led_write(int gpio, bool on)
{
    gpio_set_level(gpio, on != LED_ACTIVE_LOW);
}

static void led_task(void *arg)
{
    bool phase = false;
    int last_red = -1, last_blue = -1;
    for (;;) {
        phase = !phase;
#if PING_PONG
        bool slave_ok = false; /* SPI not started in ping-pong mode */
#else
        bool slave_ok = spi_link_slave_alive(SLAVE_TIMEOUT_MS);
#endif
        bool server_ok = eth_uplink_server_ok();
        if (server_ok != last_red) {
            DBG_LOGI("led", "merah %s", server_ok ? "nyala (server ok)" : "kedip (server putus)");
            last_red = server_ok;
        }
        if (slave_ok != last_blue) {
            DBG_LOGI("led", "biru %s", slave_ok ? "nyala (slave ok)" : "kedip (slave putus)");
            last_blue = slave_ok;
        }
        led_write(LED_RED_GPIO, server_ok || phase);
        led_write(LED_BLUE_GPIO, slave_ok || phase);
        vTaskDelay(pdMS_TO_TICKS(INTERVAL_LED_FLIPFLOP));
    }
}

static esp_err_t led_start(void)
{
    /* Set the off level before enabling the output so the LEDs don't flash at boot. */
    led_write(LED_RED_GPIO, false);
    led_write(LED_BLUE_GPIO, false);
    gpio_config_t io = {
        .pin_bit_mask = BIT64(LED_RED_GPIO) | BIT64(LED_BLUE_GPIO),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), "led", "gpio");
    return xTaskCreatePinnedToCore(led_task, "led", 2048, NULL, 1, NULL, 1) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

#endif /* LED_STATUS */

#if PING_PONG
static void ping_task(void *arg)
{
    QueueHandle_t q = arg;
    link_msg_t msg;
    for (long n = 1;; n++) {
        msg.len = (uint16_t)snprintf(msg.payload, sizeof(msg.payload), "{\"sensor\":\"ping\",\"value\":%ld,\"session\":0}", n);
        /* Only the sender side: the pong is "eth_uplink: POST {...ping...} -> 200". */
        if (xQueueSend(q, &msg, 0) == pdTRUE) {
            DBG_LOGI("ping", "ping %ld (%u menunggu kirim)", n, (unsigned)uxQueueMessagesWaiting(q));
        } else {
            DBG_LOGW("ping", "ping %ld dropped: queue full (server not answering)", n);
        }
        vTaskDelay(pdMS_TO_TICKS(PING_PERIOD_MS));
    }
}
#endif

/*
 * Board identity, always on the serial port: it is the one line that says which firmware is
 * running on the board in front of you.
 */
static void log_board(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_ETH);
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG_BOARD, "controller %s (%s %s) esp32 rev%d.%d %d core, eth mac %02X:%02X:%02X:%02X:%02X:%02X",
             app->version, app->date, app->time, chip.revision / 100, chip.revision % 100, chip.cores, mac[0],
             mac[1], mac[2], mac[3], mac[4], mac[5]);
}

/*
 * Quiet build: the ESP-IDF subsystems log from prebuilt libraries, so the preprocessor cannot
 * reach them; drop them to WARN at runtime instead. Our own components are already stripped by
 * DBG_LOG*, so only the commissioning lines survive.
 */
static void log_setup(void)
{
#if CONFIG_CONTROLLER_DEBUG_SERIAL
    esp_log_level_set("eth_uplink", ESP_LOG_DEBUG);
    esp_log_level_set("spi_link_slave", ESP_LOG_DEBUG);
#else
    static const char *const noisy[] = {"wifi",      "wifi_init", "phy_init",   "esp_netif_handlers",
                                        "esp_eth",   "spi_flash", "heap_init",  "main_task",
                                        "cpu_start", "boot",      "esp_image",  "HTTP_CLIENT",
                                        "esp-tls",   "transport_base", "httpd", "httpd_uri",
                                        "httpd_txrx", "httpd_parse", "esp_eth.netif.netif_glue"};
    for (size_t i = 0; i < sizeof(noisy) / sizeof(noisy[0]); i++) {
        esp_log_level_set(noisy[i], ESP_LOG_WARN);
    }
#endif
}

/*
 * Core 0: EMAC rx task, WiFi, lwIP, HTTP uplink task, web config server (app_main runs on core 0, so the
 * EMAC driver pins there).
 * Core 1: SPI slave ISR + receive task, filling the message queue.
 */
void app_main(void)
{
    log_setup();
    log_board();

#if LED_STATUS
    ESP_ERROR_CHECK(led_start());
#endif

    QueueHandle_t msgs = xQueueCreate(CONFIG_CONTROLLER_MSG_QUEUE_LEN, sizeof(link_msg_t));
    ESP_ERROR_CHECK(msgs ? ESP_OK : ESP_ERR_NO_MEM);
    eth_uplink_config_t eth_cfg = ETH_UPLINK_WT32_ETH01_CONFIG(CONFIG_CONTROLLER_SERVER_URL, msgs);
    eth_cfg.wifi_ssid = CONFIG_CONTROLLER_WIFI_SSID;
    eth_cfg.wifi_password = CONFIG_CONTROLLER_WIFI_PASSWORD;
    eth_cfg.ap_password = CONFIG_CONTROLLER_AP_PASSWORD;
    ESP_ERROR_CHECK(eth_uplink_start(&eth_cfg));

    web_config_config_t web_cfg = {
        .password = CONFIG_CONTROLLER_WEB_PASSWORD,
        .core_id = 0,
        .port = CONFIG_CONTROLLER_WEB_PORT,
    };
    ESP_ERROR_CHECK(web_config_start(&web_cfg));

#if PING_PONG
    ESP_ERROR_CHECK(xTaskCreatePinnedToCore(ping_task, "ping", 3072, msgs, 5, NULL, 1) == pdPASS ? ESP_OK
                                                                                                  : ESP_ERR_NO_MEM);
#else
    spi_link_slave_config_t spi_cfg = SPI_LINK_SLAVE_WT32_ETH01_CONFIG(msgs);
    ESP_ERROR_CHECK(spi_link_slave_start(&spi_cfg));
#endif
}
