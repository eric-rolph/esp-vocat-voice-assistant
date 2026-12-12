#include <cassert>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>

#include "realtime_protocol_utils.hpp"

using esp_brookesia::agent::WsFrameFeedResult;
using esp_brookesia::agent::WsTextFrameAccumulator;
using esp_brookesia::agent::compute_playback_timer_delay_ms;
using esp_brookesia::agent::ms_to_us_saturating;

static void test_ws_single_and_chunked_frames() {
  WsTextFrameAccumulator acc(64);

  // Single complete text frame
  assert(acc.feed(0x01, "{\"type\":\"session.created\"}", 26, 0, 26, true) ==
         WsFrameFeedResult::Complete);
  assert(acc.payload() == "{\"type\":\"session.created\"}");
  acc.clear_payload();

  // Single frame split across two callbacks via payload_offset
  assert(acc.feed(0x01, "{\"type\":\"", 9, 0, 24, true) == WsFrameFeedResult::Incomplete);
  assert(acc.is_receiving());
  assert(acc.feed(0x01, "response.done\"}", 15, 9, 24, true) == WsFrameFeedResult::Complete);
  assert(acc.payload() == "{\"type\":\"response.done\"}");
  assert(!acc.is_receiving());
  acc.clear_payload();
}

static void test_ws_rfc6455_fragmented_message() {
  WsTextFrameAccumulator acc(64);

  // Fragment 1 (fin=false)
  assert(acc.feed(0x01, "{\"delta\":\"AQ", 12, 0, 12, false) == WsFrameFeedResult::Incomplete);
  // Interleaved ping control frame (0x09) does not reset text reassembly
  assert(acc.feed(0x09, "ping", 4, 0, 4, true) == WsFrameFeedResult::Ignored);
  // Continuation fragment (op_code=0x00, fin=true)
  assert(acc.feed(0x00, "ID\"}", 4, 0, 4, true) == WsFrameFeedResult::Complete);
  assert(acc.payload() == "{\"delta\":\"AQID\"}");
  acc.clear_payload();
}

static void test_ws_oversized_multichunk_drop_and_recovery() {
  WsTextFrameAccumulator acc(16);

  // Exact boundary (16 bytes) succeeds
  assert(acc.feed(0x01, "1234567890123456", 16, 0, 16, true) == WsFrameFeedResult::Complete);
  assert(acc.payload() == "1234567890123456");
  acc.clear_payload();

  // Regression test: oversized op_code=0x01 split across 3 chunks + continuation
  // Chunk 1 fits, chunk 2 triggers overflow, chunk 3 (op_code=0x01, offset>0) and
  // continuation (op_code=0x00) MUST be ignored instead of parsed as truncated JSON!
  assert(acc.feed(0x01, "1234567890", 10, 0, 24, false) == WsFrameFeedResult::Incomplete);
  assert(acc.feed(0x01, "1234567890", 10, 10, 24, false) == WsFrameFeedResult::Overflow);
  assert(!acc.is_receiving());
  assert(acc.feed(0x01, "tail", 4, 20, 24, false) == WsFrameFeedResult::Ignored);
  assert(acc.feed(0x00, "more", 4, 0, 4, true) == WsFrameFeedResult::Ignored);

  // Next fresh text frame recovers cleanly
  assert(acc.feed(0x01, "{\"ok\":true}", 11, 0, 11, true) == WsFrameFeedResult::Complete);
  assert(acc.payload() == "{\"ok\":true}");
}

static void test_ws_invalid_and_stray_frames() {
  WsTextFrameAccumulator acc(32);

  // Stray continuation and binary frames ignored
  assert(acc.feed(0x00, "stray", 5, 0, 5, true) == WsFrameFeedResult::Ignored);
  assert(acc.feed(0x02, "\x01\x02", 2, 0, 2, true) == WsFrameFeedResult::Ignored);

  // Negative lengths and NULL data_ptr safely ignored
  assert(acc.feed(0x01, "abc", -1, 0, 3, true) == WsFrameFeedResult::Ignored);
  assert(acc.feed(0x01, nullptr, 3, 0, 3, true) == WsFrameFeedResult::Ignored);

  // payload_offset > payload_len resets active state and returns Ignored
  assert(acc.feed(0x01, "part", 4, 0, 8, false) == WsFrameFeedResult::Incomplete);
  assert(acc.feed(0x01, "x", 1, 9, 8, true) == WsFrameFeedResult::Ignored);
  assert(!acc.is_receiving() && acc.payload().empty());

  // data_len > payload_len - payload_offset resets active state and returns Ignored
  assert(acc.feed(0x01, "part", 4, 0, 6, true) == WsFrameFeedResult::Incomplete);
  assert(acc.feed(0x01, "123", 3, 4, 6, true) == WsFrameFeedResult::Ignored);
  assert(!acc.is_receiving() && acc.payload().empty());

  // Mismatched chunk offset on op_code 0x01 resets state and drops subsequent frames
  assert(acc.feed(0x01, "abc", 3, 0, 8, true) == WsFrameFeedResult::Incomplete);
  assert(acc.feed(0x01, "def", 3, 5, 8, true) == WsFrameFeedResult::Ignored);
  assert(!acc.is_receiving() && acc.payload().empty());
  assert(acc.feed(0x00, "rest", 4, 0, 4, true) == WsFrameFeedResult::Ignored);

  // Malformed control frame must NOT disrupt an active text message
  assert(acc.feed(0x01, "hello", 5, 0, 5, false) == WsFrameFeedResult::Incomplete);
  assert(acc.feed(0x09, nullptr, -1, 5, 2, true) == WsFrameFeedResult::Ignored);
  assert(acc.feed(0x0A, nullptr, 4, 0, 4, true) == WsFrameFeedResult::Ignored);
  assert(acc.is_receiving() && acc.payload() == "hello");
  assert(acc.feed(0x00, "_world", 6, 0, 6, true) == WsFrameFeedResult::Complete);
  assert(acc.payload() == "hello_world");
  acc.clear_payload();

  // Empty complete text frames (data_len == 0, payload_len == 0, fin == true)
  assert(acc.feed(0x01, "", 0, 0, 0, true) == WsFrameFeedResult::Complete);
  assert(acc.payload().empty());
  assert(!acc.is_receiving());
  assert(acc.feed(0x01, nullptr, 0, 0, 0, true) == WsFrameFeedResult::Complete);
  assert(acc.payload().empty());
  assert(!acc.is_receiving());

  // Reset clears in-flight frame so subsequent continuation is ignored
  assert(acc.feed(0x01, "partial", 7, 0, 14, false) == WsFrameFeedResult::Incomplete);
  acc.reset();
  assert(acc.feed(0x00, "rest", 4, 0, 4, true) == WsFrameFeedResult::Ignored);
}

