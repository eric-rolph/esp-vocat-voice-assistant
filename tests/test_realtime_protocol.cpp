#include <cassert>
#include <cstdint>
#include <iostream>
#include <limits>
#include <string>

#include "realtime_protocol_utils.hpp"

using esp_brookesia::agent::PlaybackWatchdog;
using esp_brookesia::agent::WsFrameFeedResult;
using esp_brookesia::agent::WsTextFrameAccumulator;
using esp_brookesia::agent::compute_base64_decode_buf_size;
using esp_brookesia::agent::compute_playback_timer_delay_ms;
using esp_brookesia::agent::is_fatal_openai_error;
using esp_brookesia::agent::is_fatal_ws_handshake_status;
using esp_brookesia::agent::mic_layout_has_reference_channel;
using esp_brookesia::agent::ms_to_us_saturating;
using esp_brookesia::agent::should_drop_mic_while_speaking;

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

static void test_decode_buffer_sizing() {
  // 128 KB JSON accumulator requires >= 98,304 decoded bytes
  constexpr size_t kMaxJson = 128U * 1024U;
  constexpr size_t kDecodeBuf = compute_base64_decode_buf_size(kMaxJson);
  assert(kDecodeBuf >= 98304U);
  assert(kDecodeBuf == 98560U);

  // Non-multiple-of-4 size rounds accurately plus padding
  assert(compute_base64_decode_buf_size(5U, 0U) == 3U);
  assert(compute_base64_decode_buf_size(7U, 16U) == 21U);
}

static void test_playback_watchdog_normal_and_overlap() {
  PlaybackWatchdog wd(PlaybackWatchdog::Config{24000, 2, 500ULL, 2000ULL});

  // Response 1: 48,000 bytes (1000 ms) received at t=1000
  auto d1 = wd.on_audio_delta(48000, 1000ULL, "resp_1");
  assert(d1.started_speaking && d1.new_generation);
  assert(d1.generation == 1);
  assert(d1.watchdog_delay_ms == 2000ULL);
  assert(wd.is_speaking());

  // Subsequent delta in same response does not start a new generation
  auto d1b = wd.on_audio_delta(48000, 1500ULL, "resp_1");
  assert(!d1b.started_speaking && !d1b.new_generation);
  assert(d1b.generation == 1);
  assert(wd.total_audio_bytes() == 96000ULL); // 2000 ms total

  // response.done at t=1500 -> remaining 1500 ms + 500 ms padding = 2000 ms (deadline t=3500)
  auto done1 = wd.on_response_done(1500ULL, "resp_1");
  assert(done1.should_schedule_timer);
  assert(done1.generation == 1);
  assert(done1.timer_delay_ms == 2000ULL);
  assert(wd.timer_deadline_ms() == 3500ULL);

  // Response 2 arrives at t=2000 BEFORE Response 1's timer fires!
  // At t=2000, 1000 ms of Response 1 played (48,000 bytes), 48,000 bytes remain.
  // Adding 48,000 bytes for Response 2 -> 96,000 bytes remaining from t=2000.
  auto d2 = wd.on_audio_delta(48000, 2000ULL, "resp_2");
  assert(!d2.started_speaking);
  assert(d2.new_generation);
  assert(d2.generation == 2);
  assert(wd.total_audio_bytes() == 96000ULL);

  // Stale Response 1 timer callback firing at t=3500 must NOT reset speaking
  auto eval_stale_gen = wd.evaluate_timer_for_generation(1, 3500ULL);
  assert(eval_stale_gen.action == PlaybackWatchdog::TimerOutcome::Action::Ignore);
  // Early callback before gen2 deadline (t=4000) is also ignored
  auto eval_early = wd.evaluate_timer(3500ULL);
  assert(eval_early.action == PlaybackWatchdog::TimerOutcome::Action::Ignore);
  assert(wd.is_speaking());

  // Stale response.done for resp_1 must be ignored during resp_2
  auto stale_done = wd.on_response_done(2100ULL, "resp_1");
  assert(!stale_done.should_schedule_timer);

  // Response 2 finishes at t=2500 -> remaining 1500 ms + 500 ms pad = 2000 ms (deadline t=4500)
  auto done2 = wd.on_response_done(2500ULL, "resp_2");
  assert(done2.should_schedule_timer);
  assert(done2.generation == 2);
  assert(done2.timer_delay_ms == 2000ULL);

  // At t=4500, timer triggers clean reset
  auto eval_done = wd.evaluate_timer_for_generation(2, 4500ULL);
  assert(eval_done.action == PlaybackWatchdog::TimerOutcome::Action::ResetSpeaking);
  assert(!eval_done.watchdog_expired);
  assert(!wd.is_speaking());
}

