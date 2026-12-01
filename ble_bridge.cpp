#include "ble_bridge.h"
#include "config.h"
#include "util.h"
// NimBLECppVersion.h hanya ada di NimBLE-Arduino 2.x. Di 1.4.x header ini
// tidak ada → include-nya diguard supaya kompatibel kedua versi.
#if __has_include(<NimBLECppVersion.h>)
#include <NimBLECppVersion.h>
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

// Versi LAN: MQTT lewat W5500 (bukan Wi‑Fi), jadi radio 2.4 GHz hampir
// murni untuk BLE. Preference BT tetap di-set sebagai safety net kalau
// Wi‑Fi stack masih ada di background. Guarded — header bisa beda antar
// versi IDF/core.
#if __has_include("esp_coexist.h")
#include "esp_coexist.h"
#define LUCKEY_HAS_COEX 1
#elif __has_include("esp_coex.h")
#include "esp_coex.h"
#define LUCKEY_HAS_COEX 1
#endif

// Deteksi NimBLE 2.x. Di 1.4.x macro NIMBLE_CPP_VERSION_MAJOR tidak ada →
// LUCKEY_NIMBLE_V2 tidak terdefinisi → pakai code path 1.4.x (proven).
#if defined(NIMBLE_CPP_VERSION_MAJOR) && (NIMBLE_CPP_VERSION_MAJOR >= 2)
#define LUCKEY_NIMBLE_V2 1
#endif

#if defined(LUCKEY_BLE_DEBUG) || VERBOSE_LOG
#define BLE_DBG(...) Serial.printf(__VA_ARGS__)
#else
#define BLE_DBG(...) ((void)0)
#endif

// Forward singleton supaya NimBLE callbacks bisa hit BleBridge tanpa
// closure (NimBLE-Arduino tidak support C++ std::function dgn capture
// di scan/client callbacks).
static BleBridge* g_bridge = nullptr;

// Set saat ada connect di-queue / sedang berjalan. Mencegah server yang scan
// terus-menerus me-restart scan tepat sebelum/saat GAP connect → connect
// instant-fail (BLE_HS_EBUSY: tidak bisa connect saat scan aktif).
static volatile bool g_connectBusy = false;

// ============================================================
// NimBLE callback shims
// ============================================================

#if defined(LUCKEY_NIMBLE_V2)
class _ScanCallbacks : public NimBLEScanCallbacks {
public:
  void onResult(const NimBLEAdvertisedDevice* dev) override {
    if (!g_bridge || !dev) return;
    g_bridge->emitDiscover(dev);
  }
};
#else
class _ScanCallbacks : public NimBLEAdvertisedDeviceCallbacks {
public:
  void onResult(NimBLEAdvertisedDevice* dev) override {
    if (!g_bridge) return;
    g_bridge->emitDiscover(dev);
  }
};
#endif
static _ScanCallbacks g_scanCb;

class _ClientCallbacks : public NimBLEClientCallbacks {
public:
  // Set per-instance via setUserData to identify which peripheral.
  String peripheralUuid;

  void onConnect(NimBLEClient* c) override {
    if (g_bridge) g_bridge->emitConnect(peripheralUuid);
  }

#if defined(LUCKEY_NIMBLE_V2)
  void onDisconnect(NimBLEClient* c, int reason) override {
    Serial.printf("[ble] onDisconnect %s reason=%d\n",
                  peripheralUuid.c_str(), reason);
    (void)c;
    if (g_bridge) g_bridge->emitDisconnect(peripheralUuid);
  }
#else
  void onDisconnect(NimBLEClient* c) override {
    Serial.printf("[ble] onDisconnect %s (see NimBLE reason line above)\n",
                  peripheralUuid.c_str());
    (void)c;
    if (g_bridge) g_bridge->emitDisconnect(peripheralUuid);
  }
#endif
};

// Notify callback shim — emits 'read' event with isNotification=true
// (kind3r protocol convention).
struct NotifyClosure {
  String peripheralUuid;
  String serviceUuid;
  String characteristicUuid;
};
// We store NotifyClosure in a static map keyed by characteristic pointer
// since NimBLE notify callback doesn't accept user data.
static std::map<NimBLERemoteCharacteristic*, NotifyClosure> g_notifyCtx;

// NimBLE notify callbacks run on the host task — NOT safe to call
// WiFiClientSecure/MQTT publish from there (SSL -27648). Queue events
// and publish from BleBridge::loop() on the main task instead.
struct DeferredReadEvt {
  char peripheralUuid[20];
  char serviceUuid[12];
  char characteristicUuid[12];
  char dataHex[512];
};
static QueueHandle_t g_deferredReadQueue = nullptr;

static void clearNotifyCtxForPeripheral(const String& puuid) {
  for (auto it = g_notifyCtx.begin(); it != g_notifyCtx.end(); ) {
    if (it->second.peripheralUuid.equalsIgnoreCase(puuid)) {
      it = g_notifyCtx.erase(it);
    } else {
      ++it;
    }
  }
}

// Hapus NimBLEClient + cache GATT untuk satu peripheral. Dipanggil dari
// handleConnect / handleBleReset (main task) — BUKAN dari GAP callback.
static void purgeClientCtx(BleBridge::PeripheralCtx& ctx) {
  clearNotifyCtxForPeripheral(ctx.peripheralUuid);
  if (ctx.client) {
    if (ctx.client->isConnected()) {
      ctx.client->disconnect();
    }
    NimBLEClient* c = ctx.client;
    ctx.client = nullptr;
    NimBLEDevice::deleteClient(c);
    Serial.printf("[ble] purgeClient %s\n", ctx.peripheralUuid.c_str());
  }
  ctx.connected = false;
  ctx.connecting = false;
  ctx.pendingClientDelete = false;
  ctx.gattCached = false;
  ctx.cachedServiceUuids.clear();
  ctx.cachedCharsByService.clear();
  ctx.services.clear();
  ctx.notifyChars.clear();
}

