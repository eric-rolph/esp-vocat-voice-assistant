// Host unit tests for device_tools.hpp: volume/brightness clamping, fur coat parsing,
// duration formatting, and fixed-capacity countdown timer queue.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>

#include <cmath>
#include <vector>

#include "device_tools.hpp"
#include "sound_chime.hpp"
#include "wake_word.hpp"

using namespace esp_brookesia::agent::device_tools;

static void test_compute_percent()
{
    assert(compute_percent(50, true, 85, false, 0) == 85);
    assert(compute_percent(50, true, 150, false, 0) == 100);
    assert(compute_percent(50, true, -20, false, 0) == 0);
    assert(compute_percent(50, true, 40, true, 10) == 40);  // level wins over delta
    assert(compute_percent(50, false, 0, true, 25) == 75);
    assert(compute_percent(50, false, 0, true, -60, 10, 100) == 10);
    assert(compute_percent(95, false, 0, true, 20, 0, 100) == 100);
    assert(compute_percent(120, false, 0, false, 0, 0, 100) == 100);
    assert(compute_percent(-5, false, 0, false, 0, 0, 100) == 0);
}

static void test_coat_names()
{
    assert(parse_coat_name("apricot") == 0);
    assert(parse_coat_name("ORANGE") == 0);
    assert(parse_coat_name(" ginger ") == 0);
    assert(parse_coat_name("peach") == 0);
    assert(parse_coat_name("default") == 0);

    assert(parse_coat_name("midnight") == 1);
    assert(parse_coat_name("Black") == 1);
    assert(parse_coat_name("dark") == 1);
    assert(parse_coat_name("night") == 1);
    assert(parse_coat_name("blue") == 1);

    assert(parse_coat_name("blossom") == 2);
    assert(parse_coat_name("Pink") == 2);
    assert(parse_coat_name("sakura") == 2);
    assert(parse_coat_name("rose") == 2);
    assert(parse_coat_name("pastel") == 2);

    assert(parse_coat_name("snow") == 3);
    assert(parse_coat_name("white") == 3);
    assert(parse_coat_name("frost") == 3);

    assert(parse_coat_name("mint") == 4);
    assert(parse_coat_name("Matcha") == 4);
    assert(parse_coat_name("emerald") == 4);

    assert(parse_coat_name("rainbow") == -1);
    assert(parse_coat_name("") == -1);

    assert(std::string(coat_name(0)) == "apricot");
    assert(std::string(coat_name(1)) == "midnight");
    assert(std::string(coat_name(2)) == "blossom");
    assert(std::string(coat_name(3)) == "snow");
    assert(std::string(coat_name(4)) == "mint");
    assert(std::string(coat_name(9)) == "unknown");
}

static void test_format_duration_sec()
{
    assert(format_duration_sec(0) == "0 seconds");
    assert(format_duration_sec(1) == "1 second");
    assert(format_duration_sec(5) == "5 seconds");
    assert(format_duration_sec(60) == "1 minute");
    assert(format_duration_sec(150) == "2 minutes 30 seconds");
    assert(format_duration_sec(3600) == "1 hour");
    assert(format_duration_sec(3900) == "1 hour 5 minutes");
    assert(format_duration_sec(3661) == "1 hour 1 minute 1 second");
}

static void test_countdown_timer_queue()
{
    CountdownTimerQueue q;
    std::string msg;
    assert(!q.has_active());
    assert(q.active_count() == 0);
    assert(q.describe_active(0) == "none");

    // Reject zero and >24h.
    assert(!q.add(1000, 0, "bad", msg));
    assert(!q.add(1000, 86401, "too long", msg));
    assert(!q.has_active());

    // Add 4 timers (fills capacity), reject 5th.
    assert(q.add(1000, 5, "tea", msg));
    assert(msg.find("tea") != std::string::npos);
    assert(q.add(1000, 10, "", msg));  // defaults to "timer"
    assert(msg.find("\"timer\"") != std::string::npos);
    assert(q.add(1000, 20, "Pasta Water", msg));
    assert(q.add(1000, 30, "laundry", msg));
    assert(q.active_count() == 4);
    assert(!q.add(1000, 5, "overflow", msg));

    // Describe active timers.
    const std::string desc = q.describe_active(2000);
    assert(desc.find("tea (4 seconds left)") != std::string::npos);
    assert(desc.find("Pasta Water (19 seconds left)") != std::string::npos);

    // Exact deadline boundary.
    assert(q.poll_expired(5999).empty());
    auto exp1 = q.poll_expired(6000);
    assert(exp1.size() == 1 && exp1[0].label == "tea" && exp1[0].duration_sec == 5);
    assert(q.active_count() == 3);

    // Case-insensitive substring cancel.
    assert(q.cancel("pasta") == 1);
    assert(q.cancel("nonexistent") == 0);
    assert(q.active_count() == 2);

    // Cancel all remaining.
    assert(q.cancel("") == 2);
    assert(!q.has_active());
    assert(q.describe_active(7000) == "none");
}