static void test_playback_watchdog_lost_response_done_and_bargein() {
  PlaybackWatchdog wd(PlaybackWatchdog::Config{24000, 2, 500ULL, 2000ULL});

  // Case 1: response.done lost after normal short stream
  assert(wd.on_audio_delta(24000, 1000ULL, "resp_lost").started_speaking); // 500ms audio
  assert(wd.on_audio_delta(24000, 2500ULL, "resp_lost").generation == 1);  // another 500ms at t=2500

  // Initial watchdog deadline was t=3000; at t=3000 only 500ms idle elapsed -> rearm 1500ms
  auto r1 = wd.evaluate_timer(3000ULL);
  assert(r1.action == PlaybackWatchdog::TimerOutcome::Action::Rearm);
  assert(r1.delay_ms == 1500ULL);
  assert(wd.is_speaking());

  // At t=4500 (2000ms idle since last delta, audio drained) -> watchdog expires!
  auto r2 = wd.evaluate_timer(4500ULL);
  assert(r2.action == PlaybackWatchdog::TimerOutcome::Action::ResetSpeaking);
  assert(r2.watchdog_expired);
  assert(!wd.is_speaking());

  // Case 2: Large burst (5000ms delivered in 500ms) with lost response.done
  assert(wd.on_audio_delta(240000, 10000ULL, "resp_burst").started_speaking);
  // Watchdog checks at t=12000: 2000ms idle elapsed, but 3000ms audio + 500ms pad remains!
  auto r3 = wd.evaluate_timer(12000ULL);
  assert(r3.action == PlaybackWatchdog::TimerOutcome::Action::Rearm);
  assert(r3.delay_ms == 3500ULL);
  // At t=15500: audio drained + idle satisfied -> resets
  auto r4 = wd.evaluate_timer(15500ULL);
  assert(r4.action == PlaybackWatchdog::TimerOutcome::Action::ResetSpeaking);
  assert(r4.watchdog_expired);

  // Case 3: Barge-in resets speaking and ignores subsequent stale response.done
  assert(wd.on_audio_delta(48000, 20000ULL, "resp_barge").started_speaking);
  wd.reset();
  assert(!wd.is_speaking());
  assert(!wd.on_response_done(20100ULL, "resp_barge").should_schedule_timer);
  assert(wd.evaluate_timer(25000ULL).action == PlaybackWatchdog::TimerOutcome::Action::Ignore);
}

static void test_fatal_error_classification() {
  assert(is_fatal_openai_error("authentication_error", ""));
  assert(is_fatal_openai_error("permission_error", ""));
  assert(is_fatal_openai_error("insufficient_quota", ""));
  assert(is_fatal_openai_error("invalid_request_error", "invalid_api_key"));
  assert(is_fatal_openai_error("invalid_request_error", "model_not_found"));
  assert(is_fatal_openai_error("invalid_request_error", "billing_hard_limit_reached"));
  assert(is_fatal_openai_error(
      "invalid_request_error", "",
      "The model 'gpt-realtime-1.5' does not exist or you do not have access to it."));
  assert(is_fatal_openai_error("", "", "Incorrect API key provided"));

  // Retryable / turn-level errors must NOT stop the client permanently
  assert(!is_fatal_openai_error("server_error", "internal_error", "Temporary failure"));
  assert(!is_fatal_openai_error("rate_limit_error", "rate_limit_exceeded", "Slow down"));
  assert(!is_fatal_openai_error("invalid_request_error", "conversation_already_has_active_response"));
  assert(!is_fatal_openai_error("invalid_request_error", "input_audio_buffer_commit_empty"));

  // HTTP handshake status checks
  assert(is_fatal_ws_handshake_status(401));
  assert(is_fatal_ws_handshake_status(403));
  assert(is_fatal_ws_handshake_status(404));
  assert(!is_fatal_ws_handshake_status(0));
  assert(!is_fatal_ws_handshake_status(429));
  assert(!is_fatal_ws_handshake_status(502));
  assert(!is_fatal_ws_handshake_status(503));
}

static void test_aec_and_bargein_mic_gating() {
  assert(mic_layout_has_reference_channel("RMNN"));
  assert(mic_layout_has_reference_channel("MR"));
  assert(mic_layout_has_reference_channel("r"));
  assert(!mic_layout_has_reference_channel("M"));
  assert(!mic_layout_has_reference_channel("MN"));
  assert(!mic_layout_has_reference_channel(""));

  // Not speaking -> never drop mic frames
  assert(!should_drop_mic_while_speaking(false, false, false));
  assert(!should_drop_mic_while_speaking(false, true, true));

  // Speaking with hardware AEC active AND barge-in enabled -> stream mic for server VAD barge-in
  assert(!should_drop_mic_while_speaking(true, true, true));

  // Speaking without hardware AEC OR with barge-in disabled -> drop mic to avoid feedback
  assert(should_drop_mic_while_speaking(true, true, false));
  assert(should_drop_mic_while_speaking(true, false, true));
  assert(should_drop_mic_while_speaking(true, false, false));
}

