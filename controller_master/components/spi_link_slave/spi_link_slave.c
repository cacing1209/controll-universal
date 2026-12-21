#include "spi_link_slave.h"

#include <string.h>
#include "freertos/task.h"
#include "driver/gpio.h"
#include "hal/gpio_ll.h"
#include "soc/gpio_struct.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "controller_log.h"
#include "link_proto.h"

static const char *TAG = "spi_link_slave";

static spi_link_slave_config_t s_cfg;
static TaskHandle_t s_task;
static uint8_t *s_rx;
static uint8_t *s_tx;
static DRAM_ATTR uint32_t s_ready_gpio;
static volatile TickType_t s_last_frame; /* tick of the last frame with a valid CRC (DATA or POLL) */
static volatile bool s_seen_frame;

/* Runs in the SPI ISR (IRAM): gpio_set_level() is not IRAM-safe by default, use the LL call. */
static void IRAM_ATTR on_post_setup(spi_slave_transaction_t *trans)
{
    gpio_ll_set_level(&GPIO, s_ready_gpio, 1);
}

static void IRAM_ATTR on_post_trans(spi_slave_transaction_t *trans)
{
    gpio_ll_set_level(&GPIO, s_ready_gpio, 0);
}

static void slave_task(void *arg)
{
    bool have_last = false;
    uint16_t last_ok_seq = 0;

    link_encode_reply(s_tx, 0, LINK_STATUS_NONE);
    for (;;) {
        memset(s_rx, 0, LINK_FRAME_SIZE);
        spi_slave_transaction_t t = {
            .length = LINK_FRAME_SIZE * 8,
            .tx_buffer = s_tx,
            .rx_buffer = s_rx,
        };
        esp_err_t err = spi_slave_transmit(s_cfg.host, &t, portMAX_DELAY);
        if (err != ESP_OK) {
            DBG_LOGE(TAG, "spi_slave_transmit: %s", esp_err_to_name(err));
            vTaskDelay(1);
            continue;
        }
        if (t.trans_len < LINK_FRAME_SIZE * 8) {
            DBG_LOGW(TAG, "short transfer: %u bits", (unsigned)t.trans_len);
            link_encode_reply(s_tx, 0, LINK_STATUS_BAD_FRAME);
            continue;
        }

        link_type_t type = 0;
        uint16_t seq = 0;
        link_msg_t msg;
        link_status_t status;
        err = link_decode_request(s_rx, &type, &seq, &msg);
        if (err == ESP_OK) {
            s_last_frame = xTaskGetTickCount();
            s_seen_frame = true;
        }
        if (err == ESP_ERR_INVALID_CRC) {
            status = LINK_STATUS_BAD_CRC;
        } else if (err != ESP_OK) {
            status = LINK_STATUS_BAD_FRAME;
        } else if (type == LINK_TYPE_POLL) {
            continue; /* keep the reply of the last DATA frame armed */
        } else if (have_last && seq == last_ok_seq) {
            status = LINK_STATUS_OK; /* retransmission after a lost reply: already queued */
        } else if (xQueueSend(s_cfg.out_queue, &msg, 0) == pdTRUE) {
            status = LINK_STATUS_OK;
            have_last = true;
            last_ok_seq = seq;
            DBG_LOGD(TAG, "rx seq=%u %s", seq, msg.payload);
        } else {
            status = LINK_STATUS_BUSY;
        }
        if (status != LINK_STATUS_OK) {
            DBG_LOGW(TAG, "seq=%u rejected, status=%d (%s)", seq, status, esp_err_to_name(err));
        }
        link_encode_reply(s_tx, seq, status);
    }
}

bool spi_link_slave_alive(uint32_t timeout_ms)
{
    return s_seen_frame && (xTaskGetTickCount() - s_last_frame) < pdMS_TO_TICKS(timeout_ms);
}

esp_err_t spi_link_slave_start(const spi_link_slave_config_t *cfg)
{
    ESP_RETURN_ON_FALSE(cfg && cfg->out_queue, ESP_ERR_INVALID_ARG, TAG, "config/out_queue required");
    ESP_RETURN_ON_FALSE(cfg->core_id >= 0 && cfg->core_id < portNUM_PROCESSORS, ESP_ERR_INVALID_ARG, TAG,
                        "invalid core_id");
    ESP_RETURN_ON_FALSE(s_task == NULL, ESP_ERR_INVALID_STATE, TAG, "already started");

    s_cfg = *cfg;
    s_ready_gpio = (uint32_t)cfg->gpio_ready;

    gpio_config_t ready_io = {
        .pin_bit_mask = BIT64(cfg->gpio_ready),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&ready_io), TAG, "ready gpio");
    gpio_set_level(cfg->gpio_ready, 0);
    /* Keep lines defined while no master is attached so noise is not clocked in. */
    gpio_set_pull_mode(cfg->gpio_mosi, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(cfg->gpio_sclk, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(cfg->gpio_cs, GPIO_PULLUP_ONLY);

    spi_bus_config_t bus = {
        .mosi_io_num = cfg->gpio_mosi,
        .miso_io_num = cfg->gpio_miso,
        .sclk_io_num = cfg->gpio_sclk,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LINK_FRAME_SIZE,
        .isr_cpu_id = (esp_intr_cpu_affinity_t)(ESP_INTR_CPU_AFFINITY_0 + cfg->core_id),
    };
    spi_slave_interface_config_t slave = {
        .spics_io_num = cfg->gpio_cs,
        .mode = cfg->mode,
        .queue_size = 1,
        .post_setup_cb = on_post_setup,
        .post_trans_cb = on_post_trans,
    };
    ESP_RETURN_ON_ERROR(spi_slave_initialize(cfg->host, &bus, &slave, SPI_DMA_CH_AUTO), TAG, "spi_slave_initialize");

    esp_err_t err = ESP_ERR_NO_MEM;
    s_rx = spi_bus_dma_memory_alloc(cfg->host, LINK_FRAME_SIZE, 0);
    s_tx = spi_bus_dma_memory_alloc(cfg->host, LINK_FRAME_SIZE, 0);
    if (s_rx == NULL || s_tx == NULL) {
        ESP_LOGE(TAG, "DMA buffer alloc failed");
        goto fail;
    }
    if (xTaskCreatePinnedToCore(slave_task, "spi_link_rx", cfg->task_stack, NULL, cfg->task_prio, &s_task,
                                cfg->core_id) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        goto fail;
    }
    DBG_LOGI(TAG, "listening on host %d (mosi=%d miso=%d sclk=%d cs=%d ready=%d) core %d", cfg->host,
             cfg->gpio_mosi, cfg->gpio_miso, cfg->gpio_sclk, cfg->gpio_cs, cfg->gpio_ready, cfg->core_id);
    return ESP_OK;

fail:
    free(s_rx);
    free(s_tx);
    s_rx = s_tx = NULL;
    s_task = NULL;
    spi_slave_free(cfg->host);
    return err;
}
