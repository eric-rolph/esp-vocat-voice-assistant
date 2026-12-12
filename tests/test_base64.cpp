#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>
#include "Arduino.h"
#include "base64.h"

static void test_round_trip_lengths_and_all_bytes() {
  // Empty input
  assert(base64::encode(nullptr, 0) == "");
  assert(base64::encode(nullptr, 5) == "");
  assert(base64::decode("", nullptr, 0) == 0);

  // Known PCM16-like binary audio frame
  const uint8_t sample[] = {0x00, 0x7F, 0x80, 0xFF, 0x12, 0x34, 0xAB, 0xCD, 0xEF, 0x01};
  String enc = base64::encode(sample, sizeof(sample));
  assert(enc == "AH+A/xI0q83vAQ==");

  uint8_t out[512] = {};
  int decLen = base64::decode(enc, out, sizeof(out));
  assert(decLen == static_cast<int>(sizeof(sample)));
  assert(std::memcmp(sample, out, sizeof(sample)) == 0);

  // Exact-fit output buffer succeeds; 1 byte short fails
  assert(base64::decode(enc, out, sizeof(sample)) == static_cast<int>(sizeof(sample)));
  assert(base64::decode(enc, out, sizeof(sample) - 1) == -1);

  // Round-trip lengths 1, 2, 3, 4 (all padding cases: ==, =, none) and all 256 byte values
  std::vector<uint8_t> all_bytes(256);
  for (size_t i = 0; i < 256; i++) {
    all_bytes[i] = static_cast<uint8_t>(i);
  }
  const size_t lengths[] = {1, 2, 3, 4, 5, 255, 256};
  for (size_t n : lengths) {
    String e = base64::encode(all_bytes.data(), n);
    assert(e.length() % 4 == 0);
    assert(base64::decodeLength(e) == n);
    int got = base64::decode(e, out, sizeof(out));
    assert(got == static_cast<int>(n));
    assert(std::memcmp(all_bytes.data(), out, n) == 0);
  }
}

static void test_reject_invalid_chars_and_embedded_nul() {
  uint8_t out[32] = {};

  // Non-base64 characters
  assert(base64::decode("AB!D", out, sizeof(out)) == -1);
  assert(base64::decode("AB D", out, sizeof(out)) == -1);
  assert(base64::decode("AB\nD", out, sizeof(out)) == -1);
  assert(base64::decode("AB-D", out, sizeof(out)) == -1);
  assert(base64::decode("AB_D", out, sizeof(out)) == -1);

  // Embedded NUL bytes (regression test for strchr(table, '\0') footgun)
  String nul4(4, '\0');
  assert(base64::decode(nul4, out, sizeof(out)) == -1);
  String midNul("AB\0D", 4);
  assert(base64::decode(midNul, out, sizeof(out)) == -1);
}

static void test_reject_truncated_and_invalid_padding() {
  uint8_t out[32] = {};

  // Truncated inputs (length not divisible by 4)
  assert(base64::decode("A", out, sizeof(out)) == -1);
  assert(base64::decode("AB", out, sizeof(out)) == -1);
  assert(base64::decode("ABC", out, sizeof(out)) == -1);
  assert(base64::decode("AAAAA", out, sizeof(out)) == -1);

  // Misplaced or excessive '=' padding
  assert(base64::decodeLength("====") == 0);
  assert(base64::decodeLength("A===") == 0);
  assert(base64::decodeLength("=AAA") == 0);
  assert(base64::decodeLength("AA==AAAA") == 0);
  assert(base64::decode("====", out, sizeof(out)) == -1);
  assert(base64::decode("A===", out, sizeof(out)) == -1);
  assert(base64::decode("=AAA", out, sizeof(out)) == -1);
  assert(base64::decode("A=AA", out, sizeof(out)) == -1);
  assert(base64::decode("AA=A", out, sizeof(out)) == -1);
  assert(base64::decode("A==A", out, sizeof(out)) == -1);
  assert(base64::decode("AA==AAAA", out, sizeof(out)) == -1);
  assert(base64::decode("AAA=AAAA", out, sizeof(out)) == -1);

  // Non-canonical RFC 4648 §3.5 unused padding bits must be rejected
  assert(base64::decode("AB==", out, sizeof(out)) == -1);
  assert(base64::decode("AAB=", out, sizeof(out)) == -1);

  // Valid canonical padded encodings must succeed
  assert(base64::decodeLength("AA==") == 1);
  assert(base64::decode("AA==", out, sizeof(out)) == 1);
  assert(out[0] == 0x00);

  assert(base64::decodeLength("AAA=") == 2);
  assert(base64::decode("AAA=", out, sizeof(out)) == 2);
  assert(out[0] == 0x00 && out[1] == 0x00);

  // encode() length overflow guard returns empty String without dereferencing
  const uint8_t dummy = 0x42;
  assert(base64::encode(&dummy, (SIZE_MAX / 4) * 3 + 1) == "");
}

static void test_reject_null_and_undersized_output() {
  uint8_t out[32] = {};
  assert(base64::decode("AQID", nullptr, 32) == -1);
  assert(base64::decode("AQID", out, 0) == -1);
  assert(base64::decode("AQID", out, 2) == -1);
}

int main() {
  test_round_trip_lengths_and_all_bytes();
  test_reject_invalid_chars_and_embedded_nul();
  test_reject_truncated_and_invalid_padding();
  test_reject_null_and_undersized_output();

  std::cout << "C++ base64 audio framing tests passed!\n";
  return 0;
}
