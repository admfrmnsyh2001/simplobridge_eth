// BLE Bridge — kind3r noble WebSocket protocol over MQTT.
//
// Receives JSON commands (from MQTT cmd topic), executes BLE operations
// via NimBLE, publishes JSON events back (via MQTT evt topic).
//
// Protocol reference:
//   - kind3r/esp32-ble-gateway README
//   - ttlock-sdk-js/dist/scanner/noble/NobleWebsocketBinding.js
//   - abandonware/noble/lib/websocket/bindings.js
//
// SCOPE:
// This Phase 1 firmware implements the SUBSET of noble protocol needed
// by ttlock-sdk-js. Specifically:
//
//   IMPLEMENTED:
//     startScanning, stopScanning
//     connect, disconnect
//     discoverServices, discoverCharacteristics
//     read, write, notify
//
//   STUBBED (return nothing — TTLock SDK doesn't use these):
//     discoverIncludedServices, discoverDescriptors
//     readValue / writeValue (descriptor I/O)
//     broadcast, readHandle / writeHandle, updateRssi
//
// All BLE operations are wrapped in callbacks; we publish events
// asynchronously when NimBLE callbacks fire.

#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include <map>
#include <memory>
#include "mqtt_link.h"

class BleBridge {
public:
  // Initialize NimBLE stack. Call once from setup().
  void begin(MqttLink* mqtt);

  // Pump async work in main loop (NimBLE callbacks are mostly internal
  // already, but we use this for periodic state pubs).
  void loop();

  // true selama connect BLE sudah dijadwalkan dan belum dijalankan.
  bool hasPendingConnect() const { return _pendingConnect.active; }

  // true bila ada connect/scan/peripheral aktif (dipakai watchdog heap).
  bool isBusy() const;

  // Entry point: receive a parsed kind3r command from MQTT layer.
  // session_id, ts metadata are inside `cmd`.
  void onCommand(JsonDocument& cmd);

  // Manually emit initial stateChange poweredOn event (called after MQTT
  // is connected so server SDK knows we're ready).
  void announceReady();

  // ---------- internal types ----------
  struct PeripheralCtx {
    String peripheralUuid;        // lowercase no-separator MAC
    String address;               // colon-separated form
    int    addressType = BLE_ADDR_RANDOM;
    uint32_t lastDiscoverMs = 0;  // millis() saat terakhir kelihatan di scan
    uint32_t lastDiscoverPubMs = 0; // millis() publish discover terakhir (throttle)
    int    lastRssi = -127;
    NimBLEClient* client = nullptr;
    bool   connected = false;
    bool   connecting = false;
    // Jangan deleteClient() dari NimBLE GAP callback — causes StoreProhibited
    // panic di handleGapEvent. Tandai di sini, loop() yang cleanup.
    bool   pendingClientDelete = false;
    // Cache of discovered services to look up characteristics later.
    // key = short UUID (e.g. "1910"); value = NimBLERemoteService*
    std::map<String, NimBLERemoteService*> services;
    // Cache of subscribed characteristic notify callbacks (only kept
    // here for symmetry — NimBLE manages internal storage).
    std::map<String, NimBLERemoteCharacteristic*> notifyChars;
    // Fast reconnect: setelah GATT 1910/fff2/fff4 pernah di-probe, simpan
    // hasil discover supaya unlock berikutnya skip GATT round-trip (~1s+).
    bool gattCached = false;
    std::vector<String> cachedServiceUuids;
    struct CachedChar {
      String uuid;
      bool canRead = false;
      bool canWrite = false;
      bool canWriteNoResponse = false;
      bool canNotify = false;
      bool canIndicate = false;
      bool canBroadcast = false;
    };
    std::map<String, std::vector<CachedChar>> cachedCharsByService;
  };

  // ---------- emit* dipanggil dari free function trampoline &
  // NimBLE callback shims di .cpp. Harus public supaya bisa diakses
  // tanpa friend declaration tambahan.
  // ----------
  void emitEvent(JsonDocument& evt);
  void emitDiscover(const NimBLEAdvertisedDevice* dev);
  void emitConnect(const String& peripheralUuid);
  // emitDisconnect sengaja BY-VALUE — lihat komentar di .cpp.
  // Caller dari NimBLE _ClientCallbacks::onDisconnect pass field
  // String yang akan di-destruct di dalam fungsi via deleteClient().
  void emitDisconnect(String peripheralUuid);
  void emitServicesDiscover(const String& peripheralUuid,
                            const std::vector<String>& services);
  void emitCharacteristicsDiscover(const String& peripheralUuid,
                                   const String& serviceUuid,
                                   JsonArray chars);
  void emitRead(const String& peripheralUuid,
                const String& serviceUuid,
                const String& characteristicUuid,
                const uint8_t* data, size_t len,
                bool isNotification);
  void emitWrite(const String& peripheralUuid,
                 const String& serviceUuid,
                 const String& characteristicUuid);
  void emitNotify(const String& peripheralUuid,
                  const String& serviceUuid,
                  const String& characteristicUuid,
                  bool state);

private:
  // ---------- state ----------
  MqttLink* _mqtt = nullptr;
  NimBLEScan* _scanner = nullptr;
  bool _scanning = false;
  std::map<String, std::shared_ptr<PeripheralCtx>> _peripherals;

  // Session tracking — kind3r protocol via MQTT butuh session_id agar
  // server bridge bisa route reply ke WebSocket session yang benar.
  // ESP32 simpan session_id terakhir yang diterima, lalu inject ke
  // SEMUA events berikut (termasuk async scan discover & notify).
  // Untuk Phase 1 single-session OK (1 SDK instance per gateway).
  String _lastSessionId;

  // Connect di-defer ke loop() — jangan jalankan NimBLE GAP connect dari
  // MQTT PubSubClient callback (teramati instant-fail di beberapa ESP32).
  struct PendingConnect {
    bool active = false;
    String puuid;
    int8_t cmdAddressType = -1; // -1 = pakai cache ctx / default public
    bool freshPairing = false;  // pairing: connect dulu, wake-scan hanya jika gagal
  };
  PendingConnect _pendingConnect;

  void processPendingConnect();
  void executeConnect(const String& puuid, int8_t cmdAddressType, bool freshPairing);
  void stopScannerAndSettle();
  // Active scan sampai MAC terlihat atau waktu habis. true = iklan tertangkap.
  bool blockingWakeScan(uint8_t seconds, const String& puuid);

  // Servis socket MQTT di sela-sela fase BLE yang memblokir, supaya PINGRESP
  // terbaca dan PubSubClient tidak memutus koneksinya sendiri.
  void pumpMqtt();

  // ---------- command handlers ----------
  void handleStartScanning(JsonDocument& cmd);
  void handleStopScanning(JsonDocument& cmd);
  void handleBleReset(JsonDocument& cmd);
  void handleConnect(JsonDocument& cmd);
  void handleDisconnect(JsonDocument& cmd);
  void handleDiscoverServices(JsonDocument& cmd);
  void handleDiscoverCharacteristics(JsonDocument& cmd);
  void handleRead(JsonDocument& cmd);
  void handleWrite(JsonDocument& cmd);
  void handleNotify(JsonDocument& cmd);

  // ---------- helpers ----------
  std::shared_ptr<PeripheralCtx> ensureCtx(const String& peripheralUuid);
  bool ensureNimBLEClient(PeripheralCtx& ctx, const String& puuid);
  bool tryGapConnect(PeripheralCtx& ctx, const String& puuid);
};