static void notifyTrampoline(NimBLERemoteCharacteristic* chr,
                              uint8_t* data, size_t len, bool isNotify) {
  if (!g_bridge) return;
  auto it = g_notifyCtx.find(chr);
  if (it == g_notifyCtx.end()) {
    BLE_DBG("[ble] notifyTrampoline — unknown char ptr %p len=%u (ctx miss)\n",
            (void*)chr, (unsigned)len);
    return;
  }
  const auto& ctx = it->second;
  String hex = util::hexEncode(data, len);
  BLE_DBG("[ble] NOTIFY %s/%s/%s len=%u hex=%s\n",
          ctx.peripheralUuid.c_str(), ctx.serviceUuid.c_str(),
          ctx.characteristicUuid.c_str(), (unsigned)len, hex.c_str());
  if (!g_deferredReadQueue) {
    Serial.println("[ble] NOTIFY dropped — deferred queue not ready");
    return;
  }
  DeferredReadEvt ev = {};
  ctx.peripheralUuid.toCharArray(ev.peripheralUuid, sizeof(ev.peripheralUuid));
  ctx.serviceUuid.toCharArray(ev.serviceUuid, sizeof(ev.serviceUuid));
  ctx.characteristicUuid.toCharArray(ev.characteristicUuid, sizeof(ev.characteristicUuid));
  hex.toCharArray(ev.dataHex, sizeof(ev.dataHex));
  if (xQueueSend(g_deferredReadQueue, &ev, 0) != pdTRUE) {
    Serial.println("[ble] NOTIFY dropped — deferred queue full");
  }
}

// ============================================================
// BleBridge implementation
// ============================================================

void BleBridge::begin(MqttLink* mqtt) {
  _mqtt = mqtt;
  g_bridge = this;
  if (!g_deferredReadQueue) {
    g_deferredReadQueue = xQueueCreate(16, sizeof(DeferredReadEvt));
    if (!g_deferredReadQueue) {
      Serial.println("[ble] FATAL: failed to create deferred read queue");
    }
  }

  NimBLEDevice::init("LuckeyGW");
#if defined(LUCKEY_NIMBLE_V2)
  NimBLEDevice::setPower(9); // +9 dBm (was ESP_PWR_LVL_P9 on NimBLE 1.4.x)
#else
  NimBLEDevice::setPower(BLE_TX_POWER);
#endif
  NimBLEDevice::setSecurityAuth(false, false, false); // TTLock pakai app-level auth, BLE-level pairing tidak perlu

  // Prioritaskan BLE di radio bersama (coexistence) — fix utama untuk gejala
  // "scan jalan tapi connect gagal" setelah router ganti channel 2.4GHz.
#if defined(LUCKEY_HAS_COEX)
  esp_err_t coexErr = esp_coex_preference_set(ESP_COEX_PREFER_BT);
  Serial.printf("[ble] coexistence preference = BT (rc=%d)\n", (int)coexErr);
#else
  Serial.println("[ble] coexistence API tidak tersedia di core ini (skip)");
#endif

  _scanner = NimBLEDevice::getScan();
#if defined(LUCKEY_NIMBLE_V2)
  _scanner->setScanCallbacks(&g_scanCb, /*wantDuplicates=*/true);
#else
  _scanner->setAdvertisedDeviceCallbacks(&g_scanCb, /*wantDuplicates=*/true);
#endif
  _scanner->setInterval(BLE_SCAN_INTERVAL_MS);
  _scanner->setWindow(BLE_SCAN_WINDOW_MS);
  _scanner->setActiveScan(true);

#if defined(LUCKEY_NIMBLE_V2)
  Serial.println("[ble] NimBLE-Arduino 2.x compiled (PERINGATAN: connect berbeda dari 1.4.x)");
#else
  Serial.println("[ble] NimBLE-Arduino 1.4.x compiled (versi proven/tarball)");
#endif
  Serial.printf("[ble] NimBLE initialized — addr=%s\n",
                NimBLEDevice::getAddress().toString().c_str());
}

void BleBridge::loop() {
  // Publish deferred BLE notifications from main task (MQTT/SSL is not
  // safe inside NimBLE notify callbacks).
  if (g_deferredReadQueue) {
    DeferredReadEvt ev;
    while (xQueueReceive(g_deferredReadQueue, &ev, 0) == pdTRUE) {
      JsonDocument evt;
      evt["type"] = "read";
      evt["peripheralUuid"] = ev.peripheralUuid;
      evt["serviceUuid"] = ev.serviceUuid;
      evt["characteristicUuid"] = ev.characteristicUuid;
      evt["data"] = ev.dataHex;
      evt["isNotification"] = true;
      emitEvent(evt);
    }
  }

  // Deferred NimBLE client cleanup — MUST NOT call deleteClient() from
  // _ClientCallbacks::onDisconnect (runs inside handleGapEvent → panic).
  for (auto& kv : _peripherals) {
    auto& ctx = kv.second;
    if (ctx->pendingClientDelete && ctx->client) {
      ctx->pendingClientDelete = false;
      ctx->gattCached = false;
      ctx->cachedServiceUuids.clear();
      ctx->cachedCharsByService.clear();
      NimBLEClient* c = ctx->client;
      ctx->client = nullptr;
      NimBLEDevice::deleteClient(c);
      Serial.printf("[ble] deferred deleteClient %s\n", kv.first.c_str());
    }
  }

  // Batas simpanan kunci: kalau client/cache GATT yang disimpan melewati
  // MAX_CACHED_LOCKS, buang yang paling lama tidak terlihat (satu per loop).
  // Hanya di task utama, dan tidak selagi ada connect berjalan / peripheral aktif.
  if (!g_connectBusy && !_pendingConnect.active) {
    static const size_t MAX_CACHED_LOCKS = 8;
    size_t cachedCount = 0;
    bool anyActive = false;
    std::shared_ptr<PeripheralCtx> oldest;
    uint32_t oldestAge = 0;
    const uint32_t nowMs = millis();
    for (auto& kv : _peripherals) {
      auto& c = kv.second;
      if (!c) continue;
      if (c->connected || c->connecting) { anyActive = true; continue; }
      if (!c->client && !c->gattCached) continue;
      cachedCount++;
      const uint32_t age = nowMs - c->lastDiscoverMs;
      if (!oldest || age > oldestAge) {
        oldest = c;
        oldestAge = age;
      }
    }
    if (!anyActive && oldest && cachedCount > MAX_CACHED_LOCKS) {
      Serial.printf("[ble] cache kunci %u > %u — purge terlama %s\n",
                    (unsigned)cachedCount, (unsigned)MAX_CACHED_LOCKS,
                    oldest->peripheralUuid.c_str());
      purgeClientCtx(*oldest);
    }
  }

  if (_pendingConnect.active) {
    processPendingConnect();
  }
}

// Dipakai watchdog heap di .ino: true bila ada pekerjaan BLE yang tidak boleh diputus.
// Client yang hanya disimpan (connected == false) tidak dihitung sibuk.
bool BleBridge::isBusy() const {
  if (g_connectBusy || _pendingConnect.active || _scanning) return true;
  for (const auto& kv : _peripherals) {
    if (kv.second && (kv.second->connecting || kv.second->connected)) return true;
  }
  return false;
}

void BleBridge::announceReady() {
  JsonDocument evt;
  evt["type"] = "stateChange";
  evt["state"] = "poweredOn";
  emitEvent(evt);
  Serial.println("[ble] announceReady() → stateChange=poweredOn");
}

