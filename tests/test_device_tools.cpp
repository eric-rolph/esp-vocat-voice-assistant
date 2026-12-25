// Host unit tests for device_tools.hpp: volume/brightness clamping, fur coat parsing,
// duration formatting, and fixed-capacity countdown timer queue.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>

#include "device_tools.hpp"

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

    assert(parse_coat_name("rainbow") == -1);
    assert(parse_coat_name("") == -1);

    assert(std::string(coat_name(0)) == "apricot");
    assert(std::string(coat_name(1)) == "midnight");
    assert(std::string(coat_name(2)) == "blossom");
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

int main()
{
    test_compute_percent();
    test_coat_names();
    test_format_duration_sec();
    test_countdown_timer_queue();
    std::puts("All device tools tests passed");
    return 0;
}
