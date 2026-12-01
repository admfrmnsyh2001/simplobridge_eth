#include "mqtt_link.h"
#include "config_store.h"
#include <esp_mac.h>
#include <Dhcp.h>
#include <freertos/task.h>
#include <cstring>
#include <cstdlib>

MqttLink* MqttLink::s_instance = nullptr;

void MqttLink::begin() {
  const RuntimeConfig& cfg = ConfigStore::get();
  s_instance = this;
  _topicPrefix = cfg.topicPrefix;
  _gwId = cfg.gatewayId;
  _useStaticIp = cfg.useStaticIp;
  _bootMs = millis();

  const String base = _topicPrefix + "/gw/" + _gwId;
  _topicStatus = base + "/status";
  _topicHealth = base + "/health";
  _topicBleEvt = base + "/ble/evt";
  _topicBleCmd = base + "/ble/cmd";

  strncpy(_mqttHost, cfg.mqttHost.c_str(), sizeof(_mqttHost) - 1);
  _mqttHost[sizeof(_mqttHost) - 1] = '\0';

  _tls.setTls(cfg.mqttPort == 8883 || cfg.mqttPort == 443);
  _client.setBufferSize(MQTT_BUFFER_SIZE);
  _client.setKeepAlive(MQTT_KEEPALIVE_S);
  _client.setSocketTimeout(MQTT_SOCKET_TIMEOUT_S);
  _client.setServer(_mqttHost, cfg.mqttPort);
  _client.setCallback(&MqttLink::s_mqttCallback);

  Serial.printf("[mqtt] broker=%s:%u tls=%d\n",
                _mqttHost, (unsigned)cfg.mqttPort, _tls.tlsEnabled() ? 1 : 0);

  startEthernet();

  _inQ = xQueueCreate(24, sizeof(InboundMsg));
  _outQ = xQueueCreate(12, sizeof(OutboundMsg));
  if (!_inQ || !_outQ) {
    Serial.println("[mqtt] antrean gagal dibuat");
    return;
  }
  // Prioritas di atas loop Arduino, core 0. Loop utama (core 1) boleh
  // macet di write BLE; task ini tetap kirim PING dan connect ulang.
  if (xTaskCreatePinnedToCore(serviceTask, "mqtt", 16384, this, 2, &_task, 0) != pdPASS) {
    Serial.println("[mqtt] task gagal dibuat");
    return;
  }
  Serial.println("[mqtt] recover task jalan");
}

void MqttLink::loadMacFromEfuse() {
  uint8_t macAddr[6];
  if (esp_read_mac(macAddr, ESP_MAC_WIFI_STA) == ESP_OK) {
    memcpy(_ethMac, macAddr, 6);
  } else {
    const byte fallback[] = {0x80, 0xB5, 0x4E, 0xF7, 0x1A, 0xD0};
    memcpy(_ethMac, fallback, 6);
    Serial.print("[eth] MAC eFuse gagal, fallback ");
  }
  Serial.print("[eth] MAC ");
  printMac(_ethMac);
  Serial.println();
}

void MqttLink::printMac(const byte* mac) {
  for (int i = 0; i < 6; i++) {
    if (i) Serial.print(':');
    if (mac[i] < 0x10) Serial.print('0');
    Serial.print(mac[i], HEX);
  }
}

const char* MqttLink::hardwareName() {
  switch (Ethernet.hardwareStatus()) {
    case EthernetNoHardware: return "NONE";
    case EthernetW5100: return "W5100";
    case EthernetW5200: return "W5200";
    case EthernetW5500: return "W5500";
    default: return "?";
  }
}

const char* MqttLink::linkName(EthernetLinkStatus link) {
  if (link == LinkON) return "ON";
  if (link == LinkOFF) return "OFF";
  return "Unknown";
}

const char* MqttLink::mqttStateName(int state) {
  switch (state) {
    case -4: return "TIMEOUT";
    case -3: return "LOST";
    case -2: return "TCP/TLS";
    case -1: return "DISCONNECTED";
    case  1: return "BAD_PROTOCOL";
    case  2: return "BAD_CLIENT_ID";
    case  3: return "UNAVAILABLE";
    case  4: return "BAD_CREDENTIALS";
    case  5: return "UNAUTHORIZED";
    default: return "UNKNOWN";
  }
}

bool MqttLink::hasUsableIp() const {
  const IPAddress ip = Ethernet.localIP();
  return ip != IPAddress(0, 0, 0, 0) && ip != IPAddress(255, 255, 255, 255);
}