void BleBridge::onCommand(JsonDocument& cmd) {
  const char* action = cmd["action"] | "";
  const char* sessionId = cmd["session_id"] | "";
  if (strlen(action) == 0) {
    Serial.println("[ble] cmd without action — dropped");
    return;
  }
  // Track session_id for routing reply events back via MQTT bridge.
  if (strlen(sessionId) > 0) {
    _lastSessionId = String(sessionId);
  }
#if VERBOSE_LOG
  Serial.printf("[ble] cmd action=%s session=%s\n", action,
                _lastSessionId.length() ? _lastSessionId.c_str() : "(none)");
#endif

  if      (!strcmp(action, "startScanning"))           handleStartScanning(cmd);
  else if (!strcmp(action, "stopScanning"))            handleStopScanning(cmd);
  else if (!strcmp(action, "connect"))                 handleConnect(cmd);
  else if (!strcmp(action, "disconnect"))              handleDisconnect(cmd);
  else if (!strcmp(action, "discoverServices"))        handleDiscoverServices(cmd);
  else if (!strcmp(action, "discoverCharacteristics")) handleDiscoverCharacteristics(cmd);
  else if (!strcmp(action, "read"))                    handleRead(cmd);
  else if (!strcmp(action, "write"))                   handleWrite(cmd);
  else if (!strcmp(action, "notify"))                  handleNotify(cmd);
  else if (!strcmp(action, "bleReset"))                  handleBleReset(cmd);
  else if (!strcmp(action, "reboot")) {
    Serial.println("[ble] reboot command diterima — restart ESP32 dalam 200ms");
    delay(200);
    ESP.restart();
  }
  else if (!strcmp(action, "discoverIncludedServices") ||
           !strcmp(action, "discoverDescriptors") ||
           !strcmp(action, "readValue") ||
           !strcmp(action, "writeValue") ||
           !strcmp(action, "broadcast") ||
           !strcmp(action, "readHandle") ||
           !strcmp(action, "writeHandle") ||
           !strcmp(action, "updateRssi")) {
    Serial.printf("[ble] action '%s' STUBBED (not needed for TTLock)\n", action);
  } else {
    Serial.printf("[ble] UNKNOWN action: %s\n", action);
  }
}

// ============================================================
// Command handlers
// ============================================================

void BleBridge::handleStartScanning(JsonDocument& cmd) {
  // We start a continuous (duration=0) scan. Stop later via stopScanning.
  // TTLock SDK passes serviceUuids = ["1910"] sometimes — but kind3r
  // protocol is "scan all, emit all, server filters". We do the same.
  if (g_connectBusy) {
    Serial.println("[ble] startScanning ditunda — connect sedang berjalan");
    return;
  }
  if (_scanning) return;
  // continuous = 0 second duration
#if defined(LUCKEY_NIMBLE_V2)
  bool ok = _scanner->start(0, /*isContinue=*/false, /*restart=*/false);
#else
  bool ok = _scanner->start(0, nullptr, /*continueprevious=*/false);
#endif
  _scanning = ok;
  Serial.printf("[ble] startScanning → %s\n", ok ? "OK" : "FAILED");
}

void BleBridge::handleStopScanning(JsonDocument& cmd) {
  if (!_scanning) return;
  _scanner->stop();
  _scanning = false;
  Serial.println("[ble] stopScanning");
}

void BleBridge::handleBleReset(JsonDocument& cmd) {
  (void)cmd;
  _pendingConnect.active = false;
  g_connectBusy = false;
  if (_scanning) {
    _scanner->stop();
    _scanning = false;
  }
  for (auto& kv : _peripherals) {
    purgeClientCtx(*kv.second);
  }
  _peripherals.clear();
  Serial.println("[ble] bleReset — all peripheral state cleared");
}

void BleBridge::handleConnect(JsonDocument& cmd) {
  const char* uuid = cmd["peripheralUuid"] | "";
  if (strlen(uuid) == 0) return;
  String puuid(uuid);
  puuid.toLowerCase();

  auto ctx = ensureCtx(puuid);
  if (ctx->connected || ctx->connecting) {
    Serial.printf("[ble] connect %s — already in progress\n", puuid.c_str());
    return;
  }

  _pendingConnect.puuid = puuid;
  const char* addrTypeStr = cmd["addressType"] | "";
  if (strlen(addrTypeStr) > 0) {
    _pendingConnect.cmdAddressType =
        (strcmp(addrTypeStr, "random") == 0) ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
  } else {
    _pendingConnect.cmdAddressType = -1;
  }
  _pendingConnect.freshPairing = cmd["freshPairing"] | false;
  _pendingConnect.active = true;
  g_connectBusy = true; // blok scan restart sampai executeConnect selesai
  Serial.printf("[ble] connect %s queued → loop() fresh=%d\n",
                puuid.c_str(), _pendingConnect.freshPairing ? 1 : 0);
}

void BleBridge::processPendingConnect() {
  if (!_pendingConnect.active) return;
  _pendingConnect.active = false;
  const String puuid = _pendingConnect.puuid;
  const int8_t cmdAddrType = _pendingConnect.cmdAddressType;
  const bool freshPairing = _pendingConnect.freshPairing;
  if (puuid.length() == 0) return;
  executeConnect(puuid, cmdAddrType, freshPairing);
}

void BleBridge::pumpMqtt() {
  // Keepalive dan reconnect MQTT ada di task terpisah. Loop utama yang
  // sedang connect BLE cukup yield supaya task itu sempat jalan.
  delay(1);
}

void BleBridge::stopScannerAndSettle() {
  if (_scanner) {
    _scanner->stop();
    _scanning = false;
    // ble_gap_disc_cancel() bersifat async — controller butuh waktu sampai
    // benar2 keluar dari mode scan. Connect terlalu cepat = BLE_HS_EBUSY
    // (gagal instan ~130ms tanpa onDisconnect). Tunggu sampai isScanning()
    // false, baru settle ekstra.
#if defined(LUCKEY_NIMBLE_V2)
    unsigned long deadline = millis() + 800;
    while (_scanner->isScanning() && millis() < deadline) {
      _scanner->stop();
      pumpMqtt();
      delay(20);
    }
#endif
  }
  delay(200);
}

