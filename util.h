// Utility helpers — hex/binary conversion, UUID normalization.

#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>

namespace util {

// Convert binary buffer to lowercase hex string (no separators).
//   bytes={0xab,0xcd,0x12} → "abcd12"
//
// NOTE: Arduino's Print.h declares `#define HEX 16` macro globally
// (untuk Serial.print(x, HEX)). Jadi local const "HEX" akan kena
// preprocessor expand → syntax error. Pakai HEX_CHARS supaya aman.
inline String hexEncode(const uint8_t* data, size_t len) {
  static const char* HEX_CHARS = "0123456789abcdef";
  String out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; i++) {
    out += HEX_CHARS[(data[i] >> 4) & 0x0f];
    out += HEX_CHARS[data[i] & 0x0f];
  }
  return out;
}

// Convert lowercase/uppercase hex string to binary. Returns number of bytes
// written (== hex.length() / 2). On odd-length or invalid char, returns 0.
inline size_t hexDecode(const String& hex, uint8_t* out, size_t maxLen) {
  if (hex.length() % 2 != 0) return 0;
  size_t outLen = hex.length() / 2;
  if (outLen > maxLen) return 0;
  for (size_t i = 0; i < outLen; i++) {
    auto h = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      if (c >= 'A' && c <= 'F') return c - 'A' + 10;
      return -1;
    };
    int hi = h(hex.charAt(i * 2));
    int lo = h(hex.charAt(i * 2 + 1));
    if (hi < 0 || lo < 0) return 0;
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return outLen;
}

// Convert NimBLE address ("AA:BB:CC:DD:EE:FF") to peripheralUuid format
// (lowercase, no separators: "aabbccddeeff"). This is the convention used
// by noble / kind3r WebSocket protocol.
//
// NOTE: takes by VALUE (not const ref) karena NimBLE-Arduino 1.4.x
// NimBLEAddress::toString() belum const. Pass-by-value copy NimBLEAddress
// kecil (1 enum + 6 byte MAC) — cheap.
inline String addrToPeripheralUuid(NimBLEAddress addr) {
  String s = String(addr.toString().c_str());
  s.replace(":", "");
  s.toLowerCase();
  return s;
}

// Convert peripheralUuid back to NimBLEAddress. We assume "public" address
// type unless caller knows better — TTLock locks use random static
// addresses, but NimBLE handles this transparently on connect.
inline NimBLEAddress peripheralUuidToAddr(const String& uuid, uint8_t addrType = BLE_ADDR_RANDOM) {
  // Insert colons every 2 hex chars: aabbccddeeff → AA:BB:CC:DD:EE:FF
  String mac;
  mac.reserve(17);
  for (size_t i = 0; i < uuid.length(); i++) {
    if (i > 0 && i % 2 == 0) mac += ':';
    mac += (char)toupper(uuid.charAt(i));
  }
  return NimBLEAddress(mac.c_str(), addrType);
}

// Normalize a UUID string to the "short" form noble/kind3r protocol uses:
//   - 16-bit UUID:   → "1910"   (4 chars, no 0x prefix)
//   - 32-bit UUID:   → "12345678" (8 chars)
//   - 128-bit UUID:  → full 32-char lowercase no-dash form
//
// Variasi input yang HARUS di-handle dengan benar (semua → "1910"):
//   "0x1910"                                       ← NimBLE-Arduino default!
//   "1910"
//   "00001910"
//   "0x00001910"
//   "00001910-0000-1000-8000-00805f9b34fb"
//   "0000191000001000800000805f9b34fb"
//   plus uppercase variants
//
// CRITICAL: NimBLE-Arduino's NimBLEUUID::toString() pakai underlying NimBLE
// host's `ble_uuid_to_str()` yang OUTPUT format "0xXXXX" untuk 16-bit UUID
// (lihat NimBLE_Host docs). Tanpa strip "0x", SDK ttlock-sdk-js akan lookup
// `services.get("0x1910")` yang ngga ada (SDK pakai key "1910") → subscribe
// gagal silently → "Lock connect failed".
inline String shortenUuid(const String& uuid) {
  String s;
  s.reserve(uuid.length());
  for (size_t i = 0; i < uuid.length(); i++) {
    char c = uuid.charAt(i);
    if (c == '-') continue;
    s += (char)tolower(c);
  }
  // Strip "0x" prefix kalau ada (NimBLE-Arduino default untuk 16/32-bit).
  if (s.length() >= 2 && s.charAt(0) == '0' && s.charAt(1) == 'x') {
    s = s.substring(2);
  }
  // Bluetooth Base UUID variant: xxxxxxxx-0000-1000-8000-00805f9b34fb
  // (after dash-strip: xxxxxxxx00001000800000805f9b34fb)
  if (s.length() == 32 && s.endsWith("00001000800000805f9b34fb")) {
    String prefix = s.substring(0, 8);
    if (prefix.startsWith("0000")) {
      return prefix.substring(4); // "00001910" → "1910" (16-bit short)
    }
    return prefix; // 32-bit short (8 chars)
  }
  // 16-bit short tapi padded jadi 8 (e.g. "00001910") → strip leading 0000
  if (s.length() == 8 && s.startsWith("0000")) {
    return s.substring(4);
  }
  return s; // sudah "1910" (4-char), atau full 128-bit non-base
}

// NimBLEUUID from a "short" string — handles 4-char (16-bit), 8-char (32-bit),
// and 32-char (128-bit no-dash) forms used by noble.
inline NimBLEUUID uuidFromShort(const String& s) {
  if (s.length() == 4) {
    // 16-bit UUID, e.g. "1910"
    char* end;
    uint16_t val = (uint16_t)strtoul(s.c_str(), &end, 16);
    return NimBLEUUID((uint16_t)val);
  }
  if (s.length() == 8) {
    char* end;
    uint32_t val = (uint32_t)strtoul(s.c_str(), &end, 16);
    return NimBLEUUID((uint32_t)val);
  }
  // 128-bit form: reconstruct with dashes
  if (s.length() == 32) {
    String dashed;
    dashed.reserve(36);
    dashed += s.substring(0, 8);  dashed += '-';
    dashed += s.substring(8, 12); dashed += '-';
    dashed += s.substring(12, 16); dashed += '-';
    dashed += s.substring(16, 20); dashed += '-';
    dashed += s.substring(20, 32);
    return NimBLEUUID(dashed.c_str());
  }
  // Fallback: try as-is (NimBLE will fail gracefully if bad).
  return NimBLEUUID(s.c_str());
}

} // namespace util
