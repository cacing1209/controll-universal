# Controller: SPI → Ethernet/WiFi gateway (WT32-ETH01)

Versi firmware: **v0.2.0** (`version.txt`). Nilai ini masuk ke app descriptor ESP-IDF saat build dan ditampilkan di halaman web (judul dan baris **Firmware**), bersama tanggal build dan versi ESP-IDF. Untuk rilis baru: ubah `version.txt`, commit, lalu `git tag vX.Y.Z` dengan angka yang sama.

Controller ini menerima pesan dari device ESP lewat SPI, lalu meneruskannya ke server sebagai HTTP POST melalui Ethernet, dengan WiFi sebagai cadangan (opsional).

- **Core 0**: Ethernet (EMAC + LAN8720), WiFi, lwIP, dan task HTTP uplink.
- **Core 1**: ISR dan task SPI slave yang mengisi queue pesan.

Isi pesan adalah objek JSON yang disusun oleh device (maks 242 byte), misalnya:

```json
{"sensor":"temperature","value":28.5,"session":1796268600}
```

Controller tidak mengurai atau mengubah JSON tersebut; body POST ke server sama persis dengan yang dikirim device. Field bebas, jadi device baru (sensor, button, dll.) cukup mengubah JSON-nya sendiri.

## Arsitektur

```mermaid
flowchart LR
  D[Device ESP<br/>spi_link_master] -- SPI + READY --> S[spi_link_slave<br/>core 1]
  S -- JSON payload --> Q[(FreeRTOS queue)]
  Q --> U[eth_uplink<br/>core 0]
  U -- HTTP POST JSON --> SRV[Server]
  B[Browser] -- HTTP :1080 --> W[web_config<br/>core 0]
  W -- status / scan / set WiFi --> U
```

| Komponen | Lokasi | Dipakai di | Fungsi |
|---|---|---|---|
| `link_proto` | `components/link_proto` | controller & device | Encode/decode frame, validasi nama device, CRC |
| `spi_link_slave` | `components/spi_link_slave` | controller | SPI slave + DMA, memasukkan pesan ke queue |
| `eth_uplink` | `components/eth_uplink` | controller | Ethernet LAN8720 + WiFi cadangan, dan pengiriman HTTP POST |
| `web_config` | `components/web_config` | controller | Halaman web konfigurasi WiFi/URL server + status + versi firmware di port 1080 |
| `spi_link_master` | `components/spi_link_master` | device | API kirim pesan ke controller |

## Wiring

### SPI controller ↔ device

| Sinyal | Pin WT32-ETH01 | Arah | Pin device |
|---|---|---|---|
| MOSI | GPIO15 | device → controller | bebas (diatur di config) |
| MISO | GPIO4 | controller → device | bebas |
| SCLK | GPIO14 | device → controller | bebas |
| CS | GPIO32 | device → controller | bebas |
| READY | GPIO33 | controller → device | bebas (input, ada interrupt) |
| GND | GND | — | GND |

Ground kedua board wajib disambung. Kabel SPI sebaiknya pendek (< 20 cm) untuk clock 8 MHz.

### Ethernet (onboard WT32-ETH01, sudah fixed)

| Fungsi | GPIO |
|---|---|
| MDC | 23 |
| MDIO | 18 |
| RMII clock in (50 MHz) | 0 |
| Enable oscillator PHY | 16 |
| Alamat PHY LAN8720 | 1 |

GPIO0 dipakai sebagai input clock RMII. Kalau board gagal masuk mode download, tahan tombol/jumper IO0 ke GND saat reset.

### WiFi (cadangan) dan halaman web

Atur WiFi lewat browser, mirip Sonoff/Tasmota. Halaman: `http://<ip-controller>:1080/` (login `admin` / `CONTROLLER_WEB_PASSWORD`). Halamannya HTML polos tanpa stylesheet — tabel `border=1` dan kontrol bawaan browser — supaya kecil dan cepat dirender di HP tua; satu-satunya pewarnaan adalah hijau/merah pada nilai status.

> **Port 1080, bukan 80.** Banyak router bawaan ISP memfilter atau membajak port 80 ke arah klien LAN, sehingga halaman terlihat "timeout" padahal firmware jalan normal (uplink POST ke server tetap sukses karena itu koneksi keluar). Port diatur di `CONTROLLER_WEB_PORT` (menuconfig) kalau mau dipindah.