void MqttLink::refreshLink() {
  const IPAddress ip = Ethernet.localIP();
  _ipWord = static_cast<uint32_t>(ip);
  if (!_hwOk) {
    _ethReady = false;
    return;
  }
  _ethReady = (Ethernet.linkStatus() == LinkON) && hasUsableIp();
}

String MqttLink::ethIp() const {
  const uint32_t word = _ipWord;
  return IPAddress(word).toString();
}

void MqttLink::startEthernet() {
  Serial.printf("[eth] CS=%d MOSI=%d SCK=%d MISO=%d RST=%d INT=%d\n",
                LUCKEY_ETH_CS, LUCKEY_ETH_MOSI, LUCKEY_ETH_SCK,
                LUCKEY_ETH_MISO, LUCKEY_ETH_RST, LUCKEY_ETH_IRQ);
  loadMacFromEfuse();
  initHardware();
  applyIpConfig();
}

void MqttLink::initHardware() {
  _tls.stop();

  pinMode(LUCKEY_ETH_RST, OUTPUT);
  digitalWrite(LUCKEY_ETH_RST, LOW);
  delay(100);
  digitalWrite(LUCKEY_ETH_RST, HIGH);
  delay(100);

  SPI.begin(LUCKEY_ETH_SCK, LUCKEY_ETH_MISO, LUCKEY_ETH_MOSI);
  SPI.beginTransaction(SPISettings(20000000, MSBFIRST, SPI_MODE0));
  SPI.endTransaction();

  Ethernet.init(LUCKEY_ETH_CS);
}

void MqttLink::waitForLink() {
  // Setelah reset W5500 butuh ~1-3 detik auto-negotiation. DHCP yang dikirim
  // sebelum link ON pasti hilang dan memboroskan seluruh DHCP_TIMEOUT_MS.
  const unsigned long t0 = millis();
  while (Ethernet.linkStatus() != LinkON && millis() - t0 < ETH_LINK_WAIT_MS) {
    delay(100);
  }
}

void MqttLink::applyIpConfig() {
  const RuntimeConfig& cfg = ConfigStore::get();

  IPAddress ip;
  if (_useStaticIp && !ip.fromString(cfg.ethIp)) {
    Serial.printf("[eth] IP static tidak valid: %s — pakai DHCP\n", cfg.ethIp.c_str());
    _useStaticIp = false;
  }

  if (_useStaticIp) {
    IPAddress gw, mask, dns;
    if (!gw.fromString(cfg.ethGateway)) gw = IPAddress(ip[0], ip[1], ip[2], 1);
    if (!mask.fromString(cfg.ethNetmask)) mask = IPAddress(255, 255, 255, 0);
    if (!dns.fromString(cfg.ethDns)) dns = gw;
    Serial.printf("[eth] static %s gw=%s\n", ip.toString().c_str(), gw.toString().c_str());
    Ethernet.begin(_ethMac, ip, dns, gw, mask);
  } else {
    _dhcpBackoffMs = DHCP_RETRY_MIN_MS;
    waitForLink();
    runDhcp();
  }
  delay(200);

  _hwOk = (Ethernet.hardwareStatus() != EthernetNoHardware);
  _linkWasOn = (Ethernet.linkStatus() == LinkON);
  if (!_linkWasOn) _linkDownAt = millis();
  refreshLink();
  Serial.printf("[eth] hardware=%s link=%s ip=%s gw=%s\n",
                hardwareName(),
                linkName(Ethernet.linkStatus()),
                Ethernet.localIP().toString().c_str(),
                Ethernet.gatewayIP().toString().c_str());
  if (_ethReady) {
    Serial.printf("[eth] siap di-ping %s\n", Ethernet.localIP().toString().c_str());
  }
}

bool MqttLink::runDhcp() {
  // Ethernet.begin() men-set IP W5500 ke 0.0.0.0 selama DHCP — tutup TLS
  // dulu supaya PubSubClient mendeteksi putus dan reconnect bersih.
  _tls.stop();
  Serial.printf("[eth] DHCP (max %u detik)…\n", (unsigned)(DHCP_TIMEOUT_MS / 1000));
  Serial.flush();

  if (Ethernet.begin(_ethMac, DHCP_TIMEOUT_MS, DHCP_RESPONSE_TIMEOUT_MS)) {
    _needDhcp = false;
    _dhcpBackoffMs = DHCP_RETRY_MIN_MS;
    Serial.printf("[eth] DHCP OK ip=%s gw=%s\n",
                  Ethernet.localIP().toString().c_str(),
                  Ethernet.gatewayIP().toString().c_str());
    return true;
  }

  _dhcpFails++;
  _needDhcp = true;
  _dhcpRetryAt = millis() + _dhcpBackoffMs;
  Serial.printf("[eth] DHCP gagal (#%u) hardware=%s link=%s — retry %lu detik lagi\n",
                (unsigned)_dhcpFails, hardwareName(), linkName(Ethernet.linkStatus()),
                _dhcpBackoffMs / 1000);
  Serial.println("[eth] cek kabel / router DHCP. Bisa isi eth_ip static di config.json");
  _dhcpBackoffMs = min((unsigned long)DHCP_RETRY_MAX_MS, _dhcpBackoffMs * 2);
  return false;
}

