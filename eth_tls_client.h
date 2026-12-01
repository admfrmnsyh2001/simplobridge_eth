// TLS di atas Arduino EthernetClient (W5500).
// NetworkClientSecure tidak bisa dipakai — itu lwIP/ETH.h.

#pragma once

#include <Arduino.h>
#include <Client.h>
#include <Ethernet.h>
#include <mbedtls/ssl.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/error.h>

class EthTlsClient : public Client {
public:
  void setTls(bool on) { _useTls = on; }
  bool tlsEnabled() const { return _useTls; }

  int connect(IPAddress ip, uint16_t port) override;
  int connect(const char* host, uint16_t port) override;
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* buf, size_t size) override;
  int available() override;
  int read() override;
  int read(uint8_t* buf, size_t size) override;
  int peek() override;
  void flush() override { _tcp.flush(); }
  void stop() override;
  uint8_t connected() override;
  operator bool() override { return connected(); }

private:
  EthernetClient _tcp;
  mbedtls_ssl_context _ssl;
  mbedtls_ssl_config _conf;
  mbedtls_entropy_context _entropy;
  mbedtls_ctr_drbg_context _drbg;
  bool _useTls = true;
  bool _tlsReady = false;
  bool _inited = false;
  // true setelah mbedtls_ssl_setup(). session_reset butuh ssl->conf,
  // jadi tidak boleh dipanggil sebelum setup (mbedtls 3.6).
  bool _sslReady = false;
  int _peek = -1;

  void initCtx();
  void freeCtx();
  bool handshake(const char* host);
  static int bioSend(void* ctx, const unsigned char* buf, size_t len);
  static int bioRecv(void* ctx, unsigned char* buf, size_t len);
};