- **Lewat LAN**: buka `http://<ip-ethernet-controller>:1080/`. IP-nya ada di log `eth got ip`, di daftar DHCP router, atau cari otomatis dengan `python server/scan_controller.py` (lihat bawah).
- **Tanpa jaringan sama sekali** (kabel lepas dan WiFi belum diatur/gagal) selama 15 s, controller membuka access point `Controller-XXXX` (password `CONTROLLER_AP_PASSWORD`, default `controller`). Sambungkan HP/laptop ke AP itu lalu buka `http://192.168.4.1:1080`. AP mati lagi setelah ada uplink dan tidak ada klien yang tersambung ke AP. Selama Ethernet masih punya IP, AP ini **tidak** menyala, jadi `192.168.4.1` memang tidak bisa dipakai untuk menguji saat kabel LAN tersambung.
- Di halaman: lihat status (jalur aktif, IP Ethernet/WiFi, sinyal, server, isi antrian), tekan **Scan jaringan**, pilih SSID, isi password, **Simpan & connect**. Langsung dipakai tanpa reboot dan disimpan di NVS (bertahan setelah reboot/flash ulang firmware). SSID kosong = WiFi station dimatikan.
- Bagian **Server**: ubah URL tujuan POST lalu **Simpan URL**. Harus `http://` atau `https://` dengan host, maks 159 karakter. Langsung dipakai tanpa reboot (koneksi lama ditutup, pesan yang masih mengantri ikut terkirim ke URL baru) dan disimpan di NVS. **Kosongkan field lalu Simpan = hapus dari NVS, kembali ke `CONTROLLER_SERVER_URL` bawaan firmware**; baris URL di tabel status diberi tanda `(bawaan)`. Bawaan firmware sendiri kosong, jadi board yang belum diatur menampilkan `belum diatur`: tidak ada yang dikirim, pesan menumpuk di antrian, dan LED merah tetap kedip sampai URL diisi.
- Bagian **Perangkat**: tombol **Restart controller** (ada konfirmasi) me-reboot board; halaman reload sendiri setelah 6 s. Tombol **Reset pabrik** (ada konfirmasi) menghapus SSID, password WiFi dan URL server dari NVS, langsung mematikan station, lalu board restart ke kondisi kosong — setelah itu satu-satunya jalan masuk adalah LAN atau AP `Controller-XXXX`.
- `CONTROLLER_WIFI_SSID`/`CONTROLLER_WIFI_PASSWORD`/`CONTROLLER_SERVER_URL` di menuconfig semuanya kosong secara bawaan dan hanya jadi nilai awal selama belum ada yang disimpan dari web. Untuk kembali ke kondisi pabrik tanpa kabel serial: **Reset pabrik** di halaman web; lewat serial: `pio run -e wt32-eth01 -t erase` lalu upload ulang.

Pemilihan jalur:

- Ethernet selalu jadi jalur utama: selama Ethernet punya IP, semua trafik ke server lewat Ethernet walaupun WiFi juga tersambung. Socket HTTP diikat (bind) ke interface yang dipilih, jadi tetap benar meskipun Ethernet dan WiFi ada di subnet yang sama.
- Kabel dicabut atau DHCP Ethernet hilang → trafik otomatis pindah ke WiFi. Kabel tersambung lagi dan dapat IP → kembali ke Ethernet.
- Setiap ada interface dapat/kehilangan IP, koneksi ke server dibuka ulang lewat jalur yang aktif (ada satu handshake TLS lagi kalau `https`).
- WiFi tetap tersambung di background walaupun Ethernet aktif, jadi perpindahan tidak menunggu proses connect/DHCP. Power save WiFi dimatikan.
- DNS memakai server DNS dari interface dengan prioritas tertinggi yang punya IP (`CONFIG_ESP_NETIF_SET_DNS_PER_DEFAULT_NETIF`). Nama server **selalu** diresolve sebagai IPv4 (`HTTP_ADDR_TYPE_INET`): board tidak punya alamat IPv6 global (`LWIP_IPV6_AUTOCONFIG` mati), jadi record AAAA — yang dipunyai hampir semua host di belakang Cloudflare — hanya berujung `esp-tls: select() timeout` setelah 5 s dan satu pesan gagal terkirim.
- Hanya 2.4 GHz (batas ESP32). Kalau AP tidak ketemu atau password salah, controller mencoba ulang dengan jeda 1 s ×2 sampai 30 s; status dan kode reason tampil di halaman web.

