#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_mac.h>

#include <comon.h>
#include "spi_link_master.h"

/* Internal state bits, one per button; bit set = active. */
#define BTN_UP (1 << 0)
#define BTN_DOWN (1 << 1)
#define BTN_LEFT (1 << 2)
#define BTN_RIGHT (1 << 3)
#define BTN_PRESSED (1 << 4)

/* Digital joystick + push button: switch to GND, internal pull-up. */
#define PIN_UP 25
#define PIN_DOWN 26
#define PIN_LEFT 27
#define PIN_RIGHT 13
#define PIN_PRESSED 32

/* 1 = AUTOTEST: tombol disimulasikan di firmware, tidak ada pin yang dibaca.
 * Semua kode di endpoint.json (u/d/l/r/a/b/c/e) dikirim bergantian tekan-lepas,
 * lewat jalur kirim yang sama persis dengan tombol asli. Setel 0 untuk pakai pin. */
#define AUTOTEST 0
#define AUTOTEST_STEP_MS 400 /* jeda antar event; 1 tombol = 2 event (tekan, lepas) */

#define POLL_MS 5
#define SEND_TIMEOUT_MS 200
#define HEARTBEAT_MS 500 /* idle POLL so the controller's blue LED stays solid */

#if !AUTOTEST
static Pins_state inputs[5];
static const int input_bits[5] = {BTN_UP, BTN_DOWN, BTN_LEFT, BTN_RIGHT, BTN_PRESSED};
static const char *const input_names[5] = {"up", "down", "left", "right", "pressed"};
/* Payload codes: u/d/l/r = joystick, a = momentary button (b/c/e reserved for more buttons). */
static const char *const input_codes[5] = {"u", "d", "l", "r", "a"};
static int sent; /* last state the server acknowledged; boot assumes all released */
#endif

static char mac_str[18]; /* "AA:BB:CC:DD:EE:FF", identifies this slave to the server */
static uint32_t last_tx_ms;

/*
 * Builds and sends one button event; the only place a payload is created.
 *
 * "ts" is the slave's millis() at the moment the event is known, taken before the SPI transfer so
 * it covers the whole chain (SPI handshake + retries, controller queue, HTTP POST). The slave has
 * no clock, so ts is only comparable to itself: the server derives the delay from how much the
 * (arrival - ts) difference grows above its own minimum, which cancels the unknown clock offset.
 */
static bool send_button(const char *code, bool on, const char *name)
{
    JsonDocument doc;
    doc["b"] = code;
    doc["v"] = on ? 1 : 0;
    doc["m"] = mac_str;
    doc["t"] = "d";
    doc["ts"] = millis();
    char json[LINK_PAYLOAD_MAX + 1];
    size_t len = serializeJson(doc, json, sizeof(json));
    esp_err_t err = spi_link_master_send(json, len, SEND_TIMEOUT_MS);
    if (err == ESP_OK)
    {
        last_tx_ms = millis();
        Serial.printf("game: %s=%d\n", name, on);
        return true;
    }
    Serial.printf("game: send %s failed: %s\n", name, esp_err_to_name(err));
    return false;
}

#if AUTOTEST

/* Every code the server accepts, including b/c/e which have no pin on this board. */
static const char *const test_codes[8] = {"u", "d", "l", "r", "a", "b", "c", "e"};
static const char *const test_names[8] = {"up", "down", "left", "right", "a", "b", "c", "e"};

/* One event per call: press, then release, then the next code. Never blocks the loop. */
static void autotest_step()
{
    static int idx;      /* which code */
    static bool on;      /* false = next event is a press */
    static uint32_t next_ms;
    static uint32_t round_n = 1;

    if ((int32_t)(millis() - next_ms) < 0)
        return;

    if (send_button(test_codes[idx], !on, test_names[idx]))
    {
        on = !on;
        if (!on) /* released: move to the next code */
        {
            idx = (idx + 1) % 8;
            if (idx == 0)
                Serial.printf("autotest: putaran %lu selesai\n", (unsigned long)round_n++);
        }
        next_ms = millis() + AUTOTEST_STEP_MS;
    }
    else
    {
        next_ms = millis() + AUTOTEST_STEP_MS; /* retry the same event next round */
    }
}

#else

static int read_buttons()
{
    int b = 0;
    for (int i = 0; i < 5; i++)
    {
        if (read_p(&inputs[i]))
            b |= input_bits[i];
    }
    return b;
}

#endif /* AUTOTEST */

void setup()
{
    Serial.begin(115200);

#if AUTOTEST
    Serial.printf("autotest: 8 kode tiap %d ms, tanpa baca pin\n", AUTOTEST_STEP_MS);
#else
    init_p(&inputs[0], PIN_UP);
    init_p(&inputs[1], PIN_DOWN);
    init_p(&inputs[2], PIN_LEFT);
    init_p(&inputs[3], PIN_RIGHT);
    init_p(&inputs[4], PIN_PRESSED);
#endif

    /* VSPI pins; must be wired to SPI_LINK_SLAVE_WT32_ETH01_CONFIG on the controller. */
    spi_link_master_config_t cfg = SPI_LINK_MASTER_DEFAULT_CONFIG();
    cfg.spi_bus = VSPI;
    cfg.gpio_mosi = 23; /* -> controller IO15 */
    cfg.gpio_miso = 19; /* <- controller IO4 */
    cfg.gpio_sclk = 18; /* -> controller IO14 */
    cfg.gpio_cs = 5;    /* -> controller IO32 */
    cfg.gpio_ready = 4; /* <- controller IO33 */
    ESP_ERROR_CHECK(spi_link_master_init(&cfg));

    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_WIFI_STA));
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void loop()
{
#if AUTOTEST
    autotest_step();
    if (millis() - last_tx_ms >= HEARTBEAT_MS)
    {
        spi_link_master_heartbeat(SEND_TIMEOUT_MS);
        last_tx_ms = millis();
    }
#else
    int b = read_buttons();
    if (b != sent)
    {
        /* One event per changed button, POSTed unchanged: {"b":"u","v":1,"m":"AA:BB:CC:DD:EE:FF","t":"d"} */
        for (int i = 0; i < 5; i++)
        {
            int bit = input_bits[i];
            if ((b ^ sent) & bit)
            {
                if (send_button(input_codes[i], b & bit, input_names[i]))
                    sent ^= bit; /* failed bits stay pending and retry next poll */
            }
        }
    }
    else if (millis() - last_tx_ms >= HEARTBEAT_MS)
    {
        /* Failure is not logged: send failures above already report a missing controller. */
        spi_link_master_heartbeat(SEND_TIMEOUT_MS);
        last_tx_ms = millis();
    }
#endif
    delay(POLL_MS);
}
