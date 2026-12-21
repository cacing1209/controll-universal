# Controller slave: game input (ESP32, Arduino)

Versi Arduino dari `../controller_slave` (ESP-IDF). Perilaku, pin, payload JSON, dan protokol SPI sama persis; lihat `../controller_slave/README.md` untuk detail payload dan wiring.

Kontrak endpoint dan arti tiap field payload ada di [`endpoint.json`](endpoint.json) (sebelumnya catatan `b buttonu,l,r,d,a,b,c,e.txt`).

## Perbedaan dengan versi ESP-IDF

| | `controller_slave` (ESP-IDF) | `controller_slave_arduino` |
|---|---|---|
| Entry point | `app_main()` | `setup()` / `loop()` |
| Protokol | `components/link_proto` | `lib/link_proto` (salinan identik) |
| SPI master | `components/spi_link_master` (driver `spi_master`, DMA) | `lib/spi_link_master` (port ke `SPIClass`, CS dikendalikan manual) |
| Susun JSON | `snprintf` | ArduinoJson (`lib_deps`) |
| Timeout `spi_link_master_send` | `TickType_t` | milidetik (`uint32_t`) |
| Log | `ESP_LOGI(TAG, ...)` | `Serial` 115200 baud |

`lib/link_proto` adalah salinan dari `../controller_master/components/link_proto`; jika di sana berubah, salin ulang. `lib/spi_link_master` adalah port manual: perubahan logika retry/handshake di versi ESP-IDF harus diterapkan juga di sini.

## Build & flash

```sh
pio run -t upload -t monitor
```

Log saat tombol ditekan:

```
game: up=1 down=0 left=0 right=0 pressed=1
```

`game: send up failed: ESP_ERR_TIMEOUT` berarti controller belum memberi READY. Cek kabel READY/GND dan pastikan controller sudah menyala.