bool MqttLink::chipLostConfig() {
  // Brownout / glitch bisa me-reset W5500 sendiri: register MAC/IP kembali 0
  // dan chip berhenti menjawab ping, sementara ESP32 tetap jalan.
  byte mac[6];
  Ethernet.MACAddress(mac);
  return memcmp(mac, _ethMac, sizeof(mac)) != 0;
}

void MqttLink::maintainEthernet(unsigned long now) {
  if (!_hwOk) {
    if (now - _lastHwRetryAt >= DHCP_RETRY_MAX_MS) {
      _lastHwRetryAt = now;
      Serial.println("[eth] W5500 tidak terdeteksi — init ulang");
      initHardware();
      applyIpConfig();
    }
    return;
  }

  if (chipLostConfig()) {
    _chipReinits++;
    Serial.printf("[eth] W5500 kehilangan konfigurasi (#%u, reset/brownout?) — init ulang\n",
                  (unsigned)_chipReinits);
    initHardware();
    applyIpConfig();
    return;
  }

  const bool linkOn = (Ethernet.linkStatus() == LinkON);
  if (linkOn != _linkWasOn) {
    _linkWasOn = linkOn;
    if (!linkOn) {
      _linkDrops++;
      _linkDownAt = now;
      Serial.printf("[eth] link OFF (#%u)\n", (unsigned)_linkDrops);
    } else {
      const unsigned long downMs = now - _linkDownAt;
      Serial.printf("[eth] link ON (putus %lu ms)\n", downMs);
      // Putus lama → bisa pindah jaringan / lease sudah dipakai device lain.
      if (!_useStaticIp && downMs >= ETH_REDHCP_AFTER_DOWN_MS) {
        _needDhcp = true;
        _dhcpRetryAt = now;
        _dhcpBackoffMs = DHCP_RETRY_MIN_MS;
      }
    }
  }

  if (!_useStaticIp && linkOn) {
    if (_needDhcp) {
      if ((long)(now - _dhcpRetryAt) >= 0) runDhcp();
    } else {
      const int rc = Ethernet.maintain();
      if (rc == DHCP_CHECK_RENEW_FAIL || rc == DHCP_CHECK_REBIND_FAIL) {
        // Setelah renew/rebind gagal, state machine library macet dan tidak
        // pernah retry → IP basi lalu bentrok saat lease habis di router.
        _dhcpFails++;
        Serial.printf("[eth] DHCP %s gagal (#%u) — minta IP ulang\n",
                      rc == DHCP_CHECK_RENEW_FAIL ? "renew" : "rebind",
                      (unsigned)_dhcpFails);
        _needDhcp = true;
        _dhcpRetryAt = now + DHCP_RETRY_MIN_MS;
      } else if (rc == DHCP_CHECK_RENEW_OK || rc == DHCP_CHECK_REBIND_OK) {
        Serial.printf("[eth] DHCP %s OK ip=%s\n",
                      rc == DHCP_CHECK_RENEW_OK ? "renew" : "rebind",
                      Ethernet.localIP().toString().c_str());
      }
    }
  }

  refreshLink();
}

void MqttLink::printStatus() {
  refreshLink();
  Serial.printf("[eth] ip=%s link=%s mqtt=%s ready=%d drops=%u dhcp_fail=%u reinit=%u\n",
                Ethernet.localIP().toString().c_str(),
                linkName(Ethernet.linkStatus()),
                _client.connected() ? "up" : "down",
                _ethReady ? 1 : 0,
                (unsigned)_linkDrops, (unsigned)_dhcpFails, (unsigned)_chipReinits);
}

