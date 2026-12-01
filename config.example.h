// Template — aman untuk commit. Runtime config: data/config.json + Upload FFAT.

#pragma once

#define CONFIG_PARTITION_LABEL  "ffat"
#define CONFIG_FS_MOUNT         "/ffat"
#define CONFIG_FILE_PATH        "/config.json"

// W5500 (SPI) — CS=10 MOSI=11 SCK=12 MISO=13 RST=21 INT=47
#define LUCKEY_ETH_CS           10
#define LUCKEY_ETH_SCK          12
#define LUCKEY_ETH_MISO         13
#define LUCKEY_ETH_MOSI         11
#define LUCKEY_ETH_RST          21
#define LUCKEY_ETH_IRQ          47

#define DEFAULT_MQTT_HOST       "31.97.221.170"
#define DEFAULT_MQTT_PORT       8883
#define DEFAULT_MQTT_USER       "luckey-server"
#define DEFAULT_MQTT_PASS       "isi-password-mqtt"

#define DEFAULT_GATEWAY_ID      "kost-cemara-lt1"
#define DEFAULT_TOPIC_PREFIX    "luckey"

// "dhcp" = minta IP dari router. Isi "192.168.x.x" untuk static.
#define DEFAULT_ETH_IP          "dhcp"
#define DEFAULT_ETH_GATEWAY     ""
#define DEFAULT_ETH_NETMASK     "255.255.255.0"
#define DEFAULT_ETH_DNS         ""

#define HEALTH_PUBLISH_INTERVAL_MS  60000
#define ETH_STATUS_INTERVAL_MS      15000
#define ETH_POLL_INTERVAL_MS        3000
#define DHCP_TIMEOUT_MS             15000
#define DHCP_RESPONSE_TIMEOUT_MS    4000
#define DHCP_RETRY_MIN_MS           5000
#define DHCP_RETRY_MAX_MS           60000
#define ETH_LINK_WAIT_MS            5000
#define ETH_REDHCP_AFTER_DOWN_MS    10000
#define MQTT_BUFFER_SIZE            4096
#define MQTT_KEEPALIVE_S            90
#define MQTT_SOCKET_TIMEOUT_S       15
#define MQTT_BACKOFF_MIN_MS         5000
#define MQTT_BACKOFF_MAX_MS         60000
#define MQTT_PUB_BUF_SIZE           2048
#define VERBOSE_LOG     1
#define BLE_TX_POWER    ESP_PWR_LVL_P9
#define BLE_SCAN_WINDOW_MS    100
#define BLE_SCAN_INTERVAL_MS  200
