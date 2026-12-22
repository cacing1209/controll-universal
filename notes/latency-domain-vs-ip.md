# Latency: domain vs IP langsung

Tanggal ukur: 2026-12-22. Endpoint: `/api/controller/message` (balas 405 untuk GET di kedua target, artinya sama-sama terjangkau).

- IP: `http://93.144.178.124:8888/api/controller/message`
- Domain: `https://controller.lisokomkedunglo.fyi/api/controller/message`

## Hasil (curl, 3x tiap target)

| | IP langsung | Domain |
|---|---|---|
| DNS | 0.04 ms | 8–35 ms |
| TCP connect | ~1.2 ms | 27–54 ms |
| TLS selesai (kumulatif) | tidak ada (HTTP) | 65–93 ms |
| TTFB | ~4 ms | 128–218 ms |
| IP tujuan | 93.144.178.124 | 172.67.139.71 (Cloudflare) |

## Penyebab

1. Domain lewat Cloudflare (`172.67.x.x`, `104.21.x.x`). Request ke edge dulu, lalu diteruskan ke origin: hop tambahan.
2. Origin ada di jaringan lokal (gateway `93.144.178.1`, satu subnet dengan `93.144.178.124`), jadi connect ke IP cuma ~1.2 ms. Lewat domain request keluar ke edge lalu balik lagi.
3. HTTPS vs HTTP: handshake TLS menambah sekitar 40 ms.
4. `ttfb - tls` sekitar 60–140 ms = waktu Cloudflare menjangkau origin + overhead proses.

DNS bukan penyebab utama (8–35 ms).

## Cara mempercepat domain

- Keep-alive / connection reuse di client: DNS + TCP + TLS cukup sekali bayar.
- Set record ke "DNS only" (awan abu-abu) di Cloudflare: langsung ke origin, tapi IP origin terekspos dan TLS harus dipasang di origin.
- Klien satu jaringan dengan server: pakai IP/hostname lokal.
- Matikan fitur Cloudflare yang tidak perlu untuk path `/api` (Rocket Loader, WAF rules berat).

## Catatan keamanan

IP langsung = HTTP tanpa enkripsi. Jangan dipakai lewat internet publik untuk data sensitif.

## Command ukur

```bash
curl -o /dev/null -s -w "dns:%{time_namelookup} connect:%{time_connect} tls:%{time_appconnect} ttfb:%{time_starttransfer} total:%{time_total} ip:%{remote_ip}\n" <URL>
```
