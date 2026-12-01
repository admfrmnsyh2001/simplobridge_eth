# Rencana perbaikan heap ESP32

Pakai dokumen ini saat mengubah firmware bridge besok. Yang dikerjakan hanya masalah bridge kehabisan memori lalu mati. Masalah offline bareng (`mstay-2-01` dan `mstay-2-02` restart di detik yang sama, heap masih 100 KB) tidak disentuh di sini.

Sketch yang di-flash ke lapangan adalah yang versi `v18-cmd-fast` di laptop. Salinan di repo (`src/firmware/simplobridgelan` dan `src/firmware/simplobridge`) masih `v2-lan-static-ip`. Edit sketch yang benar-benar di-upload. Setelah itu samakan perubahan yang sama ke salinan repo.

Tools Arduino tetap: Board ESP32S3 Dev Module, Flash 16MB, Partition Scheme custom, **PSRAM = OPI PSRAM**.

---

## Masalah

`mstay-2-01` nyala dengan sisa heap 123 KB. Tiap 15 menit sisa itu turun 1–4 KB dan tidak balik. Setelah sekitar 19 jam tinggal 6 KB, bridge offline, dan baru hidup lagi setelah ESP restart (sisa heap kembali 123 KB).

## Penyebab

Setiap 15 menit server mengambil log kunci. Firmware menyimpan client Bluetooth dan data kunci supaya sambungan berikutnya lebih cepat, lalu tidak membuangnya.

Lihat `emitDisconnect()` di `ble_bridge.cpp`: client sengaja tidak dihapus. `purgeClientCtx()` baru dipanggil kalau koneksi gagal.

Satu putaran menyisakan kira-kira 1,5 KB di RAM internal. Puluhan putaran menumpuk sampai habis.

## Yang tidak diubah

- Jadwal ambil log 15 menit di server.
- Urutan kirim PIN, reconnect, dan cache kunci.
- Controller Bluetooth, enkripsi MQTT (port 8883), buffer MQTT 4 KB, dan driver Ethernet. Itu tetap di RAM internal.
- Jangan memotong PSRAM mentah (misalnya "hapus 2 MB paling lama"). Isinya campur. Yang boleh dibuang hanya data kunci yang firmware simpan sendiri, lewat `purgeClientCtx()`.

---

## Langkah 1 — Pindahkan host NimBLE ke PSRAM

File di laptop:

`C:\Users\anand\Documents\Arduino\libraries\NimBLE-Arduino\src\nimconfig.h`

Hilangkan komentar pada baris ini:

```c
#define MYNEWT_VAL_NIMBLE_MEM_ALLOC_MODE_EXTERNAL 1
```

Efeknya: client kunci dan tabel GATT yang sengaja disimpan pindah ke PSRAM 8 MB. Alur connect, putus, dan cache tetap.

Controller Bluetooth tidak ikut pindah. Itu normal.

Library ini dipakai semua sketch di laptop. Setelah diubah, sketch WiFi (`simplobridge`) juga ikut. Keduanya memang butuh perbaikan yang sama.

## Langkah 2 — Watchdog sisa heap

Taruh di `loop()` sketch, setelah `bridge.loop()`.

Aturan:

- Ukur `ESP.getFreeHeap()` (RAM internal, angka yang sama dengan log bridge).
- Kalau sisa di bawah **20 KB** terus-menerus selama **30 detik**, ESP boleh restart.
- Kalau sedang ada perintah Bluetooth, **jangan restart**. Tunggu perintah itu selesai.
- Anggap sedang sibuk bila `g_connectBusy`, sedang scan, atau ada peripheral `connecting` / `connected`.
- Client yang hanya disimpan (sudah `connected == false`) tidak menghitung sibuk.
- Kalau sibuk lebih dari **60 detik** sementara sisa heap tetap di bawah 20 KB, restart juga. Supaya perintah yang macet tidak menahan restart selamanya.
- Sebelum `ESP.restart()`, tulis satu baris ke Serial: sisa heap dan alasan restart.

Saat sehat, sisa heap ada di sekitar 100 KB. Batas 20 KB tidak kena traffic biasa.

PIN yang sedang dikirim dibiarkan selesai. Yang belum mulai gagal sekali, lalu dikirim lagi setelah bridge nyala (biasanya puluhan detik).

Naikkan `FW_VERSION` supaya kelihatan di log, misalnya `v19-psram-heap`.

## Langkah 3 — Batas simpanan kunci (kalau langkah 1 belum cukup)

Kerjakan hanya kalau setelah langkah 1 dan 2, log masih turun bertangga tiap 15 menit.

Itu sisa cache `String` di `_peripherals` (`cachedServiceUuids`, `cachedCharsByService`). Ukurannya kecil, jadi tidak ikut pindah hanya dengan define NimBLE.

Yang dilakukan:

- Tambah cap waktu terakhir pakai di `PeripheralCtx` (bisa pakai `lastDiscoverMs` yang sudah ada).
- Saat jumlah kunci yang disimpan melewati batas (mulai dari 8), panggil `purgeClientCtx()` untuk kunci yang paling lama tidak dipakai.
- Panggil dari `loop()` di task utama, bukan dari callback Bluetooth.
- Jangan panggil selagi `g_connectBusy` atau peripheral itu masih `connected`.

Ini membuang data kunci paling lama, bukan memotong 2 MB PSRAM.

---

## Cek setelah upload

1. Serial saat boot: `ESP.getFreePsram()` harus beberapa MB, bukan 0. Kalau 0, OPI PSRAM tidak benar-benar nyala meski menu sudah dipilih.
2. Log bridge menampilkan `fw_version` yang baru.
3. Biarkan jalan melewati minimal dua putaran log kunci (30 menit). Sisa heap internal tidak boleh turun 1–4 KB lalu diam di angka baru.
4. Kirim satu PIN saat sisa heap masih sekitar 100 KB. Harus sampai ke kunci.
5. Jangan uji watchdog dengan cara memaksa restart di tengah PIN tamu sungguhan.

## Selesai kalau

- Sisa heap setelah beberapa jam masih di kisaran yang sama dengan saat baru nyala (turun sedikit saat kirim PIN, lalu balik).
- Tidak ada lagi tangga turun tiap 15 menit sampai tinggal belasan KB.
