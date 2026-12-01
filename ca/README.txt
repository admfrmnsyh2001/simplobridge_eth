Cert files untuk referensi / verify di host (openssl s_client).

Firmware ESP32 HANYA pakai:  src/ca_cert.h  (LUCKEY_MQTT_CERT)

JANGAN pakai file .pem di folder ini untuk flash — ca_cert.h sudah embed cert-nya.

luckey-mqtt-server.pem  = leaf cert broker 31.97.221.170:8883 (pinned di firmware)
luckey-mqtt-ca.pem      = CA (opsional verify di laptop)

Build: mosquitto-tls-v3 (2026-06-01)
