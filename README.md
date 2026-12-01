# Simplo Bridge — Arduino IDE 2.3.9

Firmware ESP32-S3 dengan partisi **`ffat` (10 MiB FAT)** terpisah dari app.
Koneksi internet lewat **Ethernet W5500** (CS=10 MOSI=11 SCK=12 MISO=13 RST=21 INT=47).
WiFi dimatikan total saat boot — radio 2.4 GHz dipakai penuh untuk BLE.
Ganti MQTT/IP **tanpa compile ulang** — upload `data/config.json` saja.

Layout partisi (`partitions.csv`):

| Partisi | Offset | Ukuran | Fungsi |
|---------|--------|--------|--------|
| `factory` | 0x10000 | ~6 MB | Firmware (sketch) |
| **`ffat`** | 0x600000 | 10 MB | Config + file data (`config.json`) |

---

## 1. Persiapan Arduino IDE

| Tools | Nilai |
|-------|-------|
| Board | ESP32S3 Dev Module |
| **Partition Scheme** | **Custom Partition Table CSV** |
| **Flash Size** | **16MB (16M)** |
| USB CDC On Boot | Enabled |
| PSRAM | OPI PSRAM (WROOM-1U N16R8) |

Library: **Ethernet** (Arduino), PubSubClient, **NimBLE-Arduino 2.x** (Library Manager latest), ArduinoJson v7.

> **Penting:** Arduino Library Manager sekarang menginstal NimBLE-Arduino **2.x** (bukan 1.4.x).
> Firmware sudah di-update untuk kompatibel 1.4.x dan 2.x. Kalau compile gagal, pastikan
> sketch folder berisi semua file `.cpp`/`.h` (bukan hanya `.ino`).

### Plugin upload config (FFat — wajib)

Partisi Anda pakai **`data,fat`** (bukan LittleFS). Install:

1. Download `.vsix` dari [arduino-ffat-upload](https://github.com/r-iki/arduino-ffat-upload/releases)
2. Salin ke `C:\Users\<user>\.arduinoIDE\plugins\` (Windows) atau `~/.arduinoIDE/plugins/`
3. Restart Arduino IDE 2.3.9

> Jangan pakai **arduino-littlefs-upload** — itu untuk partisi spiffs/littlefs, tidak cocok dengan `ffat`.

---

## 2. Upload firmware (sekali / saat kode berubah)

1. Buka `bridge IDE.ino`
2. **Tools → Partition Scheme → Custom Partition Table CSV**
3. **Tools → Flash Size → 16MB (16M)**
4. Pertama kali ganti partisi: **Tools → Erase All Flash Before Sketch Upload → Enabled** (sekali saja)
5. **Sketch → Upload**

---

## 3. Upload config (TANPA compile ulang)

1. Edit **`data/config.json`**
2. **Tutup Serial Monitor**
3. **Tools → Port** → COM port ESP32
4. **Ctrl + Shift + P** → pilih **`Upload FFAT to ESP32`**

(Bukan menu Tools — Arduino IDE 2.x memakai **Command Palette**.)

Setelah sukses, reset ESP32. Serial log:

```
[config] loaded /ffat/config.json — gw=... mqtt=...
```

---

## 4. Format `data/config.json`

```json
{
  "mqtt_host": "31.97.221.170",
  "mqtt_port": 8883,
  "mqtt_user": "luckey-server",
  "mqtt_pass": "...",
  "gateway_id": "kost-cemara-lt1",
  "topic_prefix": "luckey",
  "eth_ip": "dhcp",
  "eth_gateway": "",
  "eth_netmask": "255.255.255.0",
  "eth_dns": ""
}
```

`eth_ip`: `"dhcp"` (atau kosong / `"0.0.0.0"`) = IP dari router. Isi `"192.168.x.x"` untuk IP statis,
lalu isi juga `eth_gateway` (default `x.x.x.1`), `eth_netmask`, `eth_dns` (default = gateway).

Template: `data/config.example.json`

---

## 5. Troubleshooting

| Gejala | Solusi |
|--------|--------|
| `Compilation error: exit status 1` (tanpa detail) | Scroll **Output panel** ke atas — cari baris merah `error:`. Penyebab umum: (1) library belum terinstal, (2) NimBLE 2.x API mismatch — pull firmware terbaru, (3) board/flash/partition salah, (4) **nama folder sketch ada spasi** (`bridge IDE`) — rename jadi `SimploBridge` lalu buka ulang `.ino` |
| `'NimBLEAdvertisedDeviceCallbacks' was not declared` | Update firmware ke versi terbaru (sudah support NimBLE 2.x) atau downgrade library ke NimBLE-Arduino 1.4.3 |
| `'setAdvertisedDeviceCallbacks' was not declared` | Sama — firmware lama + NimBLE 2.x |
| `config.h: No such file` | Salin `config.example.h` → `config.h` |
| Tidak ada "Upload FFAT to ESP32" | Install plugin arduino-ffat-upload, restart IDE |
| Upload gagal port busy | Tutup Serial Monitor |
| `[config] FFat mount FAILED` | Upload FFAT dulu; cek Partition Scheme = Custom |
| Config tidak berubah | Reset ESP32; pastikan log `loaded /ffat/config.json` |
| Label partisi salah | `partitions.csv` kolom Name harus **`ffat`** (sesuai `config.h`) |

Dokumentasi server: [`docs/ESP32_FIRMWARE.md`](../../docs/ESP32_FIRMWARE.md)