bool BleBridge::blockingWakeScan(uint8_t seconds, const String& puuid) {
  if (!_scanner || seconds == 0 || puuid.length() == 0) return false;
  auto ctx = ensureCtx(puuid);
  const uint32_t seenBefore = ctx->lastDiscoverMs;
  Serial.printf("[ble] wake scan max %us %s\n", (unsigned)seconds, puuid.c_str());

  // Scan yang masih jalan (interval jarang) tidak memakai param baru.
  if (_scanner->isScanning()) {
    _scanner->stop();
    _scanning = false;
    delay(40);
  }
  // Duty hampir penuh supaya SCAN_REQ sering. TTLock deep-sleep baru
  // advertise setelah mendengar scan request, bukan saat di-connect.
  _scanner->setInterval(80);
  _scanner->setWindow(80);

  bool started = false;
#if defined(LUCKEY_NIMBLE_V2)
  started = _scanner->start((uint32_t)seconds * 1000, /*isContinue=*/false, /*restart=*/false);
#else
  started = _scanner->start(seconds, nullptr, /*continueprevious=*/false);
#endif
  _scanner->setInterval(BLE_SCAN_INTERVAL_MS);
  _scanner->setWindow(BLE_SCAN_WINDOW_MS);
  if (!started) {
    Serial.println("[ble] wake scan gagal start");
    return false;
  }
  _scanning = true;

  const unsigned long t0 = millis();
  const unsigned long deadline = t0 + (unsigned long)seconds * 1000;
  bool seen = false;
  while ((long)(deadline - millis()) > 0) {
    pumpMqtt();
    delay(40);
    if (ctx->lastDiscoverMs != 0 && ctx->lastDiscoverMs != seenBefore) {
      seen = true;
      Serial.printf("[ble] wake terlihat %s rssi=%d setelah %lums\n",
                    puuid.c_str(), ctx->lastRssi, (unsigned long)(millis() - t0));
      break;
    }
  }
  _scanner->stop();
  _scanning = false;
  if (!seen) Serial.printf("[ble] wake tidak melihat %s\n", puuid.c_str());
  return seen;
}

bool BleBridge::ensureNimBLEClient(PeripheralCtx& ctx, const String& puuid) {
  if (ctx.client) return true;
  NimBLEClient* client = NimBLEDevice::createClient();
  if (!client) {
    Serial.printf("[ble] createClient FAILED heap=%u\n", (unsigned)ESP.getFreeHeap());
    return false;
  }
  ctx.client = client;
  auto* cb = new _ClientCallbacks();
  cb->peripheralUuid = puuid;
  client->setClientCallbacks(cb, /*deleteCallbacks=*/true);
  client->setConnectionParams(24, 40, 0, 3200);
  // DEEP SLEEP: lock yang tidur tetap kirim advertisement berkala (tiap
  // beberapa detik). NimBLE connect() melakukan scan-internal lalu connect,
  // menunggu sampai timeout. Window HARUS cukup panjang untuk menangkap
  // advertisement berikutnya — ini yang bikin tarball firmware 100% sukses
  // membangunkan lock sleep. 8s terlalu pendek → sering miss → gagal.
  // 30s (default proven tarball) memberi cukup jendela.
  // PENTING: unit setConnectTimeout beda antar versi NimBLE!
  //   1.4.x → DETIK (uint8_t)   |   2.x → MILIDETIK (uint32_t)
#if defined(LUCKEY_NIMBLE_V2)
  client->setConnectTimeout(30000);
#else
  client->setConnectTimeout(30);
#endif
  return true;
}

bool BleBridge::tryGapConnect(PeripheralCtx& ctx, const String& puuid) {
  if (!ctx.client) return false;
  const bool deleteAttributes = false;
  // NimBLE 2.x: getClientListSize → getCreatedClientCount
  Serial.printf("[ble] GAP pre-state: scanning=%d clientList=%u\n",
                (int)(_scanner ? _scanner->isScanning() : -1),
#if defined(LUCKEY_NIMBLE_V2)
                (unsigned)NimBLEDevice::getCreatedClientCount());
#else
                (unsigned)NimBLEDevice::getClientListSize());
#endif
  uint32_t lastDt = 0;
  auto tryOnce = [&](uint8_t addrType) -> bool {
    NimBLEAddress addr = util::peripheralUuidToAddr(puuid, addrType);
    uint32_t t0 = millis();
    bool r = ctx.client->connect(addr, deleteAttributes);
    lastDt = millis() - t0;
    Serial.printf("[ble] connect → %s (type=%s) ret=%d connected=%d dt=%ums heap=%u\n",
                  addr.toString().c_str(),
                  addrType == BLE_ADDR_PUBLIC ? "public" : "random",
                  (int)r, (int)ctx.client->isConnected(),
                  (unsigned)lastDt, (unsigned)ESP.getFreeHeap());
    return r;
  };

  // Primary: 1 attempt dengan window 30s. Type address dari server (hasil
  // preflight scan) biasanya sudah benar → langsung sukses untuk lock awake
  // maupun deep-sleep (window 30s menangkap advertisement).
  if (tryOnce(ctx.addressType)) return true;

  // Alt type HANYA kalau primary gagal CEPAT (instant-fail, mis. EBUSY atau
  // tipe address salah yang ditolak controller). Kalau primary sudah pakai
  // window ~30s penuh tapi gagal, lock memang tidak advertising — coba tipe
  // lain pun sia-sia & malah lewat budget server (bikin attempt berikut
  // tertolak "already in progress"). Server retry + preflight yang menangani.
  if (lastDt < 6000) {
    uint8_t alt = (ctx.addressType == BLE_ADDR_PUBLIC) ? BLE_ADDR_RANDOM : BLE_ADDR_PUBLIC;
    Serial.printf("[ble] connect %s alt address type (primary fast-fail %ums)\n",
                  puuid.c_str(), (unsigned)lastDt);
    if (tryOnce(alt)) {
      ctx.addressType = alt;
      return true;
    }
  }
  return false;
}