static void test_wake_chunk_buffer()
{
    esp_brookesia::agent::WakeChunkBuffer buf(512);
    assert(buf.chunk_samples() == 512);
    assert(buf.available_samples() == 0);

    // Feed 960 samples (60 ms at 16 kHz) with 8x gain and saturation check.
    std::vector<uint8_t> pcm(960 * 2);
    for (size_t i = 0; i < 960; ++i) {
        const int16_t v = (i == 0) ? 1000 : (i == 1 ? 10000 : (i == 2 ? -10000 : 200));
        pcm[2 * i] = static_cast<uint8_t>(v & 0xFF);
        pcm[2 * i + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    }
    buf.push_pcm16_le(pcm.data(), pcm.size(), 8.0F);
    assert(buf.available_samples() == 960);

    std::vector<int16_t> chunk(512);
    assert(buf.pop_chunk(chunk.data()));
    assert(chunk[0] == 8000);
    assert(chunk[1] == 32767);
    assert(chunk[2] == -32768);
    assert(chunk[3] == 1600);
    assert(buf.available_samples() == 448);
    assert(!buf.pop_chunk(chunk.data()));

    // Second push completes next chunk cleanly.
    std::vector<uint8_t> pcm2(100 * 2, 0);
    buf.push_pcm16_le(pcm2.data(), pcm2.size(), 1.0F);
    assert(buf.available_samples() == 548);
    assert(buf.pop_chunk(chunk.data()));
    assert(buf.available_samples() == 36);

    buf.reset();
    assert(buf.available_samples() == 0);
}

static void test_idle_sleep_and_timezone()
{
    assert(clamp_idle_sleep_seconds(0) == 0);
    assert(clamp_idle_sleep_seconds(-30) == 0);
    assert(clamp_idle_sleep_seconds(5) == 15);
    assert(clamp_idle_sleep_seconds(90) == 90);
    assert(clamp_idle_sleep_seconds(9999) == 3600);

    std::string posix, label;
    assert(parse_timezone("Mountain", posix, label));
    assert(posix == "MST7MDT,M3.2.0,M11.1.0");
    assert(label.find("Denver") != std::string::npos);

    assert(parse_timezone("  tokyo  ", posix, label));
    assert(posix == "JST-9");

    assert(parse_timezone("America/New York", posix, label));
    assert(posix == "EST5EDT,M3.2.0,M11.1.0");

    assert(parse_timezone("UTC0", posix, label));
    assert(posix == "UTC0");

    assert(parse_timezone("CST-8", posix, label));
    assert(posix == "CST-8");

    assert(!parse_timezone("", posix, label));
    assert(!parse_timezone("   ", posix, label));
    assert(!parse_timezone("not a real place", posix, label));
    assert(!parse_timezone("ABC1\";rm -rf", posix, label));
}

static void test_timer_progress()
{
    CountdownTimerQueue q;
    std::string msg;
    float prog = -1.0F;
    uint32_t rem = 99;
    assert(!q.nearest_active_progress(0, prog, rem));
    assert(prog == 0.0F && rem == 0U);

    assert(q.add(1000, 20, "tea", msg));
    assert(q.add(1000, 60, "soup", msg));

    // At t=6000, tea has 15s left out of 20s -> 0.75.
    assert(q.nearest_active_progress(6000, prog, rem));
    assert(std::fabs(prog - 0.75F) < 0.01F);
    assert(rem == 15U);

    // At t=16000, tea has 5s left out of 20s -> 0.25.
    assert(q.nearest_active_progress(16000, prog, rem));
    assert(std::fabs(prog - 0.25F) < 0.01F);
    assert(rem == 5U);
}

static void test_sound_chimes()
{
    auto read_s16 = [](const std::vector<uint8_t> &buf, size_t idx) -> int16_t {
        return static_cast<int16_t>(
            static_cast<uint16_t>(buf[2 * idx]) | (static_cast<uint16_t>(buf[2 * idx + 1]) << 8)
        );
    };

    const auto wake100 = esp_brookesia::agent::sound_chime::wake_chime(100);
    const auto wake120 = esp_brookesia::agent::sound_chime::wake_chime(120);
    const auto timer120 = esp_brookesia::agent::sound_chime::timer_chime(120);

    assert(!wake100.empty() && wake100.size() % 2 == 0);
    assert(wake120.size() > wake100.size());  // pitch-compensated duration for VoicePitch(120%)
    assert(timer120.size() > wake120.size());

    // First and last samples fade cleanly near zero (no pop/click).
    assert(std::abs(read_s16(wake120, 0)) < 50);
    assert(std::abs(read_s16(wake120, wake120.size() / 2 - 1)) < 50);
    assert(std::abs(read_s16(timer120, 0)) < 50);
    assert(std::abs(read_s16(timer120, timer120.size() / 2 - 1)) < 50);

    int peak = 0;
    for (size_t i = 0; i < timer120.size() / 2; ++i) {
        peak = std::max(peak, std::abs(static_cast<int>(read_s16(timer120, i))));
    }
    assert(peak > 3000 && peak < 15000);

    const auto conf = esp_brookesia::agent::sound_chime::confirm_chime(120);
    const auto pet = esp_brookesia::agent::sound_chime::pet_chime(120);
    const auto cancel = esp_brookesia::agent::sound_chime::cancel_chime(120);
    assert(!conf.empty() && conf.size() % 2 == 0);
    assert(!pet.empty() && pet.size() > conf.size());
    assert(!cancel.empty() && cancel.size() % 2 == 0);
    assert(std::abs(read_s16(conf, 0)) < 50 && std::abs(read_s16(conf, conf.size() / 2 - 1)) < 50);
    assert(std::abs(read_s16(pet, 0)) < 50 && std::abs(read_s16(pet, pet.size() / 2 - 1)) < 50);
    assert(std::abs(read_s16(cancel, 0)) < 50 && std::abs(read_s16(cancel, cancel.size() / 2 - 1)) < 50);
    int cancel_peak = 0;
    for (size_t i = 0; i < cancel.size() / 2; ++i) {
        cancel_peak = std::max(cancel_peak, std::abs(static_cast<int>(read_s16(cancel, i))));
    }
    assert(cancel_peak > 2000 && cancel_peak < 10000);
}

static void test_memory_store_and_pitch()
{
    assert(clamp_voice_pitch(80) == 100);
    assert(clamp_voice_pitch(120) == 120);
    assert(clamp_voice_pitch(180) == 140);

    MemoryStore mem;
    std::string msg;
    assert(mem.count() == 0);
    assert(mem.list() == "none");
    assert(mem.format_for_prompt().empty());

    assert(!mem.remember("   \n\r  ", msg));
    assert(mem.remember("Favorite color is emerald green", msg));
    assert(mem.remember("favorite color is emerald green", msg));  // dedup
    assert(mem.count() == 1);
    assert(mem.remember("Has a cat named Mochi\n", msg));
    assert(mem.count() == 2);
    assert(mem.format_for_prompt().find("emerald green") != std::string::npos);

    // Roundtrip serialize/deserialize.
    const std::string packed = mem.serialize();
    MemoryStore mem2;
    mem2.deserialize(packed);
    assert(mem2.count() == 2);
    assert(mem2.list().find("Mochi") != std::string::npos);

    // Capacity eviction (max 8).
    for (int i = 0; i < 8; ++i) {
        assert(mem2.remember("Fact " + std::to_string(i), msg));
    }
    assert(mem2.count() == MemoryStore::MAX_MEMORIES);
    assert(mem2.list().find("emerald") == std::string::npos);

    // Forget substring and all.
    assert(mem2.forget("Fact 7") == 1);
    assert(mem2.count() == 7);
    assert(mem2.forget("all") == 7);
    assert(mem2.count() == 0);
}

static void test_stopwatch()
{
    Stopwatch sw;
    uint64_t t = 0;
    assert(!sw.is_running() && !sw.has_elapsed());
    assert(sw.describe(1000) == "reset");
    assert(!sw.lap(1000, t));
    assert(!sw.stop(1000, t));

    sw.start(1000);
    assert(sw.is_running() && sw.has_elapsed());
    assert(sw.elapsed_ms(3400) == 2400);
    assert(sw.lap(3400, t) && t == 2400 && sw.lap_count() == 1);
    assert(sw.describe(3400).find("2.4 seconds") != std::string::npos);
    assert(sw.describe(3400).find("1 lap") != std::string::npos);

    // Pause and resume preserves accumulated ms.
    assert(sw.stop(5000, t) && t == 4000);
    assert(!sw.is_running() && sw.has_elapsed());
    assert(sw.elapsed_ms(9000) == 4000);
    sw.start(10000);
    assert(sw.elapsed_ms(12500) == 6500);

    // Max laps cap (8).
    for (int i = 0; i < 8; ++i) {
        sw.lap(13000 + i * 100, t);
    }
    assert(sw.lap_count() == Stopwatch::MAX_LAPS);
    assert(!sw.lap(20000, t));

    sw.reset();
    assert(!sw.is_running() && !sw.has_elapsed() && sw.lap_count() == 0);
}

int main()
{
    test_compute_percent();
    test_coat_names();
    test_format_duration_sec();
    test_countdown_timer_queue();
    test_wake_chunk_buffer();
    test_idle_sleep_and_timezone();
    test_timer_progress();
    test_sound_chimes();
    test_memory_store_and_pitch();
    test_stopwatch();
    std::puts("All device tools tests passed");
    return 0;
}