void MqttLink::connectMqtt() {
  if (!_ethReady || _client.connected()) return;

  const RuntimeConfig& cfg = ConfigStore::get();
  String clientId = String("luckey-gw-") +
                    (cfg.gatewayId.length() > 13 ? cfg.gatewayId.substring(0, 13) : cfg.gatewayId);

  char willPayload[128];
  {
    JsonDocument willDoc;
    willDoc["state"] = "offline";
    willDoc["at"] = millis();
    willDoc["reason"] = "lwt";
    serializeJson(willDoc, willPayload, sizeof(willPayload));
  }

  _mqttConnectAttempts++;
  Serial.printf("[mqtt] connect %s:%u id=%s (#%u)\n",
                _mqttHost, (unsigned)cfg.mqttPort, clientId.c_str(),
                (unsigned)_mqttConnectAttempts);

  const bool ok = _client.connect(
    clientId.c_str(),
    cfg.mqttUser.c_str(), cfg.mqttPass.c_str(),
    _topicStatus.c_str(), 1, true, willPayload,
    true
  );

  if (!ok) {
    Serial.printf("[mqtt] FAIL state=%d %s\n",
                  _client.state(), mqttStateName(_client.state()));
    _mqttBackoffMs = min((unsigned long)MQTT_BACKOFF_MAX_MS, _mqttBackoffMs * 2);
    return;
  }

  _mqttSuccessfulConnects++;
  _mqttBackoffMs = MQTT_BACKOFF_MIN_MS;
  Serial.printf("[mqtt] CONNECTED (#%u)\n", (unsigned)_mqttSuccessfulConnects);

  JsonDocument onlineDoc;
  onlineDoc["state"] = "online";
  onlineDoc["at"] = millis();
  onlineDoc["gateway_id"] = cfg.gatewayId;
  onlineDoc["link"] = "ethernet";
  onlineDoc["ip"] = Ethernet.localIP().toString();
  char onlineBuf[256];
  const size_t onlineLen = serializeJson(onlineDoc, onlineBuf, sizeof(onlineBuf));
  _mqttUp = true;
  if (onlineLen == 0 ||
      !sendDirect(_topicStatus.c_str(), reinterpret_cast<const uint8_t*>(onlineBuf), onlineLen, true)) {
    Serial.println("[mqtt] status online gagal dikirim");
  }

  if (_client.subscribe(_topicBleCmd.c_str(), 1)) {
    Serial.printf("[mqtt] sub %s\n", _topicBleCmd.c_str());
  }
}

void MqttLink::loop() {
  const unsigned long now = millis();

  if (now - _lastPollAt >= ETH_POLL_INTERVAL_MS) {
    _lastPollAt = now;
    maintainEthernet(now);
  }

  if (now - _lastStatusAt >= ETH_STATUS_INTERVAL_MS) {
    _lastStatusAt = now;
    printStatus();
  }

  if (!_ethReady) {
    _mqttUp = false;
    return;
  }

  if (!_client.connected()) {
    _mqttUp = false;
    if (now - _lastReconnectAt > _mqttBackoffMs) {
      _lastReconnectAt = now;
      connectMqtt();
    }
    if (!_client.connected()) return;
  }

  _mqttUp = true;
  drainOutbound();
  // Loop utama sedang connect/write BLE dan tidak mengambil perintah.
  // Jangan baca MQTT sekarang: callback akan PUBACK lalu membuang perintah
  // karena antrean penuh (log "antrean cmd penuh"). Broker menyimpan QoS 1
  // sampai ada tempat.
  if (_inQ && uxQueueSpacesAvailable(_inQ) == 0) {
    if (now - _lastCmdHoldLog >= 5000) {
      _lastCmdHoldLog = now;
      Serial.println("[mqtt] antrean cmd penuh — perintah ditahan di broker");
    }
  } else {
    _client.loop();
  }
  if (!_client.connected()) _mqttUp = false;
}

