// MQTT + Ethernet W5500 (Arduino Ethernet.h, bukan ETH.h).
// Broker / IP dari data/config.json.

#pragma once

#include <Arduino.h>
#include <SPI.h>
#include <Ethernet.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <functional>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include "config.h"
#include "eth_tls_client.h"

class MqttLink {
public:
  using CommandHandler = std::function<void(const String& topic, JsonDocument& doc)>;

  void begin();
  // true kalau ada satu perintah yang dijalankan.
  bool dispatchCommands();

  void onCommand(CommandHandler h) { _cmdHandler = std::move(h); }

  bool publish(const String& topic, JsonDocument& doc, bool retain = false, int qos = 0);
  bool publishRaw(const String& topic, const uint8_t* payload, size_t len, bool retain = false, int qos = 0);

  const String& topicStatus() const { return _topicStatus; }
  const String& topicHealth() const { return _topicHealth; }
  const String& topicBleEvt() const { return _topicBleEvt; }
  const String& topicBleCmd() const { return _topicBleCmd; }
  String topicScan(const String& mac) const {
    return _topicPrefix + "/gw/" + _gwId + "/lock/" + mac + "/scan";
  }

  bool isConnected() const { return _mqttUp; }
  bool ethConnected() const { return _ethReady; }
  String ethIp() const;
  unsigned long uptimeMs() const { return millis() - _bootMs; }

  uint32_t mqttConnectAttempts() const { return _mqttConnectAttempts; }
  uint32_t mqttSuccessfulConnects() const { return _mqttSuccessfulConnects; }
  uint32_t ethLinkDrops() const { return _linkDrops; }
  uint32_t ethDhcpFails() const { return _dhcpFails; }
  uint32_t ethChipReinits() const { return _chipReinits; }

private:
  // Hanya task MQTT yang menyentuh soket / SPI W5500.
  // Task BLE dan loop utama cuma mengantre, supaya write ke kunci yang
  // menggantung tidak menahan keepalive dan reconnect.
  struct InboundMsg {
    char* topic;
    uint8_t* payload;
    unsigned length;
  };
  struct OutboundMsg {
    char* topic;
    uint8_t* payload;
    unsigned len;
    bool retain;
    uint8_t tries;
  };

  EthTlsClient _tls;
  PubSubClient _client{_tls};
  char _mqttHost[64] = {};
  QueueHandle_t _inQ = nullptr;
  QueueHandle_t _outQ = nullptr;
  TaskHandle_t _task = nullptr;
  volatile bool _mqttUp = false;
  volatile uint32_t _ipWord = 0;

  String _topicPrefix;
  String _gwId;
  String _topicStatus;
  String _topicHealth;
  String _topicBleEvt;
  String _topicBleCmd;
  CommandHandler _cmdHandler;

  unsigned long _bootMs = 0;
  unsigned long _lastReconnectAt = 0;
  unsigned long _lastStatusAt = 0;
  unsigned long _lastPollAt = 0;
  unsigned long _lastCmdHoldLog = 0;
  unsigned long _mqttBackoffMs = MQTT_BACKOFF_MIN_MS;
  uint32_t _mqttConnectAttempts = 0;
  uint32_t _mqttSuccessfulConnects = 0;
  byte _ethMac[6] = {};
  volatile bool _ethReady = false;
  bool _hwOk = false;
  bool _useStaticIp = false;

  // DHCP / link recovery — library Ethernet tidak pernah retry sendiri
  // setelah DHCP awal gagal atau renew gagal (state machine-nya macet).
  bool _needDhcp = false;
  bool _linkWasOn = false;
  unsigned long _dhcpRetryAt = 0;
  unsigned long _dhcpBackoffMs = DHCP_RETRY_MIN_MS;
  unsigned long _linkDownAt = 0;
  unsigned long _lastHwRetryAt = 0;
  uint32_t _linkDrops = 0;
  uint32_t _dhcpFails = 0;
  uint32_t _chipReinits = 0;

  void loop();
  void drainOutbound();
  bool enqueueOutbound(char* topic, uint8_t* payload, unsigned len, bool retain);
  bool sendDirect(const char* topic, const uint8_t* payload, unsigned len, bool retain);
  static void serviceTask(void* arg);
  void startEthernet();
  void initHardware();
  void applyIpConfig();
  bool runDhcp();
  void waitForLink();
  bool chipLostConfig();
  void maintainEthernet(unsigned long now);
  void loadMacFromEfuse();
  void refreshLink();
  bool hasUsableIp() const;
  void printStatus();
  void connectMqtt();
  static const char* hardwareName();
  static const char* linkName(EthernetLinkStatus link);
  static const char* mqttStateName(int state);
  static void printMac(const byte* mac);
  static void s_mqttCallback(char* topic, byte* payload, unsigned int length);
  static MqttLink* s_instance;
};