### Cari IP controller di jaringan (`server/scan_controller.py`)

Scanner untuk menemukan controller tanpa membuka halaman DHCP router. Probe TCP ke port web lalu `GET /api/id`; hanya host yang menjawab JSON identitas (`{"device":"controller_master",...}`) yang dihitung sebagai controller. Endpoint ini tidak butuh login.

```sh
python server/scan_controller.py                      # otomatis: /24 dari setiap IPv4 lokal
python server/scan_controller.py --ip 192.168.50      # 3 oktet: 192.168.50.1 .. .254
python server/scan_controller.py --ip 192.168.50.17   # satu host
python server/scan_controller.py --ip 192.168.50.0/24 --port 1080 --json
```

| Opsi | Default | Fungsi |
|---|---|---|
| `--ip` | semua IPv4 lokal | 3 oktet, CIDR, atau satu host. Boleh diulang |
| `--port` | 1080 | Port halaman web (`CONTROLLER_WEB_PORT`) |
| `--timeout` | 0.6 | Batas waktu per percobaan, detik |
| `--tries` | 2 | Percobaan per host yang listen sebelum dianggap bukan controller |
| `--workers` | 128 | Jumlah probe paralel (254 host ≈ 1 detik) |
| `--json` | — | Keluaran JSON, bukan tabel |

Satu board menjawab di **semua** alamatnya. Kalau Ethernet dan WiFi aktif bersamaan, board yang sama muncul di dua IP. Scanner menyatukannya jadi satu entri berdasarkan pasangan `eth_ip`/`wifi_ip` di `/api/id`, lalu mendaftar alamatnya per interface.

Contoh keluaran:

```
scanning 254 host(s) on port 1080 ...
  1 controller(s) on 2 address(es)
  controller  fw v0.2.0  server ok  queued 0
      eth   http://93.144.178.11:1080/
      wifi  http://93.144.178.8:1080/
  port open, not a controller  93.144.178.1:1080
```

Baris pertama adalah jumlah board, bukan jumlah IP: `1 controller(s) on 2 address(es)` berarti satu board dengan dua interface, bukan dua board. Alamat bertanda `(no answer on this scan)` ada di identitas board tapi tidak ikut terscan (di luar rentang `--ip`, atau interface itu sedang tidak bisa dihubungi).

Exit code 0 kalau ada controller ketemu, 1 kalau tidak. Baris `port open, not a controller` membedakan "port salah/diblokir" dari "ada yang listen tapi bukan controller".

Halaman web controller hanya punya 4 socket (`max_open_sockets`) dan berbagi CPU dengan task uplink yang sedang TLS, jadi satu percobaan tunggal bisa kalah balapan dan board yang hidup hilang dari hasil scan. Itu sebabnya `--tries` default 2: host yang pernah menerima koneksi dicoba ulang sebelum ditulis sebagai bukan controller. Kalau hasilnya masih naik-turun, naikkan `--timeout` dulu, baru `--tries`.

### LED status

GPIO36/39 di ESP32 hanya bisa input, jadi LED status dipasang di pin yang bisa output:

| LED | GPIO | Pasang (active low) |
|---|---|---|
| Merah (server) | IO2 | 3V3 → LED → resistor 330 Ω → IO2 |
| Biru (controller_slave) | IO12 | 3V3 → LED → resistor 330 Ω → IO12 |

| LED | Nyala terus | Kedip |
|---|---|---|
| Merah | Komunikasi terakhir dengan server berhasil | Server tidak bisa dihubungi, kabel lepas, belum dapat IP, atau belum pernah kontak |
| Biru | Ada frame SPI valid dalam 2 s terakhir | Device mati, kabel SPI lepas, atau frame rusak terus (`BAD_CRC`/`short transfer`) |

Kecepatan kedip diatur dengan `#define INTERVAL_LED_FLIPFLOP` (ms per toggle) di `src/main.c`. Pin, polaritas, dan batas waktu ada di sebelahnya (`LED_RED_GPIO`, `LED_BLUE_GPIO`, `LED_ACTIVE_LOW`, `SLAVE_TIMEOUT_MS`). Dalam mode `PING_PONG` SPI tidak dijalankan, jadi LED biru selalu kedip.