void MqttLink::serviceTask(void* arg) {
  auto* self = static_cast<MqttLink*>(arg);
  for (;;) {
    self->loop();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

bool MqttLink::dispatchCommands() {
  if (!_inQ) return false;
  // Satu perintah per panggilan. Pemanggil yang menyelesaikan connect BLE
  // sebelum mengambil perintah berikutnya.
  InboundMsg msg;
  if (xQueueReceive(_inQ, &msg, 0) != pdTRUE) return false;
  if (_cmdHandler && msg.payload) {
    JsonDocument doc;
    if (deserializeJson(doc, msg.payload, msg.length)) {
      Serial.println("[mqtt] JSON parse error");
    } else {
      _cmdHandler(String(msg.topic ? msg.topic : ""), doc);
    }
  }
  free(msg.topic);
  free(msg.payload);
  return true;
}

bool MqttLink::sendDirect(const char* topic, const uint8_t* payload, unsigned len, bool retain) {
  if (!topic || !payload || !len) return false;
  for (int attempt = 1; attempt <= 3; attempt++) {
    if (_client.publish(topic, payload, len, retain)) {
#if VERBOSE_LOG
      Serial.printf("[mqtt] -> %s (%u)\n", topic, len);
#endif
      return true;
    }
    delay(5);
  }
#if VERBOSE_LOG
  Serial.printf("[mqtt] publish FAIL %s state=%d\n", topic, _client.state());
#endif
  return false;
}

bool MqttLink::enqueueOutbound(char* topic, uint8_t* payload, unsigned len, bool retain) {
  if (!_outQ || !topic || !payload || !len) {
    free(topic);
    free(payload);
    return false;
  }
  OutboundMsg msg{topic, payload, len, retain, 0};
  if (xQueueSend(_outQ, &msg, 0) == pdTRUE) return true;

  OutboundMsg dropped;
  if (xQueueReceive(_outQ, &dropped, 0) == pdTRUE) {
    free(dropped.topic);
    free(dropped.payload);
  }
  if (xQueueSend(_outQ, &msg, 0) == pdTRUE) return true;
  free(topic);
  free(payload);
  Serial.println("[mqtt] antrean kirim penuh");
  return false;
}

void MqttLink::drainOutbound() {
  if (!_outQ) return;
  OutboundMsg msg;
  while (xQueueReceive(_outQ, &msg, 0) == pdTRUE) {
    if (!_client.connected()) {
      xQueueSendToFront(_outQ, &msg, 0);
      break;
    }
    if (sendDirect(msg.topic, msg.payload, msg.len, msg.retain)) {
      free(msg.topic);
      free(msg.payload);
      continue;
    }
    if (++msg.tries >= 3) {
      Serial.printf("[mqtt] drop %s\n", msg.topic ? msg.topic : "?");
      free(msg.topic);
      free(msg.payload);
      break;
    }
    if (xQueueSendToFront(_outQ, &msg, 0) != pdTRUE) {
      free(msg.topic);
      free(msg.payload);
    }
    break;
  }
}

bool MqttLink::publish(const String& topic, JsonDocument& doc, bool retain, int /*qos*/) {
  const size_t len = measureJson(doc);
  if (len == 0 || len > MQTT_PUB_BUF_SIZE) {
    Serial.printf("[mqtt] payload terlalu besar (%u)\n", (unsigned)len);
    return false;
  }
  char* topicCopy = strdup(topic.c_str());
  auto* payload = static_cast<uint8_t*>(malloc(len + 1));
  if (!topicCopy || !payload) {
    free(topicCopy);
    free(payload);
    return false;
  }
  serializeJson(doc, reinterpret_cast<char*>(payload), len + 1);
  return enqueueOutbound(topicCopy, payload, static_cast<unsigned>(len), retain);
}

bool MqttLink::publishRaw(const String& topic, const uint8_t* payload, size_t len, bool retain, int /*qos*/) {
  if (!payload || len == 0 || len > MQTT_PUB_BUF_SIZE) return false;
  char* topicCopy = strdup(topic.c_str());
  auto* copy = static_cast<uint8_t*>(malloc(len));
  if (!topicCopy || !copy) {
    free(topicCopy);
    free(copy);
    return false;
  }
  memcpy(copy, payload, len);
  return enqueueOutbound(topicCopy, copy, static_cast<unsigned>(len), retain);
}

void MqttLink::s_mqttCallback(char* topic, byte* payload, unsigned int length) {
  if (!s_instance || !s_instance->_inQ || !topic || !payload || length == 0) return;
  if (length > MQTT_PUB_BUF_SIZE) {
    Serial.printf("[mqtt] cmd terlalu besar (%u)\n", length);
    return;
  }

#if VERBOSE_LOG
  Serial.printf("[mqtt] <- %s (%u)\n", topic, length);
#endif

  InboundMsg msg;
  msg.topic = strdup(topic);
  msg.payload = static_cast<uint8_t*>(malloc(length));
  msg.length = length;
  if (!msg.topic || !msg.payload) {
    free(msg.topic);
    free(msg.payload);
    Serial.println("[mqtt] cmd kehabisan heap");
    return;
  }
  memcpy(msg.payload, payload, length);
  if (xQueueSend(s_instance->_inQ, &msg, 0) != pdTRUE) {
    free(msg.topic);
    free(msg.payload);
    Serial.println("[mqtt] antrean cmd penuh");
  }
}
