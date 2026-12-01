#include "eth_tls_client.h"

void EthTlsClient::initCtx() {
  if (_inited) return;
  mbedtls_ssl_init(&_ssl);
  mbedtls_ssl_config_init(&_conf);
  mbedtls_entropy_init(&_entropy);
  mbedtls_ctr_drbg_init(&_drbg);
  const char* pers = "luckey-eth-tls";
  mbedtls_ctr_drbg_seed(&_drbg, mbedtls_entropy_func, &_entropy,
                        reinterpret_cast<const unsigned char*>(pers), strlen(pers));
  _inited = true;
}

void EthTlsClient::freeCtx() {
  if (!_inited) return;
  mbedtls_ssl_free(&_ssl);
  mbedtls_ssl_config_free(&_conf);
  mbedtls_ctr_drbg_free(&_drbg);
  mbedtls_entropy_free(&_entropy);
  _inited = false;
  _tlsReady = false;
  _sslReady = false;
}

int EthTlsClient::bioSend(void* ctx, const unsigned char* buf, size_t len) {
  EthernetClient* tcp = static_cast<EthernetClient*>(ctx);
  const int n = tcp->write(buf, len);
  if (n > 0) return n;
  if (!tcp->connected()) return MBEDTLS_ERR_SSL_CONN_EOF;
  return MBEDTLS_ERR_SSL_WANT_WRITE;
}

int EthTlsClient::bioRecv(void* ctx, unsigned char* buf, size_t len) {
  EthernetClient* tcp = static_cast<EthernetClient*>(ctx);
  const int avail = tcp->available();
  if (avail <= 0) {
    if (!tcp->connected()) return MBEDTLS_ERR_SSL_CONN_EOF;
    return MBEDTLS_ERR_SSL_WANT_READ;
  }
  const size_t n = (avail < (int)len) ? (size_t)avail : len;
  const int got = tcp->read(buf, n);
  if (got > 0) return got;
  if (!tcp->connected()) return MBEDTLS_ERR_SSL_CONN_EOF;
  return MBEDTLS_ERR_SSL_WANT_READ;
}

bool EthTlsClient::handshake(const char* host) {
  initCtx();

  // mbedtls 3.6: session_reset() langsung baca ssl->conf->max_tls_version.
  // Sebelum ssl_setup(), conf masih NULL → LoadProhibited dan reboot loop.
  // setup() sendiri hanya boleh sekali; koneksi berikutnya cukup session_reset.
  if (_sslReady) {
    const int resetRet = mbedtls_ssl_session_reset(&_ssl);
    if (resetRet != 0) {
      Serial.printf("[tls] session_reset %d — init ulang\n", resetRet);
      freeCtx();
      initCtx();
    }
  }

  if (!_sslReady) {
    int ret = mbedtls_ssl_config_defaults(&_conf, MBEDTLS_SSL_IS_CLIENT,
                                          MBEDTLS_SSL_TRANSPORT_STREAM,
                                          MBEDTLS_SSL_PRESET_DEFAULT);
    if (ret != 0) {
      Serial.printf("[tls] config_defaults %d\n", ret);
      freeCtx();
      return false;
    }

    // Sama firmware lama: self-signed + connect-by-IP gagal di-verify.
    mbedtls_ssl_conf_authmode(&_conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&_conf, mbedtls_ctr_drbg_random, &_drbg);

    ret = mbedtls_ssl_setup(&_ssl, &_conf);
    if (ret != 0) {
      Serial.printf("[tls] setup %d\n", ret);
      freeCtx();
      return false;
    }
    _sslReady = true;
  }

  if (host && host[0]) mbedtls_ssl_set_hostname(&_ssl, host);
  mbedtls_ssl_set_bio(&_ssl, &_tcp, bioSend, bioRecv, nullptr);

  int ret = 0;
  const unsigned long t0 = millis();
  while ((ret = mbedtls_ssl_handshake(&_ssl)) != 0) {
    if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
      char err[80];
      mbedtls_strerror(ret, err, sizeof(err));
      Serial.printf("[tls] handshake gagal %d %s\n", ret, err);
      return false;
    }
    if (millis() - t0 > 12000) {
      Serial.println("[tls] handshake timeout");
      return false;
    }
    delay(5);
  }

  _tlsReady = true;
  Serial.printf("[tls] OK %s %s\n",
                mbedtls_ssl_get_version(&_ssl),
                mbedtls_ssl_get_ciphersuite(&_ssl));
  return true;
}