void BleBridge::executeConnect(const String& puuid, int8_t cmdAddressType, bool freshPairing) {
  auto ctx = ensureCtx(puuid);
  if (ctx->connected || ctx->connecting) {
    Serial.printf("[ble] executeConnect %s — skip (busy)\n", puuid.c_str());
    g_connectBusy = false;
    return;
  }
  if (ctx->client && !ctx->connected) {
    purgeClientCtx(*ctx);
  }

  ctx->connecting = true;
  g_connectBusy = true;

  if (cmdAddressType >= 0) {
    ctx->addressType = (uint8_t)cmdAddressType;
  } else if (ctx->addressType == BLE_ADDR_RANDOM) {
    ctx->addressType = BLE_ADDR_PUBLIC;
  }

  const uint32_t discAge =
      (ctx->lastDiscoverMs > 0) ? (millis() - ctx->lastDiscoverMs) : 60000;
  Serial.printf("[ble] executeConnect %s fresh=%d discAge=%ums rssi=%d\n",
                puuid.c_str(), freshPairing ? 1 : 0, discAge, ctx->lastRssi);

  // ble_gap_connect tidak mengirim SCAN_REQ. Lock deep-sleep sering diam
  // sampai ada active scan, jadi connect bisa menunggu hampir 30 detik.
  // Kalau iklan baru saja tertangkap, lock sudah bangun — connect langsung.
  // Kalau tidak, active scan dulu dan berhenti begitu MAC-nya muncul.
  // Scan harus berhenti total sebelum connect, kalau tidak BLE_HS_EBUSY.
  if (ctx->lastDiscoverMs > 0 && discAge < BLE_WAKE_IF_UNSEEN_MS) {
    Serial.printf("[ble] baru terlihat %ums — connect langsung\n", discAge);
  } else {
    blockingWakeScan(BLE_WAKE_SCAN_MAX_S, puuid);
  }
  stopScannerAndSettle();
  bool ok = false;
  uint32_t p1Start = millis();
  pumpMqtt();
  if (ensureNimBLEClient(*ctx, puuid)) {
    ok = tryGapConnect(*ctx, puuid);
  }
  uint32_t p1Elapsed = millis() - p1Start;
  pumpMqtt();

  // Phase 2 hanya kalau phase-1 GAGAL CEPAT (instant-fail, mis. BLE_HS_EBUSY) —
  // bukan setelah window 30s penuh. Kalau window penuh sudah dipakai tapi gagal,
  // lock memang tidak advertising; phase-2 tak membantu & malah lewat budget
  // server (server retry + preflight scan yang menangani re-wake antar attempt).
  if (!ok && p1Elapsed < 6000) {
    Serial.printf("[ble] phase-2 wake+retry %s (p1Elapsed=%ums, gattCached=%d)\n",
                  puuid.c_str(), p1Elapsed, ctx->gattCached ? 1 : 0);
    purgeClientCtx(*ctx);
    blockingWakeScan(freshPairing ? 2 : 3, puuid);
    stopScannerAndSettle();
    if (ensureNimBLEClient(*ctx, puuid)) {
      ok = tryGapConnect(*ctx, puuid);
    }
    pumpMqtt();
  }

  ctx->connecting = false;
  g_connectBusy = false;
  if (!ok) {
    Serial.printf("[ble] connect %s FAILED (heap=%u)\n",
                  puuid.c_str(), (unsigned)ESP.getFreeHeap());
    purgeClientCtx(*ctx);
    emitDisconnect(puuid);
    return;
  }
  ctx->connected = true;
  emitConnect(puuid);
}

void BleBridge::handleDisconnect(JsonDocument& cmd) {
  const char* uuid = cmd["peripheralUuid"] | "";
  if (strlen(uuid) == 0) return;
  String puuid(uuid);
  puuid.toLowerCase();

  auto it = _peripherals.find(puuid);
  if (it == _peripherals.end() || !it->second->client) return;

  it->second->client->disconnect();
  // emitDisconnect akan fire dari _ClientCallbacks::onDisconnect.
}

void BleBridge::handleDiscoverServices(JsonDocument& cmd) {
  const char* uuid = cmd["peripheralUuid"] | "";
  if (strlen(uuid) == 0) return;
  String puuid(uuid);
  puuid.toLowerCase();

  auto it = _peripherals.find(puuid);
  if (it == _peripherals.end() || !it->second->client || !it->second->connected) {
    Serial.printf("[ble] discoverServices %s — not connected\n", puuid.c_str());
    return;
  }
  auto& ctx = *it->second;

  if (ctx.gattCached && !ctx.cachedServiceUuids.empty()) {
#if defined(LUCKEY_NIMBLE_V2)
    const std::vector<NimBLERemoteService*>& services = ctx.client->getServices(false);
    ctx.services.clear();
    for (auto* s : services) {
      String su = util::shortenUuid(String(s->getUUID().toString().c_str()));
      ctx.services[su] = s;
    }
#else
    std::vector<NimBLERemoteService*>* services = ctx.client->getServices(false);
    if (services) {
      ctx.services.clear();
      for (auto* s : *services) {
        String su = util::shortenUuid(String(s->getUUID().toString().c_str()));
        ctx.services[su] = s;
      }
    }
#endif
    Serial.printf("[ble] discoverServices %s — GATT cache hit (%u services)\n",
                  puuid.c_str(), (unsigned)ctx.cachedServiceUuids.size());
    emitServicesDiscover(puuid, ctx.cachedServiceUuids);
    return;
  }

#if defined(LUCKEY_NIMBLE_V2)
  const std::vector<NimBLERemoteService*>& servicesRef = ctx.client->getServices(false);
  const std::vector<NimBLERemoteService*>& services =
      servicesRef.empty() ? ctx.client->getServices(true) : servicesRef;
#else
  std::vector<NimBLERemoteService*>* services = ctx.client->getServices(false);
  if (!services || services->empty()) {
    services = ctx.client->getServices(true);
  }
#endif
  ctx.services.clear();
  ctx.cachedServiceUuids.clear();
  std::vector<String> uuids;
#if defined(LUCKEY_NIMBLE_V2)
  for (auto* s : services) {
    String su = util::shortenUuid(String(s->getUUID().toString().c_str()));
    ctx.services[su] = s;
    uuids.push_back(su);
  }
#else
  if (services) {
    for (auto* s : *services) {
      String su = util::shortenUuid(String(s->getUUID().toString().c_str()));
      ctx.services[su] = s;
      uuids.push_back(su);
    }
  }
#endif
  if (!uuids.empty()) {
    ctx.cachedServiceUuids = uuids;
  }
  Serial.printf("[ble] discoverServices %s → %u services\n", puuid.c_str(), (unsigned)uuids.size());
  emitServicesDiscover(puuid, uuids);
}