`#define LED_STATUS 1` di `src/main.c` (default) menjalankan task `led`. Setel ke `0` untuk membuang seluruh kode LED dari build (task `led`, `gpio_config`, log `merah`/`biru`) sehingga IO2 dan IO12 tidak disentuh firmware sama sekali — berguna saat mendiagnosa boot/flash. Firmware tidak menentukan level IO12 saat reset; itu ditentukan wiring, jadi pasang active low seperti tabel di atas (atau pindah LED biru ke IO5/IO17).

IO2 dan IO12 adalah pin strapping. Wiring active low di atas aman. Jangan pasang pull-up ke IO12, karena IO12 HIGH saat boot membuat ESP32 gagal start (tegangan flash salah).

## Protokol SPI

### Alur transaksi

Device bertindak sebagai master dan controller sebagai slave. Setiap transaksi panjangnya tepat **256 byte** dan full-duplex.

```mermaid
sequenceDiagram
  participant D as Device (master)
  participant C as Controller (slave)
  C->>D: READY = 1 (transaksi siap)
  D->>C: DATA seq=N (MOSI)
  C->>D: READY = 0 → proses frame → READY = 1
  D->>C: POLL seq=N
  C-->>D: REPLY ack=N status=OK (MISO)
```

1. Controller menyiapkan transaksi, lalu menaikkan READY.
2. Device menunggu rising edge READY, kemudian mengirim frame **DATA**.
3. Controller memvalidasi frame, memasukkannya ke queue, lalu menyiapkan **REPLY** untuk transaksi berikutnya.
4. Device mengirim frame **POLL** untuk mengambil REPLY tersebut lewat MISO.
5. Jika REPLY bukan `OK` untuk seq yang sama, device mengulang langkah 2 dengan seq yang sama.

POLL tidak mengubah REPLY yang sedang disiapkan. Seq yang sama dengan seq terakhir yang diterima dibalas `OK` tanpa dimasukkan ke queue lagi, sehingga pengiriman ulang tidak menggandakan pesan.

Saat tidak ada pesan, device mengirim satu POLL tiap 500 ms sebagai heartbeat (`spi_link_master_heartbeat`). Heartbeat tidak menghasilkan pesan ke server, hanya membuat LED biru controller tetap nyala.

### Layout frame (little endian)

| Offset | Tipe | Field | Keterangan |
|---|---|---|---|
| 0 | u16 | magic | `0x4B4C` ("LK") |
| 2 | u8 | version | `2` |
| 3 | u8 | type | 1 = DATA, 2 = POLL, 3 = REPLY |
| 4 | u16 | seq | DATA/POLL: nomor urut. REPLY: seq yang di-ack |
| 6 | u8 | status | hanya REPLY (lihat tabel status) |
| 7 | u8 | reserved | 0 |
| 8 | u16 | len | panjang payload (hanya DATA) |
| 10 | u8[242] | payload | JSON dari device, sisanya diisi 0 |
| 252 | u16 | crc | CRC-16/X-25 atas byte 0..251 |
| 254 | u16 | reserved | 0 |

Pada POLL dan REPLY, `len` dan payload (byte 8..251) bernilai 0.

### Status REPLY

| Kode | Nama | Arti | Tindakan device |
|---|---|---|---|
| 0 | `NONE` | Belum ada DATA yang diproses | ulang |
| 1 | `OK` | Pesan masuk queue (atau duplikat dari pesan yang sudah diterima) | selesai |
| 2 | `BAD_CRC` | CRC salah (noise atau wiring) | ulang |
| 3 | `BAD_FRAME` | Magic/version/type/payload salah, atau transfer kurang dari 256 byte | ulang |
| 4 | `BUSY` | Queue controller penuh | tunggu 20 ms lalu ulang |

### Aturan payload

Payload harus 2–242 byte, diawali `{`, diakhiri `}`, dan tidak mengandung byte NUL (`link_payload_valid`). Hanya framing ini yang dicek; validitas JSON lengkap menjadi tanggung jawab device (server akan membalas 400 untuk JSON rusak, dan controller akan terus mengulang pesan itu). Payload tidak valid ditolak dengan `ESP_ERR_INVALID_ARG` di device, atau `BAD_FRAME` di controller.

