// Simplo Bridge — Luckey ESP32-S3 TTLock BLE Gateway (W5500 Ethernet)
// Versi Arduino IDE 2.3.9 + partisi config terpisah (FFat)
//
// MQTT lewat kabel LAN (W5500). WiFi dimatikan total, radio 2.4 GHz
// dipakai penuh untuk BLE ke lock.
// W5500: Ethernet.h, CS=10 MOSI=11 SCK=12 MISO=13 RST=21 INT=47
//
// SETUP FIRMWARE (sekali / saat kode berubah):
//   1. Board: ESP32S3 Dev Module (ESP32 by Espressif v3.x)
//   2. Library: Ethernet, PubSubClient, NimBLE-Arduino, ArduinoJson v7
//   3. Tools → Partition Scheme → Custom Partition Table CSV
//   4. Tools → Flash Size → 16MB (16M)
//   5. Sketch → Upload
//
// SETUP CONFIG (tanpa compile ulang):
//   1. Edit data/config.json (MQTT, gateway_id, eth_ip, eth_gateway)
//   2. Tutup Serial Monitor
//   3. Ctrl+Shift+P → "Upload FFAT to ESP32"
//      (butuh plugin arduino-ffat-upload — lihat README.md)
//
// Spec: docs/ESP32_FIRMWARE.md

#include <WiFi.h>
#include <esp_wifi.h>
#include <ArduinoJson.h>
#include "config.h"
#include "config_store.h"
#include "mqtt_link.h"
#include "ble_bridge.h"

// Penanda versi firmware — bump tiap ada perubahan supaya mudah verifikasi
// build mana yang ter-flash (independen dari __TIME__ yang bisa ke-cache).
#define FW_VERSION "v19-psram-heap"

static void disableWifiRadio() {
  WiFi.persistent(false);
  WiFi.softAPdisconnect(true);
  WiFi.disconnect(true, true);
  WiFi.mode(WIFI_OFF);
  esp_wifi_stop();
  esp_wifi_deinit();
  Serial.println("[wifi] OFF — tidak ada AP/STA, radio 2.4 hanya BLE");
}

MqttLink mqtt;
BleBridge bridge;

unsigned long lastHealthAt = 0;
bool announcedReadyOnce = false;

// Auto-restart tiap 24 jam (dihitung manual dari millis(), tanpa NTP).
// millis() mulai 0 saat boot, jadi cukup bandingkan dengan 24 jam.
static const unsigned long AUTO_RESTART_INTERVAL_MS = 24UL * 60UL * 60UL * 1000UL;

// Watchdog sisa heap internal (ESP.getFreeHeap()).
// - Di bawah 20 KB terus-menerus 30 dtk dan BLE tidak sibuk  -> restart.
// - Di bawah 20 KB dan BLE sibuk terus > 60 dtk              -> restart paksa.
static const uint32_t        LOW_HEAP_BYTES     = 20 * 1024;
static const unsigned long   LOW_HEAP_HOLD_MS   = 30UL * 1000UL;
static const unsigned long   LOW_HEAP_BUSY_MS   = 60UL * 1000UL;
static bool          lowHeapActive   = false;  // heap sedang di bawah batas
static unsigned long lowHeapSinceMs  = 0;
static bool          lowBusyActive   = false;  // heap rendah DAN BLE sibuk
static unsigned long lowBusySinceMs  = 0;

static void restartLowHeap(const char* reason) {
  Serial.printf("[restart] sisa heap %u byte (< %u) — %s\n",
                (unsigned)ESP.getFreeHeap(), (unsigned)LOW_HEAP_BYTES, reason);
  Serial.flush();
  delay(200);
  ESP.restart();
}

static void checkLowHeapWatchdog() {
  const unsigned long now = millis();
  if (ESP.getFreeHeap() >= LOW_HEAP_BYTES) {
    lowHeapActive = false;
    lowBusyActive = false;
    return;
  }
  if (!lowHeapActive) {
    lowHeapActive = true;
    lowHeapSinceMs = now;
  }
  const bool busy = bridge.isBusy();
  if (busy) {
    if (!lowBusyActive) {
      lowBusyActive = true;
      lowBusySinceMs = now;
    }
    if (now - lowBusySinceMs >= LOW_HEAP_BUSY_MS) {
      restartLowHeap("BLE sibuk > 60 dtk, restart paksa");
    }
  } else {
    lowBusyActive = false;
    if (now - lowHeapSinceMs >= LOW_HEAP_HOLD_MS) {
      restartLowHeap("heap rendah > 30 dtk, BLE tidak sibuk");
    }
  }
}