void BleBridge::handleDiscoverCharacteristics(JsonDocument& cmd) {
  const char* uuid = cmd["peripheralUuid"] | "";
  const char* svcUuid = cmd["serviceUuid"] | "";
  if (strlen(uuid) == 0 || strlen(svcUuid) == 0) return;
  String puuid(uuid);
  puuid.toLowerCase();
  // Normalize ke short form ("1910") — noble SDK kirim short UUID tapi
  // defensive kalau ada full base UUID di cmd.
  String svc = util::shortenUuid(String(svcUuid));

  auto it = _peripherals.find(puuid);
  if (it == _peripherals.end() || !it->second->client) {
    JsonDocument evt;
    evt["type"] = "characteristicsDiscover";
    evt["peripheralUuid"] = puuid;
    evt["serviceUuid"] = svc;
    evt["characteristics"].to<JsonArray>();
    Serial.printf("[ble] discoverCharacteristics %s/%s — no client, emit empty\n",
                  puuid.c_str(), svc.c_str());
    emitEvent(evt);
    return;
  }
  auto& ctx = *it->second;

  auto emitCachedChars = [&](const std::vector<PeripheralCtx::CachedChar>& cached) {
    JsonDocument evt;
    evt["type"] = "characteristicsDiscover";
    evt["peripheralUuid"] = puuid;
    evt["serviceUuid"] = svc;
    JsonArray arr = evt["characteristics"].to<JsonArray>();
    for (const auto& cc : cached) {
      JsonObject co = arr.add<JsonObject>();
      co["uuid"] = cc.uuid;
      JsonArray props = co["properties"].to<JsonArray>();
      if (cc.canRead) props.add("read");
      if (cc.canWrite) props.add("write");
      if (cc.canWriteNoResponse) props.add("writeWithoutResponse");
      if (cc.canNotify) props.add("notify");
      if (cc.canIndicate) props.add("indicate");
      if (cc.canBroadcast) props.add("broadcast");
    }
    Serial.printf("[ble] discoverCharacteristics %s/%s — GATT cache hit (%u chars)\n",
                  puuid.c_str(), svc.c_str(), (unsigned)arr.size());
    emitEvent(evt);
  };

  auto emitChars = [&](const std::vector<NimBLERemoteCharacteristic*>& chars) {
    JsonDocument evt;
    evt["type"] = "characteristicsDiscover";
    evt["peripheralUuid"] = puuid;
    evt["serviceUuid"] = svc;
    JsonArray arr = evt["characteristics"].to<JsonArray>();
    std::vector<PeripheralCtx::CachedChar> cached;
    for (auto* c : chars) {
      JsonObject co = arr.add<JsonObject>();
      String cu = util::shortenUuid(String(c->getUUID().toString().c_str()));
      co["uuid"] = cu;
      JsonArray props = co["properties"].to<JsonArray>();
      PeripheralCtx::CachedChar cc;
      cc.uuid = cu;
      if (c->canRead()) { props.add("read"); cc.canRead = true; }
      if (c->canWrite()) { props.add("write"); cc.canWrite = true; }
      if (c->canWriteNoResponse()) { props.add("writeWithoutResponse"); cc.canWriteNoResponse = true; }
      if (c->canNotify()) { props.add("notify"); cc.canNotify = true; }
      if (c->canIndicate()) { props.add("indicate"); cc.canIndicate = true; }
      if (c->canBroadcast()) { props.add("broadcast"); cc.canBroadcast = true; }
      cached.push_back(cc);
    }
    if (!cached.empty()) {
      ctx.cachedCharsByService[svc] = cached;
      if (svc == "1910") {
        bool hasFff2 = false, hasFff4 = false;
        for (const auto& cc : cached) {
          if (cc.uuid == "fff2") hasFff2 = true;
          if (cc.uuid == "fff4") hasFff4 = true;
        }
        if (hasFff2 && hasFff4) ctx.gattCached = true;
      }
    }
    Serial.printf("[ble] discoverCharacteristics %s/%s → %u chars (gattCached=%d)\n",
                  puuid.c_str(), svc.c_str(), (unsigned)arr.size(), ctx.gattCached ? 1 : 0);
    emitEvent(evt);
  };

  auto emitCharsPtr = [&](const std::vector<NimBLERemoteCharacteristic*>* chars) {
    if (!chars) {
      emitChars({});
      return;
    }
    emitChars(*chars);
  };

  auto cacheIt = ctx.cachedCharsByService.find(svc);
  if (ctx.gattCached && cacheIt != ctx.cachedCharsByService.end()) {
    emitCachedChars(cacheIt->second);
    return;
  }

  auto sIt = ctx.services.find(svc);
  if (sIt == ctx.services.end()) {
    Serial.printf("[ble] discoverCharacteristics %s/%s — service unknown, emit empty\n",
                  puuid.c_str(), svc.c_str());
    emitChars({});
    return;
  }

#if defined(LUCKEY_NIMBLE_V2)
  const std::vector<NimBLERemoteCharacteristic*>& charsRef =
      sIt->second->getCharacteristics(false);
  const std::vector<NimBLERemoteCharacteristic*>& chars =
      charsRef.empty() ? sIt->second->getCharacteristics(true) : charsRef;
  if (charsRef.empty() && !chars.empty()) {
    Serial.printf("[ble] discoverCharacteristics %s/%s — cache miss, probing GATT\n",
                  puuid.c_str(), svc.c_str());
  }
  emitChars(chars);
#else
  std::vector<NimBLERemoteCharacteristic*>* chars = sIt->second->getCharacteristics(false);
  if (!chars || chars->empty()) {
    Serial.printf("[ble] discoverCharacteristics %s/%s — cache miss, probing GATT\n",
                  puuid.c_str(), svc.c_str());
    chars = sIt->second->getCharacteristics(true);
  }
  emitCharsPtr(chars);
#endif
}

void BleBridge::handleRead(JsonDocument& cmd) {
  const char* uuid = cmd["peripheralUuid"] | "";
  const char* svcUuid = cmd["serviceUuid"] | "";
  const char* chrUuid = cmd["characteristicUuid"] | "";
  if (!*uuid || !*svcUuid || !*chrUuid) return;
  String puuid(uuid); puuid.toLowerCase();
  String svc = util::shortenUuid(String(svcUuid));
  String chr = util::shortenUuid(String(chrUuid));

  auto it = _peripherals.find(puuid);
  if (it == _peripherals.end()) return;
  auto sIt = it->second->services.find(svc);
  if (sIt == it->second->services.end()) return;
  NimBLERemoteCharacteristic* c = sIt->second->getCharacteristic(util::uuidFromShort(chr));
  if (!c) {
    Serial.printf("[ble] read %s/%s/%s — char not found, emit empty\n",
                  puuid.c_str(), svc.c_str(), chr.c_str());
    emitRead(puuid, svc, chr, nullptr, 0, false);
    return;
  }

  if (!c->canRead()) {
    Serial.printf("[ble] read %s/%s/%s — not readable, emit empty\n",
                  puuid.c_str(), svc.c_str(), chr.c_str());
    emitRead(puuid, svc, chr, nullptr, 0, false);
    return;
  }

#if defined(LUCKEY_NIMBLE_V2)
  NimBLEAttValue val = c->readValue();
  emitRead(puuid, svc, chr,
           val.length() ? val.data() : nullptr,
           val.length(),
           /*isNotification=*/false);
#else
  std::string val = c->readValue();
  emitRead(puuid, svc, chr,
           val.empty() ? nullptr : (const uint8_t*)val.data(),
           val.size(),
           /*isNotification=*/false);
#endif
}