static void test_playback_timer_delay() {
  // 24 kHz * 2 bytes/sample = 48,000 bytes/sec => 96,000 bytes == 2000 ms
  assert(compute_playback_timer_delay_ms(96000, 24000, 2, 1000, 1500, 500) == 2000);

  // Already elapsed beyond audio duration -> returns padding only
  assert(compute_playback_timer_delay_ms(48000, 24000, 2, 1000, 3000, 500) == 500);

  // Clock skew (current < start) -> elapsed treated as 0
  assert(compute_playback_timer_delay_ms(48000, 24000, 2, 5000, 1000, 500) == 1500);

  // Division-by-zero protection
  assert(compute_playback_timer_delay_ms(48000, 0, 2, 1000, 1000, 500) == 500);
  assert(compute_playback_timer_delay_ms(48000, 24000, 0, 1000, 1000, 500) == 500);

  // Overflow protection near UINT64_MAX (must not wrap around under UBSan)
  const uint64_t huge = (std::numeric_limits<uint64_t>::max)() / 2ULL;
  uint64_t delay = compute_playback_timer_delay_ms(huge, 24000, 2, 0, 0, 500);
  assert(delay > 1000000ULL);

  // Regression: rem_bytes * 1000ULL > UINT64_MAX must not overflow uint64_t
  // sample_rate_hz = 1e9, bytes_per_sample = 2e7 => bytes_per_sec = 2e16
  // total_audio_bytes = 1.9e16 => 950 ms + 500 ms padding = 1450 ms
  assert(compute_playback_timer_delay_ms(19000000000000000ULL, 1000000000U, 20000000U,
                                         0ULL, 0ULL, 500ULL) == 1450ULL);

  // Extreme uint32_t * uint32_t bytes_per_sec boundary: (bytes_per_sec - 1) => 999 ms + padding
  const uint32_t max_u32 = (std::numeric_limits<uint32_t>::max)();
  const uint64_t max_bps = static_cast<uint64_t>(max_u32) * static_cast<uint64_t>(max_u32);
  assert(compute_playback_timer_delay_ms(max_bps - 1ULL, max_u32, max_u32, 0ULL, 0ULL, 500ULL) ==
         1499ULL);
}

static void test_ms_to_us_saturating() {
  constexpr uint64_t kMaxU64 = (std::numeric_limits<uint64_t>::max)();
  constexpr uint64_t kMaxMs = kMaxU64 / 1000ULL;

  // Normal inputs
  assert(ms_to_us_saturating(0ULL) == 0ULL);
  assert(ms_to_us_saturating(1ULL) == 1000ULL);
  assert(ms_to_us_saturating(1500ULL) == 1500000ULL);

  // Boundary: kMaxMs - 1 multiplies cleanly; kMaxMs and above saturate to UINT64_MAX
  assert(ms_to_us_saturating(kMaxMs - 1ULL) == (kMaxMs - 1ULL) * 1000ULL);
  assert(ms_to_us_saturating(kMaxMs) == kMaxU64);
  assert(ms_to_us_saturating(kMaxMs + 1ULL) == kMaxU64);
  assert(ms_to_us_saturating(kMaxU64) == kMaxU64);
}

int main() {
  test_ws_single_and_chunked_frames();
  test_ws_rfc6455_fragmented_message();
  test_ws_oversized_multichunk_drop_and_recovery();
  test_ws_invalid_and_stray_frames();
  test_playback_timer_delay();
  test_ms_to_us_saturating();

  std::cout << "C++ realtime protocol host unit tests passed!\n";
  return 0;
}