### Parameter SPI

| Parameter | Nilai |
|---|---|
| Mode | 0 (harus sama di kedua sisi) |
| Clock | default 8 MHz, maksimal 10 MHz |
| DMA | aktif di kedua sisi |
| Host | `SPI2_HOST` |

## Uplink ke server

Setiap pesan dikirim sebagai:

```http
POST <CONFIG_CONTROLLER_SERVER_URL>
Content-Type: application/json

{"sensor":"temperature","value":28.5,"session":1796268600}
```

Body adalah payload dari device apa adanya. Untuk device `"game"` (joystick + button), lihat `../controller_slave/README.md#payload-json`.

Perilaku pengiriman:

- Pesan baru dihapus dari queue setelah server membalas **2xx**.
- Error jaringan atau status non-2xx membuat pesan yang sama dikirim ulang dengan backoff 250 ms ×2 hingga maksimal 10 s. Urutan pesan tetap terjaga.
- Selama tidak ada interface yang punya IP (kabel lepas/DHCP gagal dan WiFi tidak tersambung atau tidak dipakai), pengiriman berhenti dan pesan menumpuk di queue. Kalau queue penuh, device menerima `BUSY`.
- Koneksi memakai keep-alive, jadi handshake TLS hanya terjadi saat koneksi baru dibuka.
- Kalau tidak ada pesan selama `probe_interval_ms` (5 s), controller mengirim `GET` ke URL yang sama sebagai cek kesehatan. Balasan apa pun di bawah 500 (server uji membalas 405) dianggap server hidup. Hasil cek ini dan hasil POST terakhir menentukan LED merah.
- Pengiriman bersifat *at-least-once*: jika server sudah memproses pesan tetapi balasannya hilang, pesan akan terkirim lagi. Server sebaiknya melakukan deduplikasi berdasarkan field dari device (misalnya nomor urut di dalam JSON).

### HTTPS

Cukup ganti URL ke `https://...` (lewat halaman web atau `CONTROLLER_SERVER_URL`); tidak perlu ubah kode.

