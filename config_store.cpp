#include "config_store.h"
#include "config.h"
#include <FFat.h>
#include <ArduinoJson.h>

RuntimeConfig ConfigStore::_cfg;
bool ConfigStore::_fromFile = false;
bool ConfigStore::_mounted = false;

static String takeStr(const char* raw, const char* fallback) {
  String s = raw ? String(raw) : String();
  s.trim();
  return s.length() ? s : String(fallback);
}

static bool wantsDhcp(const String& ip) {
  return ip.length() == 0 || ip.equalsIgnoreCase("dhcp") || ip == "0.0.0.0";
}

void ConfigStore::applyEth(const String& ip, const String& gw,
                           const String& mask, const String& dns) {
  _cfg.ethIp = ip;
  _cfg.ethGateway = gw;
  _cfg.ethNetmask = mask.length() ? mask : DEFAULT_ETH_NETMASK;
  _cfg.ethDns = dns;
  _cfg.useStaticIp = !wantsDhcp(_cfg.ethIp);
}

void ConfigStore::applyDefaults() {
  _cfg.mqttHost = DEFAULT_MQTT_HOST;
  _cfg.mqttPort = DEFAULT_MQTT_PORT;
  _cfg.mqttUser = DEFAULT_MQTT_USER;
  _cfg.mqttPass = DEFAULT_MQTT_PASS;
  _cfg.gatewayId = DEFAULT_GATEWAY_ID;
  _cfg.topicPrefix = DEFAULT_TOPIC_PREFIX;
  applyEth(DEFAULT_ETH_IP, DEFAULT_ETH_GATEWAY, DEFAULT_ETH_NETMASK, DEFAULT_ETH_DNS);
}

bool ConfigStore::loadFromFile() {
  if (!FFat.exists(CONFIG_FILE_PATH)) {
    Serial.printf("[config] %s tidak ada — pakai default compile-time\n",
                  CONFIG_FILE_PATH);
    return false;
  }

  File f = FFat.open(CONFIG_FILE_PATH, "r");
  if (!f) {
    Serial.printf("[config] gagal buka %s\n", CONFIG_FILE_PATH);
    return false;
  }

  JsonDocument doc;
  const DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) {
    Serial.printf("[config] JSON parse error: %s\n", err.c_str());
    return false;
  }

  _cfg.mqttHost = takeStr(doc["mqtt_host"], DEFAULT_MQTT_HOST);
  _cfg.mqttPort = doc["mqtt_port"] | DEFAULT_MQTT_PORT;
  _cfg.mqttUser = takeStr(doc["mqtt_user"], DEFAULT_MQTT_USER);
  _cfg.mqttPass = takeStr(doc["mqtt_pass"], DEFAULT_MQTT_PASS);
  _cfg.gatewayId = takeStr(doc["gateway_id"], DEFAULT_GATEWAY_ID);
  _cfg.topicPrefix = takeStr(doc["topic_prefix"], DEFAULT_TOPIC_PREFIX);
  applyEth(takeStr(doc["eth_ip"], DEFAULT_ETH_IP),
           takeStr(doc["eth_gateway"], DEFAULT_ETH_GATEWAY),
           takeStr(doc["eth_netmask"], DEFAULT_ETH_NETMASK),
           takeStr(doc["eth_dns"], DEFAULT_ETH_DNS));

  Serial.printf("[config] loaded %s — gw=%s mqtt=%s:%u ip=%s\n",
                CONFIG_FILE_PATH,
                _cfg.gatewayId.c_str(),
                _cfg.mqttHost.c_str(),
                (unsigned)_cfg.mqttPort,
                _cfg.useStaticIp ? _cfg.ethIp.c_str() : "dhcp");
  return true;
}

bool ConfigStore::begin() {
  applyDefaults();

  // formatOnFail=false — jangan format ulang ffat saat boot (config hilang).
  if (!FFat.begin(false, CONFIG_FS_MOUNT, 10, CONFIG_PARTITION_LABEL)) {
    Serial.printf("[config] FFat mount FAILED (label=%s)\n",
                  CONFIG_PARTITION_LABEL);
    Serial.println("[config] upload data/config.json via Upload FFAT to ESP32");
    _mounted = false;
    return false;
  }
  _mounted = true;
  _fromFile = loadFromFile();
  if (!_fromFile) {
    Serial.println("[config] pakai DEFAULT_* dari config.h");
  }
  return true;
}

const RuntimeConfig& ConfigStore::get() {
  return _cfg;
}
