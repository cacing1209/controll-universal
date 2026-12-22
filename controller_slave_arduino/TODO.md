# TODO: OTA upgrade slave (opsi A: WiFi langsung di slave)

Status: belum dikerjakan. Hanya rencana.

## Keputusan

- Jalur: **A**. Slave konek WiFi sendiri dan menarik `.bin` dari server lewat HTTP(S) (`HTTPUpdate` / `Update`).
- Jalur SPI ke controller tidak diubah. `link_proto` tidak perlu diubah.
- Trigger: belum diputuskan, lihat bagian "Trigger" di bawah.

## Data memori (diukur dari build 2026-12-22, `AUTOTEST=1`)

| | Nilai |
|---|---|
| Firmware | 289.536 B (~283 KB) |
| Slot OTA (`app0`, `app1`) | 1.310.720 B (1.280 KB) per slot, dari `default.csv` |
| Terpakai per slot | 22,1% |
| RAM statis (`.data`+`.bss`) | ~79 KB dari 320 KB |
| RAM tambahan `Update` | ~4 KB buffer sektor |
| Rollback bootloader | aktif (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`) |

Tidak perlu `board_build.partitions` custom: 2 slot OTA sudah ada. Firmware akan bertambah karena stack WiFi + HTTPClient; cek ukurannya setelah ditambah, harus tetap jauh di bawah 1.280 KB.

## Flow

```
slave (cek versi)            server
  | GET /api/firmware/check?m=MAC&fw=VERSI
  |--------------------------->|
  |<---- {update:false}  atau  {update:true, ver, url, size, sha256}
  | GET url (.bin)
  |--------------------------->|
  |<---- stream .bin ----------|
  | tulis ke slot OTA tidak aktif (Update.write)
  | verifikasi sha256, Update.end(true)
  | reboot -> bootloader boot slot baru (status "pending verify")
  | firmware baru jalan, cek sehat -> esp_ota_mark_app_valid_cancel_rollback()
  | gagal / crash sebelum mark valid -> bootloader rollback ke slot lama
```

## Trigger (pilih salah satu atau gabung)

1. **Cek periodik ke server** tiap N menit, dan sekali saat boot. Server yang memutuskan `update:true` per MAC. Terkontrol, bisa per perangkat. Rekomendasi.
2. **Server mendorong flag** lewat respons POST ke controller, lalu diteruskan ke slave. Butuh jalur balik SPI, jadi bukan opsi A murni. Tidak dipakai.
3. **Manual lokal**: tahan tombol saat boot atau perintah di Serial, untuk fallback dan debugging.

Yang perlu diputuskan: interval cek, dan apakah WiFi dinyalakan hanya saat cek (hemat daya) atau selalu menyala.

## Tugas

### Slave (`src/main.cpp`)
- [ ] Definisikan versi firmware (`#define FW_VERSION` atau dari `-D` di `platformio.ini`).
- [ ] Sertakan versi di payload (field baru, mis. `fw`) agar server tahu versi tiap slave. Update `endpoint.json`.
- [ ] Konfigurasi WiFi: SSID, password, URL server. Jangan hardcode di repo (pakai `-D` dari file yang di-gitignore, atau NVS).
- [ ] `ota_check()`: konek WiFi, GET `/api/firmware/check`, parse JSON.
- [ ] `ota_apply()`: `HTTPUpdate`/`Update` dengan verifikasi sha256 sebelum `Update.end()`.
- [ ] Hentikan `analog_step()` dan pengiriman SPI selama OTA berjalan.
- [ ] Panggil `esp_ota_mark_app_valid_cancel_rollback()` setelah boot baru lolos cek (mis. heartbeat SPI pertama sukses).
- [ ] Log progres ke Serial.
- [ ] Tambah `-DCORE_DEBUG_LEVEL` / log error OTA yang jelas.

### Server (lokasi kode belum ditemukan di repo yang sudah dibaca)
- [ ] Cari dulu di mana kode server berada.
- [ ] Endpoint `GET /api/firmware/check?m=<MAC>&fw=<versi>`.
- [ ] Endpoint yang menyajikan file `.bin`.
- [ ] Penyimpanan target versi per MAC (atau global).
- [ ] Hitung dan sertakan `sha256` + `size` di respons.

### Pengujian
- [ ] OTA sukses: versi naik, slot aktif berpindah.
- [ ] `.bin` rusak / sha256 salah: slot lama tetap jalan.
- [ ] Firmware baru sengaja crash sebelum mark valid: rollback ke slot lama.
- [ ] Putus WiFi di tengah unduhan: slave tetap jalan di firmware lama.
- [ ] Ukur heap bebas saat OTA berjalan (belum diukur).

## Risiko / catatan

- Brick: tanpa `mark_app_valid` yang benar, firmware baru akan di-rollback terus. Dengan salah panggil (selalu valid), firmware crash tidak di-rollback. Uji kedua kasus.
- ADC2 tidak bisa dipakai saat WiFi aktif. `PIN_ANALOG` (GPIO34) ada di ADC1, jadi aman. Pin tombol (25, 26, 27, 13, 32) hanya dipakai digital, aman.
- HTTP polos tanpa TLS: sha256 di respons yang sama tidak melindungi dari penyerang. Kalau server publik, pakai HTTPS atau tanda tangan firmware.
- Latensi ~110 ms per pesan di jalur SPI -> controller tidak berpengaruh ke opsi A, tapi penyebabnya belum ditelusuri.
- Offset delay server (+116700 ms / +313808 ms) kemungkinan tidak reset saat slave reboot. OTA membuat slave reboot, jadi masalah ini akan lebih sering muncul. Perbaiki di server: reset baseline per MAC kalau `ts` turun.