- Sertifikat server diverifikasi memakai certificate bundle Mozilla bawaan ESP-IDF (`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y`). Server dengan sertifikat dari CA publik (Let's Encrypt, dll.) langsung jalan.
- Sertifikat **self-signed** atau CA internal tidak lolos verifikasi. Tambahkan CA tersebut lewat `menuconfig → Component config → mbedTLS → Certificate Bundle → Add custom certificates to the default bundle`.
- Versi TLS: 1.2 aktif, 1.3 mati (default sdkconfig).
- Verifikasi tanggal sertifikat (`MBEDTLS_HAVE_TIME_DATE`) mati secara default, jadi tidak perlu SNTP.
- Biaya: handshake pertama ±1–2 s di ESP32, RAM ±40 KB per koneksi, stack task uplink 8192.

### Server uji cepat

`server/server.py` (Python 3, tanpa dependency) menerima `POST /api/controller/message`, mencetak setiap pesan, dan menyimpannya ke `messages.jsonl`. Setiap baris log berisi body JSON mentah persis seperti yang dikirim controller. Untuk payload tombol dari slave (lihat `../controller_slave/README.md`), di belakangnya ditambahkan hasil dekode, misalnya `{"b":"l","v":1,"m":"58:2A:BD:74:3D:E8","t":"d"}  -> 58:2A:BD:74:3D:E8 left=1 (digital)`, dan status terakhir disimpan per MAC.

Server juga melacak device yang online. Identitas device diambil dari MAC `m` (slave), selain itu dari IP pengirim (controller). Perubahan status dicetak sekali, bukan tiap pesan:

```
2026-12-20T19:58:44.551       127.0.0.1  ++ ONLINE  slave 58:2A:BD:74:3D:E8
2026-12-20T19:58:48.212       127.0.0.1  -- OFFLINE slave 58:2A:BD:74:3D:E8 (silent 15s, 42 msg since 2026-12-20T19:58:44.552)
2026-12-20T19:59:10.374       127.0.0.1  ++ ONLINE  slave 58:2A:BD:74:3D:E8 (back after silence)
```

Device dianggap offline kalau diam lebih lama dari `--offline-after` (default 15 detik; controller yang ping tiap `PING_PERIOD_MS` tetap terhitung online). `GET /` menampilkan `{"devices": [...], "online": n, "buttons": {mac: {tombol: v}}, "recent": [50 pesan terakhir]}`, tiap device berisi `id`, `kind`, `ip`, `online`, `first_seen`, `last_seen`, `messages`, `silent_s`.

```sh
python server/server.py                                        # http://0.0.0.0:8080
python server/server.py --offline-after 30                     # lebih toleran untuk device yang jarang kirim
python server/server.py --port 8443 --cert fullchain.pem --key privkey.pem   # HTTPS langsung (file sertifikat asli)
```

Untuk HTTPS dengan sertifikat CA publik, lebih mudah jalankan mode HTTP di belakang reverse proxy/tunnel (Caddy, nginx, Cloudflare Tunnel) yang memegang sertifikatnya.

## Konfigurasi

Jalankan `pio run -e wt32-eth01 -t menuconfig`, lalu buka menu **Controller**:

| Opsi | Default | Fungsi |
|---|---|---|
| `CONTROLLER_SERVER_URL` | kosong | Tujuan POST bawaan, maks 159 karakter. Kosong = belum ada server, pesan ditahan di antrian. Diganti oleh yang disimpan dari web |
| `CONTROLLER_MSG_QUEUE_LEN` | 64 | Jumlah pesan yang bisa ditampung saat server/link down |
| `CONTROLLER_WIFI_SSID` | kosong | SSID WiFi awal, maks 32 karakter. Diganti oleh yang disimpan dari web |
| `CONTROLLER_WIFI_PASSWORD` | kosong | Password WiFi awal. Kosong = jaringan terbuka, selain itu 8–63 karakter |
| `CONTROLLER_AP_PASSWORD` | `controller` | Password AP setup `Controller-XXXX`. Kosong = AP terbuka |
| `CONTROLLER_WEB_PORT` | 1080 | Port halaman web. Dipakai juga oleh `server/scan_controller.py --port` |
| `CONTROLLER_WEB_PASSWORD` | `admin` | Password login halaman web (user `admin`). Kosong = tanpa login |

`sdkconfig.defaults` berisi pengaturan wajib berikut:

```
CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU0=y   # lwIP di core 0
CONFIG_ESP_MAIN_TASK_AFFINITY_CPU0=y     # app_main di core 0 (EMAC task ikut core ini)
CONFIG_SPI_SLAVE_ISR_IN_IRAM=y
CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_0=y  # task WiFi di core 0
CONFIG_ESP_NETIF_SET_DNS_PER_DEFAULT_NETIF=y   # DNS ikut interface aktif (Ethernet/WiFi)
CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y         # flash WT32-ETH01 = 4 MB
CONFIG_PARTITION_TABLE_SINGLE_APP_LARGE=y   # app 1.5 MB: Ethernet + WiFi + TLS > 1 MB default
```

File ini hanya dibaca saat `sdkconfig.wt32-eth01` dibuat. Kalau ada perubahan di `sdkconfig.defaults`, hapus `sdkconfig.wt32-eth01` supaya dibuat ulang. Kalau file itu diubah manual, pastikan nilai di atas tetap ada.

## Build & flash

```sh
pio run -e wt32-eth01                 # build
pio run -e wt32-eth01 -t upload       # flash (pakai USB-UART eksternal, IO0 ke GND saat reset)
pio device monitor -b 115200          # log
```

Satu-satunya env adalah `wt32-eth01`. `eth_uplink` butuh EMAC internal (ESP32/ESP32-P4); target tanpa EMAC seperti ESP32-S3 gagal build dengan pesan `eth_uplink needs the internal EMAC`.

Log normal saat start:

```
I eth_uplink: forwarding to http://... on core 0, wifi "MyWiFi"
I web_config: web config on port 1080 (login admin)
I spi_link_slave: listening on host 1 (mosi=15 miso=4 sclk=14 cs=32 ready=33) core 1
I eth_uplink: eth link up
I eth_uplink: eth got ip 192.168.1.50 gw 192.168.1.1
I eth_uplink: server traffic via ethernet (...)
I eth_uplink: wifi connected to MyWiFi
I eth_uplink: wifi got ip 192.168.1.77 gw 192.168.1.1
```

### Debug log

Ubah `#define DEBUG_SYS` di `src/main.c`, build, lalu flash:

- `1`: log `ESP_LOGD` dari `eth_uplink` dan `spi_link_slave` ikut tampil di serial monitor, misalnya `rx seq=... device=...` per pesan SPI dan `POST ... -> 200` per pengiriman.
- `0`: hanya log INFO/WARN/ERROR.

Log debug bisa tampil karena `sdkconfig.defaults` menyertakan `CONFIG_LOG_MAXIMUM_LEVEL_DEBUG=y`. Kalau opsi ini hilang, `ESP_LOGD` dibuang saat compile dan `DEBUG_SYS 1` tidak menampilkan apa-apa.

## API

### Controller

```c
#include "eth_uplink.h"
#include "spi_link_slave.h"

void app_main(void)   // berjalan di core 0
{
    QueueHandle_t q = xQueueCreate(64, sizeof(link_msg_t));

    eth_uplink_config_t eth = ETH_UPLINK_WT32_ETH01_CONFIG("http://server/api", q);
    ESP_ERROR_CHECK(eth_uplink_start(&eth));          // wajib dipanggil dari core 0

    spi_link_slave_config_t spi = SPI_LINK_SLAVE_WT32_ETH01_CONFIG(q);
    ESP_ERROR_CHECK(spi_link_slave_start(&spi));      // task + ISR di core 1
}
```

`eth_uplink_config_t`:

| Field | Default WT32 | Keterangan |
|---|---|---|
| `url` | — | disalin internal |
| `in_queue` | — | item berupa `link_msg_t` (len + payload JSON), consumer tunggal |
| `core_id` | 0 | harus sama dengan core pemanggil |
| `task_prio` / `task_stack` | 5 / 8192 | 8192 dibutuhkan untuk handshake TLS (https) |
| `http_timeout_ms` | 5000 | |
| `probe_interval_ms` | 5000 | cek kesehatan (`GET`) saat tidak ada pesan selama ini |
| `phy_addr`, `phy_power_gpio`, `mdc_gpio`, `mdio_gpio`, `rmii_clk_gpio` | 1, 16, 23, 18, 0 | wiring board |
| `wifi_ssid`, `wifi_password` | `NULL` | WiFi awal selama NVS belum berisi jaringan. Disalin internal |
| `ap_password` | `NULL` | password AP setup; `NULL`/`""` = AP terbuka |

`spi_link_slave_config_t`:

| Field | Default WT32 | Keterangan |
|---|---|---|
| `host` | `SPI2_HOST` | |
| `gpio_mosi/miso/sclk/cs/ready` | 15/4/14/32/33 | |
| `mode` | 0 | harus sama dengan master |
| `out_queue` | — | queue penuh → device menerima `BUSY` |
| `core_id` | 1 | core untuk task dan ISR SPI |
| `task_prio` / `task_stack` | 10 / 4096 | |

Kedua fungsi start hanya boleh dipanggil sekali (single instance) dan mengembalikan `ESP_ERR_INVALID_STATE` jika dipanggil ulang.

Status untuk indikator: `eth_uplink_server_ok()` (komunikasi terakhir dengan server berhasil) dan `spi_link_slave_alive(timeout_ms)` (ada frame valid dalam `timeout_ms`).

Untuk halaman web (dipakai `web_config`): `eth_uplink_get_status(&st)`, `eth_uplink_wifi_scan(list, &n)` (blocking ±2 s), `eth_uplink_set_wifi(ssid, password)` (simpan ke NVS + connect tanpa reboot), `eth_uplink_set_url(url)` (simpan ke NVS + pakai tanpa reboot; `""` = hapus, kembali ke default firmware).

`web_config_start(&(web_config_config_t){.password = "...", .core_id = 0, .port = 1080})` dipanggil setelah `eth_uplink_start`; `.port = 0` berarti 1080. Endpoint: `GET /`, `GET /api/status`, `GET /api/scan`, `GET /api/id`, `POST /api/wifi` (form `ssid`, `password`), `POST /api/url` (form `url`), `POST /api/restart`. `GET /api/status` juga mengembalikan `fw` (versi dari `version.txt`), `fw_built` (tanggal + jam build), dan `idf` (versi ESP-IDF), diambil dari `esp_app_get_description()`. `GET /api/id` adalah satu-satunya endpoint tanpa login, dipakai `server/scan_controller.py` untuk mengenali controller saat scan jaringan.

### Device (ESP master)

Salin `components/link_proto` dan `components/spi_link_master` ke folder `components/` di project device. ESP-IDF akan mendeteksinya otomatis.

```c
#include "spi_link_master.h"

void app_main(void)
{
    spi_link_master_config_t cfg = SPI_LINK_MASTER_DEFAULT_CONFIG();
    cfg.gpio_mosi  = 23;
    cfg.gpio_miso  = 19;
    cfg.gpio_sclk  = 18;
    cfg.gpio_cs    = 5;
    cfg.gpio_ready = 4;
    ESP_ERROR_CHECK(spi_link_master_init(&cfg));

    char json[LINK_PAYLOAD_MAX + 1];
    for (int v = 0;; v++) {
        snprintf(json, sizeof(json), "{\"sensor\":\"temperature\",\"value\":%d.5,\"session\":1}", v);
        esp_err_t err = spi_link_send(json, pdMS_TO_TICKS(1000));
        if (err != ESP_OK) {
            ESP_LOGW("app", "send failed: %s", esp_err_to_name(err));
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}
```

| Fungsi | Return |
|---|---|
| `spi_link_master_init(cfg)` | `ESP_OK`; error dari driver SPI/GPIO; `ESP_ERR_INVALID_STATE` jika init dua kali |
| `spi_link_master_send(payload, len, timeout)` | `ESP_OK` = controller sudah memasukkan pesan ke queue; `ESP_ERR_TIMEOUT` = READY tidak muncul atau masih `BUSY`/error sampai timeout; `ESP_ERR_INVALID_ARG` = payload tidak valid (lihat aturan payload) |
| `spi_link_send(json, timeout)` | sama, untuk string JSON NUL-terminated |
| `spi_link_master_heartbeat(timeout)` | kirim satu POLL tanpa pesan. Panggil tiap ±500 ms saat idle supaya LED biru controller tetap nyala. `ESP_ERR_TIMEOUT` = controller tidak siap |

Fungsi send thread-safe (memakai mutex) dan blocking. Satu pesan membutuhkan minimal 2 transaksi SPI (DATA + POLL).

## Batasan

- Satu controller hanya menerima **satu** device master. Untuk banyak device, controller harus menjadi master yang polling tiap device, atau perlu jalur arbitrase tambahan.
- Queue hanya ada di RAM, jadi pesan yang belum terkirim hilang saat controller reboot.
- Belum ada pesan balik dari server ke device. REPLY hanya berisi status penerimaan.
- Server menerima pesan *at-least-once*, jadi deduplikasi dilakukan di sisi server.

## Troubleshooting

| Gejala | Kemungkinan penyebab |
|---|---|
| Device selalu `ESP_ERR_TIMEOUT` | READY tidak tersambung, GND belum disambung, controller belum start |
| Log `rejected, status=2` (BAD_CRC) berulang | Clock terlalu tinggi, kabel terlalu panjang, mode SPI beda |
| Log `short transfer` | CS dilepas sebelum 256 byte terkirim, atau master mengirim panjang yang salah |
| Device sering menerima `BUSY` | Server lambat/down; perbesar `CONTROLLER_MSG_QUEUE_LEN` atau cek log `POST ... failed` |
| Tidak ada `got ip` | Kabel/DHCP; cek log `link up`. Kalau tidak muncul, cek GPIO16 (oscillator PHY) |
| `eth_uplink_start` gagal "call from core" | Dipanggil dari task di core 1; panggil dari `app_main` dengan `ESP_MAIN_TASK_AFFINITY_CPU0` |
| LED merah kedip padahal POST `-> 200` | Cek `probe_interval_ms`: server membalas `GET` dengan 5xx (tunnel tanpa backend). Kalau pakai server sendiri, pastikan `GET` ke URL tidak 5xx |
| LED biru kedip padahal device jalan | Firmware device belum memanggil `spi_link_master_heartbeat`, atau frame rusak (cek `BAD_CRC`/`short transfer`) |