int EthTlsClient::connect(IPAddress ip, uint16_t port) {
  stop();
  if (!_tcp.connect(ip, port)) {
    Serial.printf("[tls] TCP %s:%u gagal\n", ip.toString().c_str(), port);
    return 0;
  }
  if (!_useTls) return 1;
  char host[20];
  snprintf(host, sizeof(host), "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
  if (!handshake(host)) {
    _tcp.stop();
    return 0;
  }
  return 1;
}

int EthTlsClient::connect(const char* host, uint16_t port) {
  stop();
  IPAddress ip;
  const bool ok = ip.fromString(host) ? _tcp.connect(ip, port) : _tcp.connect(host, port);
  if (!ok) {
    Serial.printf("[tls] TCP %s:%u gagal\n", host, port);
    return 0;
  }
  if (!_useTls) return 1;
  if (!handshake(host)) {
    _tcp.stop();
    return 0;
  }
  return 1;
}

void EthTlsClient::stop() {
  _peek = -1;
  if (_tlsReady) {
    mbedtls_ssl_close_notify(&_ssl);
    _tlsReady = false;
  }
  _tcp.stop();
}

uint8_t EthTlsClient::connected() {
  if (!_tcp.connected()) {
    _tlsReady = false;
    return 0;
  }
  return _useTls ? (_tlsReady ? 1 : 0) : 1;
}

size_t EthTlsClient::write(const uint8_t* buf, size_t size) {
  if (!_useTls) return _tcp.write(buf, size);
  if (!_tlsReady || !size) return 0;

  size_t sent = 0;
  const unsigned long t0 = millis();
  while (sent < size) {
    const int ret = mbedtls_ssl_write(&_ssl, buf + sent, size - sent);
    if (ret > 0) {
      sent += (size_t)ret;
      continue;
    }
    if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) {
      _tlsReady = false;
      return sent;
    }
    if (millis() - t0 > 8000) return sent;
    delay(2);
  }
  return sent;
}

int EthTlsClient::available() {
  if (!_useTls) return _tcp.available();
  if (!_tlsReady) return 0;
  if (_peek >= 0) return 1 + (int)mbedtls_ssl_get_bytes_avail(&_ssl);

  const int have = (int)mbedtls_ssl_get_bytes_avail(&_ssl);
  if (have > 0) return have;
  if (_tcp.available() <= 0) return 0;

  unsigned char tmp;
  const int ret = mbedtls_ssl_read(&_ssl, &tmp, 0);
  if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || ret == MBEDTLS_ERR_SSL_CONN_EOF) {
    _tlsReady = false;
    return 0;
  }
  return (int)mbedtls_ssl_get_bytes_avail(&_ssl);
}

int EthTlsClient::read() {
  if (_peek >= 0) {
    const int v = _peek;
    _peek = -1;
    return v;
  }
  uint8_t b;
  return (read(&b, 1) == 1) ? b : -1;
}

int EthTlsClient::read(uint8_t* buf, size_t size) {
  if (!_useTls) return _tcp.read(buf, size);
  if (!_tlsReady || !size) return 0;

  if (_peek >= 0) {
    buf[0] = (uint8_t)_peek;
    _peek = -1;
    if (size == 1) return 1;
    const int n = read(buf + 1, size - 1);
    return 1 + (n > 0 ? n : 0);
  }

  const int ret = mbedtls_ssl_read(&_ssl, buf, size);
  if (ret > 0) return ret;
  if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
  if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || ret == MBEDTLS_ERR_SSL_CONN_EOF) {
    _tlsReady = false;
  }
  return 0;
}

int EthTlsClient::peek() {
  if (_peek >= 0) return _peek;
  uint8_t b;
  if (read(&b, 1) != 1) return -1;
  _peek = b;
  return b;
}