static void test_speech_reminder() {
  esp_brookesia::agent::SpeechReminder reminder;
  // A spoken answer needs no reminder
  assert(!reminder.should_ask(false, true));
  assert(!reminder.should_ask(true, true));

  // Only a feeling: ask twice, then give up
  assert(reminder.should_ask(true, false));
  assert(reminder.should_ask(true, false));
  assert(!reminder.should_ask(true, false));
  assert(!reminder.should_ask(true, false));

  // The person speaks again: the next answers are asked for, however often the last ones were interrupted
  for (int turn = 0; turn < 10; turn++) {
    reminder.person_spoke();
    assert(reminder.should_ask(true, false));
  }

  // A spoken answer starts from zero as well
  assert(!reminder.should_ask(false, true));
  assert(reminder.should_ask(true, false));
  assert(reminder.should_ask(true, false));
}

static void test_idle_sleep_timer() {
  esp_brookesia::agent::IdleSleepTimer timer(0);
  timer.arm(1000);
  assert(!timer.is_armed());
  assert(!timer.poll_should_sleep(100000, false));

  timer.set_timeout_ms(90000);
  timer.arm(1000);
  assert(timer.is_armed());
  assert(!timer.is_sleep_requested());

  // Stays awake right before deadline, triggers once at deadline, then latches.
  assert(!timer.poll_should_sleep(90999, false));
  assert(timer.poll_should_sleep(91000, false));
  assert(timer.is_sleep_requested());
  assert(!timer.poll_should_sleep(150000, false));

  // Re-arm starts a fresh cycle; note_activity resets the countdown.
  timer.arm(100000);
  assert(!timer.poll_should_sleep(160000, false));
  timer.note_activity(160000);
  assert(!timer.poll_should_sleep(249999, false));
  assert(timer.poll_should_sleep(250000, false));

  // Busy (user or assistant speaking) prevents sleep and advances the baseline.
  timer.arm(200000);
  assert(!timer.poll_should_sleep(320000, true));
  assert(!timer.poll_should_sleep(409999, false));
  assert(timer.poll_should_sleep(410000, false));

  // Disarm stops triggering and ignores note_activity (e.g. session.updated on reconnect while asleep).
  timer.arm(500000);
  timer.disarm();
  assert(!timer.is_armed());
  timer.note_activity(500100);
  assert(!timer.poll_should_sleep(900000, false));

  // Clearing busy after a disconnect mid-speech lets the full timeout elapse and fire cleanly once.
  timer.arm(600000);
  assert(!timer.poll_should_sleep(650000, true));
  assert(!timer.poll_should_sleep(739999, false));
  assert(timer.poll_should_sleep(740000, false));
  assert(!timer.poll_should_sleep(800000, false));

  // Clock skew (now_ms < last_activity_ms) returns false without underflow.
  timer.arm(50000);
  assert(!timer.poll_should_sleep(1000, false));
}

void test_response_stream_tracker() {
  esp_brookesia::agent::ResponseStreamTracker tracker;
  assert(!tracker.is_streaming());
  assert(!tracker.consume_cancel_on_barge_in());

  // Streaming starts on first delta; barge-in cancels once and drops stale deltas from same response_id.
  assert(tracker.on_audio_delta("resp_1"));
  assert(tracker.is_streaming());
  assert(tracker.consume_cancel_on_barge_in());
  assert(!tracker.is_streaming());
  assert(!tracker.consume_cancel_on_barge_in());
  assert(!tracker.on_audio_delta("resp_1"));

  // Next response_id is accepted cleanly.
  assert(tracker.on_audio_delta("resp_2"));
  assert(tracker.is_streaming());
  tracker.on_stream_finished("resp_2");
  assert(!tracker.is_streaming());
  assert(!tracker.consume_cancel_on_barge_in());

  // Server speech_started marks active response cancelled and blocks duplicate cancel.
  assert(tracker.on_audio_delta("resp_3"));
  tracker.on_speech_started();
  assert(!tracker.is_streaming());
  assert(!tracker.consume_cancel_on_barge_in());
  assert(!tracker.on_audio_delta("resp_3"));

  // Reset allows reuse from a clean state.
  tracker.reset();
  assert(tracker.on_audio_delta("resp_3"));
}

int main() {
  test_ws_single_and_chunked_frames();
  test_ws_rfc6455_fragmented_message();
  test_ws_oversized_multichunk_drop_and_recovery();
  test_ws_invalid_and_stray_frames();
  test_playback_timer_delay();
  test_ms_to_us_saturating();
  test_decode_buffer_sizing();
  test_playback_watchdog_normal_and_overlap();
  test_playback_watchdog_lost_response_done_and_bargein();
  test_fatal_error_classification();
  test_aec_and_bargein_mic_gating();
  test_speech_reminder();
  test_idle_sleep_timer();
  test_response_stream_tracker();

  std::cout << "C++ realtime protocol host unit tests passed!\n";
  return 0;
}