void publishHealth() {
  if (!mqtt.isConnected()) return;
  JsonDocument doc;
  doc["at"] = millis();
  doc["uptime_s"] = mqtt.uptimeMs() / 1000;
  doc["free_heap"] = ESP.getFreeHeap();
  doc["min_free_heap"] = ESP.getMinFreeHeap();
  doc["link"] = "ethernet";
  doc["eth_connected"] = mqtt.ethConnected();
  doc["eth_ip"] = mqtt.ethIp();
  doc["eth_link_drops"] = mqtt.ethLinkDrops();
  doc["eth_dhcp_fails"] = mqtt.ethDhcpFails();
  doc["eth_chip_reinits"] = mqtt.ethChipReinits();
  doc["mqtt_state"] = "connected";
  doc["config_source"] = ConfigStore::loadedFromFile() ? "ffat" : "defaults";
  doc["firmware_build"] = String(__DATE__) + " " + String(__TIME__);
  doc["fw_version"] = FW_VERSION;
  mqtt.publish(mqtt.topicHealth(), doc, /*retain=*/false, /*qos=*/0);
}

void setup() {
  Serial.begin(115200);
  delay(500);
  disableWifiRadio();
  Serial.println();
  Serial.println("==============================================");
  Serial.println(" Simplo Bridge — Ethernet + BLE (tanpa WiFi/AP)");
  ConfigStore::begin();
  const RuntimeConfig& cfg = ConfigStore::get();
  Serial.printf( " Gateway ID: %s\n", cfg.gatewayId.c_str());
  Serial.printf( " Topic prefix: %s\n", cfg.topicPrefix.c_str());
  Serial.printf( " MQTT host: %s:%u\n", cfg.mqttHost.c_str(), (unsigned)cfg.mqttPort);
  if (cfg.useStaticIp) {
    Serial.printf( " ETH IP: static %s gw=%s mask=%s\n",
                   cfg.ethIp.c_str(), cfg.ethGateway.c_str(), cfg.ethNetmask.c_str());
  } else {
    Serial.println( " ETH IP: DHCP");
  }
  Serial.printf( " Config: %s\n",
                 ConfigStore::loadedFromFile() ? "FFat /ffat/config.json"
                                               : "fallback config.h defaults");
  Serial.printf( " ETH pins: CS=%d MOSI=%d SCK=%d MISO=%d RST=%d INT=%d\n",
                 LUCKEY_ETH_CS, LUCKEY_ETH_MOSI, LUCKEY_ETH_SCK, LUCKEY_ETH_MISO,
                 LUCKEY_ETH_RST, LUCKEY_ETH_IRQ);
  Serial.printf( " Build: %s %s\n", __DATE__, __TIME__);
  Serial.printf( " FW Version: %s\n", FW_VERSION);
  Serial.printf( " Free heap: %u  Free PSRAM: %u\n",
                 (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram());
  Serial.println("==============================================");

  mqtt.begin();
  bridge.begin(&mqtt);

  mqtt.onCommand([](const String& topic, JsonDocument& cmd) {
    (void)topic;
    bridge.onCommand(cmd);
  });
}

void loop() {
  // Connect/keepalive MQTT jalan di task sendiri.
  // Perintah BLE dijalankan berurutan di sini, tanpa delay antar perintah.
  // connect diselesaikan dulu sebelum discover/write diambil dari antrean,
  // supaya server tidak mengulang perintah yang sama.
  for (int n = 0; n < 16 && mqtt.dispatchCommands(); n++) {
    if (bridge.hasPendingConnect()) bridge.loop();
  }
  bridge.loop();
  checkLowHeapWatchdog();

  if (!mqtt.isConnected()) {
    announcedReadyOnce = false;
  } else if (!announcedReadyOnce) {
    bridge.announceReady();
    publishHealth();
    announcedReadyOnce = true;
  }

  if (millis() - lastHealthAt > HEALTH_PUBLISH_INTERVAL_MS) {
    lastHealthAt = millis();
    publishHealth();
  }

  // Auto-restart setiap 24 jam; tunggu dulu kalau ada proses connect BLE berjalan.
  if (millis() >= AUTO_RESTART_INTERVAL_MS && !bridge.hasPendingConnect()) {
    Serial.println("[restart] uptime 24 jam tercapai — restart otomatis");
    Serial.flush();
    delay(200);
    ESP.restart();
  }

  delay(5);
}