void BleBridge::handleWrite(JsonDocument& cmd) {
  const char* uuid = cmd["peripheralUuid"] | "";
  const char* svcUuid = cmd["serviceUuid"] | "";
  const char* chrUuid = cmd["characteristicUuid"] | "";
  const char* dataHex = cmd["data"] | "";
  bool withoutResponse = cmd["withoutResponse"] | false;
  if (!*uuid || !*svcUuid || !*chrUuid || !*dataHex) return;
  String puuid(uuid); puuid.toLowerCase();
  String svc = util::shortenUuid(String(svcUuid));
  String chr = util::shortenUuid(String(chrUuid));

  auto it = _peripherals.find(puuid);
  if (it == _peripherals.end()) return;
  auto sIt = it->second->services.find(svc);
  if (sIt == it->second->services.end()) return;
  NimBLERemoteCharacteristic* c = sIt->second->getCharacteristic(util::uuidFromShort(chr));
  if (!c) {
    Serial.printf("[ble] write %s/%s/%s — char not found\n",
                  puuid.c_str(), svc.c_str(), chr.c_str());
    return;
  }

  uint8_t buf[600];
  String hex(dataHex);
  size_t n = util::hexDecode(hex, buf, sizeof(buf));
  if (n == 0) {
    Serial.printf("[ble] write %s/%s/%s — bad hex (len=%u)\n",
                  puuid.c_str(), svc.c_str(), chr.c_str(), hex.length());
    return;
  }

  bool ok = false;
  bool useResponse = !withoutResponse;
  for (int attempt = 0; attempt < 3 && !ok; attempt++) {
    if (attempt > 0) {
      delay(150);
      useResponse = !useResponse;
    }
    ok = c->writeValue(buf, n, /*response=*/useResponse);
  }
  BLE_DBG("[ble] write %s/%s/%s %u bytes (response=%d) hex=%s → %s\n",
          puuid.c_str(), svc.c_str(), chr.c_str(),
          (unsigned)n, useResponse,
          util::hexEncode(buf, n).c_str(), ok ? "OK" : "FAIL");
#if VERBOSE_LOG && !defined(LUCKEY_BLE_DEBUG)
  Serial.printf("[ble] write %s/%s/%s %u bytes (response=%d) → %s\n",
                puuid.c_str(), svc.c_str(), chr.c_str(),
                (unsigned)n, useResponse, ok ? "OK" : "FAIL");
#endif
  if (ok) emitWrite(puuid, svc, chr);
}

void BleBridge::handleNotify(JsonDocument& cmd) {
  const char* uuid = cmd["peripheralUuid"] | "";
  const char* svcUuid = cmd["serviceUuid"] | "";
  const char* chrUuid = cmd["characteristicUuid"] | "";
  bool enable = cmd["notify"] | false;
  if (!*uuid || !*svcUuid || !*chrUuid) return;
  String puuid(uuid); puuid.toLowerCase();
  String svc = util::shortenUuid(String(svcUuid));
  String chr = util::shortenUuid(String(chrUuid));

  auto it = _peripherals.find(puuid);
  if (it == _peripherals.end()) return;
  if (!it->second->connected || !it->second->client) {
    Serial.printf("[ble] notify %s/%s/%s — not connected, emit fail\n",
                  puuid.c_str(), svc.c_str(), chr.c_str());
    emitNotify(puuid, svc, chr, false);
    return;
  }
  auto sIt = it->second->services.find(svc);
  if (sIt == it->second->services.end()) return;
  NimBLERemoteCharacteristic* c = sIt->second->getCharacteristic(util::uuidFromShort(chr));
  if (!c) {
    Serial.printf("[ble] notify %s/%s/%s — char not found, emit fail\n",
                  puuid.c_str(), svc.c_str(), chr.c_str());
    emitNotify(puuid, svc, chr, false);
    return;
  }

  if (enable) {
    g_notifyCtx[c] = { puuid, svc, chr };
    // TTLock fff4: prefer notifications; fall back to indications if needed.
    bool wantNotify = c->canNotify() || !c->canIndicate();
    // MUST wait for CCCD write confirmation (response=true). With response=false
    // NimBLE returns OK before the descriptor write completes — initLock then
    // sends fff2 while fff4 notify is still disabled; lock replies on fff4,
    // we miss it, lock disconnects reason=531 ~3s later (S8503 observed).
    bool ok = c->subscribe(wantNotify, notifyTrampoline, /*response=*/true);
    if (!ok) {
      ok = c->subscribe(wantNotify, notifyTrampoline, /*response=*/false);
    }
    Serial.printf("[ble] notify subscribe %s/%s/%s (%s) → %s\n",
                  puuid.c_str(), svc.c_str(), chr.c_str(),
                  wantNotify ? "notify" : "indicate", ok ? "OK" : "FAIL");
    if (ok) {
      it->second->notifyChars[chr] = c;
    } else {
      g_notifyCtx.erase(c);
    }
    // ALWAYS emit notify reply — SDK's subscribeAsync hang menunggu event
    // ini. Kalau kita skip emit pas FAIL, SDK never resolves → wizard
    // timeout → "Connect attempt N gagal". Emit reply dengan state aktual
    // (true=success, false=fail) supaya SDK bisa lanjut atau detect issue.
    emitNotify(puuid, svc, chr, ok);
  } else {
    g_notifyCtx.erase(c);
    c->unsubscribe();
    it->second->notifyChars.erase(chr);
    emitNotify(puuid, svc, chr, false);
  }
}

// ============================================================
// Internal helpers
// ============================================================

std::shared_ptr<BleBridge::PeripheralCtx> BleBridge::ensureCtx(const String& peripheralUuid) {
  auto it = _peripherals.find(peripheralUuid);
  if (it != _peripherals.end()) return it->second;
  auto ctx = std::make_shared<PeripheralCtx>();
  ctx->peripheralUuid = peripheralUuid;
  ctx->address = ""; // will be filled when ditemukan via scan
  _peripherals[peripheralUuid] = ctx;
  return ctx;
}

void BleBridge::emitEvent(JsonDocument& evt) {
  if (!_mqtt) return;
  // Inject session_id (so server-side NobleMqttBridge can route the
  // event back to the right WebSocket session) and ts (debug aid).
  if (_lastSessionId.length() > 0) {
    evt["session_id"] = _lastSessionId;
  }
  evt["ts"] = millis();
  // NOTE: PubSubClient hanya QoS 0; arg qos diabaikan (lihat MqttLink::publish).
  _mqtt->publish(_mqtt->topicBleEvt(), evt, /*retain=*/false, /*qos=*/0);
}

// NOTE: dev TIDAK const — NimBLE-Arduino 1.4.x getter methods belum
// declared const (haveName/getName/getRSSI/dst). Pakai pointer biasa.
void BleBridge::emitDiscover(const NimBLEAdvertisedDevice* devc) {
  if (!devc) return;
  // NimBLE 1.4.x getter methods (getAddress/getRSSI/haveName/dst) BELUM
  // declared const, sedangkan 2.x sudah. emitDiscover terima const pointer
  // supaya signature seragam antar versi — buang const di sini agar getter
  // bisa dipanggil di 1.4.x. (const method aman dipanggil dari non-const.)
  NimBLEAdvertisedDevice* dev = const_cast<NimBLEAdvertisedDevice*>(devc);
  String puuid = util::addrToPeripheralUuid(dev->getAddress());
  String addrStr = String(dev->getAddress().toString().c_str());

  // Cache addressType supaya nanti pas connect bisa pakai type yang benar.
  auto ctx = ensureCtx(puuid);
  ctx->address = addrStr;
  ctx->addressType = dev->getAddress().getType();
  ctx->lastDiscoverMs = millis();
  ctx->lastRssi = dev->getRSSI();

  // Throttle publish per-MAC: scan wantDuplicates=true bisa dengar device
  // yang sama berkali-kali per detik. Tiap publish = TLS MQTT di radio yang
  // SAMA dengan BLE (coexistence) — spam publish menurunkan sensitivitas
  // scan/connect BLE. 1 publish/MAC/detik cukup untuk preflight & pairing.
  if (millis() - ctx->lastDiscoverPubMs < 1000 && ctx->lastDiscoverPubMs != 0) {
    return;
  }
  ctx->lastDiscoverPubMs = millis();

  JsonDocument evt;
  evt["type"] = "discover";
  evt["peripheralUuid"] = puuid;
  evt["address"] = addrStr;
  evt["addressType"] = (dev->getAddress().getType() == BLE_ADDR_PUBLIC) ? "public" : "random";
  evt["connectable"] = dev->isConnectable();
  evt["rssi"] = dev->getRSSI();

  JsonObject adv = evt["advertisement"].to<JsonObject>();
  adv["localName"] = dev->haveName() ? dev->getName().c_str() : "";
  adv["txPowerLevel"] = dev->haveTXPower() ? dev->getTXPower() : 0;

  // Service UUIDs (kind3r expects short form)
  JsonArray suuids = adv["serviceUuids"].to<JsonArray>();
  if (dev->haveServiceUUID()) {
    for (int i = 0; i < dev->getServiceUUIDCount(); i++) {
      suuids.add(util::shortenUuid(String(dev->getServiceUUID(i).toString().c_str())));
    }
  }

  // Manufacturer & service data sebagai hex strings (kind3r convention)
  if (dev->haveManufacturerData()) {
    std::string data = dev->getManufacturerData();
    adv["manufacturerData"] = util::hexEncode((const uint8_t*)data.data(), data.size());
  } else {
    adv["manufacturerData"] = nullptr;
  }
  // Skip serviceData untuk simplicity — TTLock SDK tidak inspect ini.
  adv["serviceData"] = nullptr;

  emitEvent(evt);
}

void BleBridge::emitConnect(const String& peripheralUuid) {
  auto it = _peripherals.find(peripheralUuid);
  if (it != _peripherals.end()) {
    it->second->connected = true;
    it->second->connecting = false;
  }
  JsonDocument evt;
  evt["type"] = "connect";
  evt["peripheralUuid"] = peripheralUuid;
  emitEvent(evt);
}

// CRITICAL: parameter sengaja BY-VALUE (copy), bukan const&.
// Caller dari _ClientCallbacks::onDisconnect mem-pass field
// `cb->peripheralUuid` (String) sebagai argumen. Di bawah kita panggil
// `deleteClient()` dengan `deleteCallbacks=true` → cb (termasuk field
// String-nya) di-destruct. Kalau parameter ini reference, dia dangle
// setelah deleteClient → ArduinoJson serialize sebagai `null` →
// server-side noble warning "unknown peripheral null disconnected!"
// → connect dianggap gagal walau sebenarnya BLE setup sukses.
// By-value bikin lifetime parameter independent dari cb's lifetime.
void BleBridge::emitDisconnect(String peripheralUuid) {
  clearNotifyCtxForPeripheral(peripheralUuid);
  auto it = _peripherals.find(peripheralUuid);
  if (it != _peripherals.end()) {
    it->second->connected = false;
    it->second->connecting = false;
    it->second->notifyChars.clear();
    // Keep NimBLEClient + GATT cache for fast reconnect on next unlock.
    // deleteClient only on connect failure (pendingClientDelete in loop).
    it->second->services.clear();
  }
  JsonDocument evt;
  evt["type"] = "disconnect";
  evt["peripheralUuid"] = peripheralUuid;
  emitEvent(evt);
}

void BleBridge::emitServicesDiscover(const String& peripheralUuid,
                                      const std::vector<String>& services) {
  JsonDocument evt;
  evt["type"] = "servicesDiscover";
  evt["peripheralUuid"] = peripheralUuid;
  JsonArray arr = evt["serviceUuids"].to<JsonArray>();
  for (const auto& s : services) arr.add(s);
  emitEvent(evt);
}

void BleBridge::emitRead(const String& peripheralUuid,
                          const String& serviceUuid,
                          const String& characteristicUuid,
                          const uint8_t* data, size_t len,
                          bool isNotification) {
  JsonDocument evt;
  evt["type"] = "read";
  evt["peripheralUuid"] = peripheralUuid;
  evt["serviceUuid"] = serviceUuid;
  evt["characteristicUuid"] = characteristicUuid;
  evt["data"] = util::hexEncode(data, len);
  evt["isNotification"] = isNotification;
  emitEvent(evt);
}

void BleBridge::emitWrite(const String& peripheralUuid,
                           const String& serviceUuid,
                           const String& characteristicUuid) {
  JsonDocument evt;
  evt["type"] = "write";
  evt["peripheralUuid"] = peripheralUuid;
  evt["serviceUuid"] = serviceUuid;
  evt["characteristicUuid"] = characteristicUuid;
  emitEvent(evt);
}

void BleBridge::emitNotify(const String& peripheralUuid,
                            const String& serviceUuid,
                            const String& characteristicUuid,
                            bool state) {
  JsonDocument evt;
  evt["type"] = "notify";
  evt["peripheralUuid"] = peripheralUuid;
  evt["serviceUuid"] = serviceUuid;
  evt["characteristicUuid"] = characteristicUuid;
  evt["state"] = state;
  emitEvent(evt);
}
