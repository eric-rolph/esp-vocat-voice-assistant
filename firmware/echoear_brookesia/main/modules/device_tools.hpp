// Pure C++ helpers for EchoEar voice-controlled device tools (volume, brightness, fur coat,
// countdown timers). Header-only without hardware dependencies so it is unit-tested under ASan/UBSan.
#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace esp_brookesia::agent::device_tools {

namespace detail {

inline bool iequals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

inline bool icontains(std::string_view haystack, std::string_view needle)
{
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    for (size_t i = 0; i <= haystack.size() - needle.size(); ++i) {
        if (iequals(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

} // namespace detail

inline int compute_percent(
    int current,
    bool has_level,
    int level,
    bool has_delta,
    int delta,
    int min_val = 0,
    int max_val = 100
)
{
    if (has_level) {
        return std::clamp(level, min_val, max_val);
    }
    if (has_delta) {
        return std::clamp(current + delta, min_val, max_val);
    }
    return std::clamp(current, min_val, max_val);
}

inline int clamp_idle_sleep_seconds(int seconds)
{
    if (seconds <= 0) {
        return 0;
    }
    return std::clamp(seconds, 15, 3600);
}

inline int clamp_voice_pitch(int percent)
{
    return std::clamp(percent, 100, 140);
}

inline bool parse_timezone(std::string_view input, std::string &posix_tz, std::string &label)
{
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) {
        input.remove_prefix(1);
    }
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) {
        input.remove_suffix(1);
    }
    if (input.empty()) {
        return false;
    }

    struct TzEntry {
        const char *alias;
        const char *posix;
        const char *label;
    };
    static constexpr TzEntry ENTRIES[] = {
        {"pacific", "PST8PDT,M3.2.0,M11.1.0", "America/Los_Angeles (Pacific)"},
        {"pst", "PST8PDT,M3.2.0,M11.1.0", "America/Los_Angeles (Pacific)"},
        {"pdt", "PST8PDT,M3.2.0,M11.1.0", "America/Los_Angeles (Pacific)"},
        {"los angeles", "PST8PDT,M3.2.0,M11.1.0", "America/Los_Angeles (Pacific)"},
        {"los_angeles", "PST8PDT,M3.2.0,M11.1.0", "America/Los_Angeles (Pacific)"},
        {"seattle", "PST8PDT,M3.2.0,M11.1.0", "America/Los_Angeles (Pacific)"},
        {"san francisco", "PST8PDT,M3.2.0,M11.1.0", "America/Los_Angeles (Pacific)"},
        {"mountain", "MST7MDT,M3.2.0,M11.1.0", "America/Denver (Mountain)"},
        {"mst", "MST7MDT,M3.2.0,M11.1.0", "America/Denver (Mountain)"},
        {"mdt", "MST7MDT,M3.2.0,M11.1.0", "America/Denver (Mountain)"},
        {"denver", "MST7MDT,M3.2.0,M11.1.0", "America/Denver (Mountain)"},
        {"colorado", "MST7MDT,M3.2.0,M11.1.0", "America/Denver (Mountain)"},
        {"arizona", "MST7", "America/Phoenix (Arizona)"},
        {"phoenix", "MST7", "America/Phoenix (Arizona)"},
        {"central", "CST6CDT,M3.2.0,M11.1.0", "America/Chicago (Central)"},
        {"cst", "CST6CDT,M3.2.0,M11.1.0", "America/Chicago (Central)"},
        {"cdt", "CST6CDT,M3.2.0,M11.1.0", "America/Chicago (Central)"},
        {"chicago", "CST6CDT,M3.2.0,M11.1.0", "America/Chicago (Central)"},
        {"eastern", "EST5EDT,M3.2.0,M11.1.0", "America/New_York (Eastern)"},
        {"est", "EST5EDT,M3.2.0,M11.1.0", "America/New_York (Eastern)"},
        {"edt", "EST5EDT,M3.2.0,M11.1.0", "America/New_York (Eastern)"},
        {"new york", "EST5EDT,M3.2.0,M11.1.0", "America/New_York (Eastern)"},
        {"new_york", "EST5EDT,M3.2.0,M11.1.0", "America/New_York (Eastern)"},
        {"alaska", "AKST9AKDT,M3.2.0,M11.1.0", "America/Anchorage (Alaska)"},
        {"hawaii", "HST10", "Pacific/Honolulu (Hawaii)"},
        {"utc", "UTC0", "UTC"},
        {"gmt", "UTC0", "UTC"},
        {"london", "GMT0BST,M3.5.0/1,M10.5.0", "Europe/London"},
        {"uk", "GMT0BST,M3.5.0/1,M10.5.0", "Europe/London"},
        {"europe", "CET-1CEST,M3.5.0,M10.5.0/3", "Europe/Paris (CET)"},
        {"paris", "CET-1CEST,M3.5.0,M10.5.0/3", "Europe/Paris (CET)"},
        {"berlin", "CET-1CEST,M3.5.0,M10.5.0/3", "Europe/Berlin (CET)"},
        {"cet", "CET-1CEST,M3.5.0,M10.5.0/3", "Europe/Paris (CET)"},
        {"tokyo", "JST-9", "Asia/Tokyo (JST)"},
        {"japan", "JST-9", "Asia/Tokyo (JST)"},
        {"jst", "JST-9", "Asia/Tokyo (JST)"},
        {"sydney", "AEST-10AEDT,M10.1.0,M4.1.0/3", "Australia/Sydney"},
        {"australia", "AEST-10AEDT,M10.1.0,M4.1.0/3", "Australia/Sydney"},
        {"china", "CST-8", "Asia/Shanghai (CST)"},
        {"shanghai", "CST-8", "Asia/Shanghai (CST)"},
        {"beijing", "CST-8", "Asia/Shanghai (CST)"},
        {"india", "IST-5:30", "Asia/Kolkata (IST)"},
        {"ist", "IST-5:30", "Asia/Kolkata (IST)"},
    };
    for (const auto &entry : ENTRIES) {
        if (detail::iequals(input, entry.alias)) {
            posix_tz = entry.posix;
            label = entry.label;
            return true;
        }
    }

    // Check raw POSIX TZ strings (e.g. "PST8PDT,M3.2.0,M11.1.0", "CST-8", "UTC0") before substring matching.
    if (input.size() >= 4 && input.size() <= 48) {
        size_t letters = 0;
        while (letters < input.size() && std::isalpha(static_cast<unsigned char>(input[letters]))) {
            letters++;
        }
        bool safe = letters >= 3 && letters < input.size() &&
                    (std::isdigit(static_cast<unsigned char>(input[letters])) ||
                     input[letters] == '+' || input[letters] == '-');
        if (safe) {
            for (char ch : input) {
                const auto uc = static_cast<unsigned char>(ch);
                if (uc <= 0x20 || uc >= 0x7F || ch == '"' || ch == '\'' || ch == '\\') {
                    safe = false;
                    break;
                }
            }
        }
        if (safe) {
            posix_tz = std::string(input);
            label = std::string(input);
            return true;
        }
    }

    for (const auto &entry : ENTRIES) {
        if (detail::icontains(input, entry.alias)) {
            posix_tz = entry.posix;
            label = entry.label;
            return true;
        }
    }
    return false;
}

inline const char *coat_name(int coat)
{
    switch (coat) {
    case 0: return "apricot";
    case 1: return "midnight";
    case 2: return "blossom";
    case 3: return "snow";
    case 4: return "mint";
    case 5: return "rainbow";
    default: return "unknown";
    }
}

inline int parse_coat_name(std::string_view name, bool allow_extended = false)
{
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) {
        name.remove_prefix(1);
    }
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) {
        name.remove_suffix(1);
    }
    if (detail::iequals(name, "apricot") || detail::iequals(name, "orange") ||
        detail::iequals(name, "ginger") || detail::iequals(name, "peach") ||
        detail::iequals(name, "default")) {
        return 0;
    }
    if (detail::iequals(name, "midnight") || detail::iequals(name, "black") ||
        detail::iequals(name, "dark") || detail::iequals(name, "night") ||
        detail::iequals(name, "blue")) {
        return 1;
    }
    if (detail::iequals(name, "blossom") || detail::iequals(name, "pink") ||
        detail::iequals(name, "sakura") || detail::iequals(name, "rose") ||
        detail::iequals(name, "pastel")) {
        return 2;
    }
    if (detail::iequals(name, "snow") || detail::iequals(name, "white") ||
        detail::iequals(name, "pearl") || detail::iequals(name, "ice") ||
        detail::iequals(name, "winter") || detail::iequals(name, "frost")) {
        return 3;
    }
    if (detail::iequals(name, "mint") || detail::iequals(name, "matcha") ||
        detail::iequals(name, "sage") || detail::iequals(name, "green") ||
        detail::iequals(name, "emerald") || detail::iequals(name, "jade")) {
        return 4;
    }
    if (allow_extended && (
        detail::iequals(name, "rainbow") || detail::iequals(name, "prism") ||
        detail::iequals(name, "spectrum") || detail::iequals(name, "multicolor") ||
        detail::iequals(name, "tie-dye") || detail::iequals(name, "tiedye"))) {
        return 5;
    }
    return -1;
}

inline const char *costume_name(int coat, int costume)
{
    if (costume == 0) {
        return "casual";
    }
    switch (coat) {
    case 0: return "solar hero";
    case 1: return "cyber hero";
    case 2: return "ribbon hero";
    case 3: return "frost hero";
    case 4: return "emerald hero";
    case 5: return "prism hero";
    default: return "hero";
    }
}

inline const char *costume_color_name(int color)
{
    switch (color) {
    case 0: return "auto";
    case 1: return "red";
    case 2: return "orange";
    case 3: return "yellow";
    case 4: return "lime";
    case 5: return "green";
    case 6: return "teal";
    case 7: return "cyan";
    case 8: return "blue";
    case 9: return "purple";
    case 10: return "pink";
    case 11: return "white";
    case 12: return "black";
    case 13: return "rainbow";
    default: return "unknown";
    }
}

inline int parse_costume_color(std::string_view name)
{
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) {
        name.remove_prefix(1);
    }
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) {
        name.remove_suffix(1);
    }
    if (detail::iequals(name, "auto") || detail::iequals(name, "default") ||
        detail::iequals(name, "match") || detail::iequals(name, "matching")) {
        return 0;
    }
    if (detail::iequals(name, "red") || detail::iequals(name, "crimson") ||
        detail::iequals(name, "ruby") || detail::iequals(name, "scarlet")) {
        return 1;
    }
    if (detail::iequals(name, "orange") || detail::iequals(name, "amber") ||
        detail::iequals(name, "tangerine") || detail::iequals(name, "coral")) {
        return 2;
    }
    if (detail::iequals(name, "yellow") || detail::iequals(name, "gold") ||
        detail::iequals(name, "golden") || detail::iequals(name, "sun") ||
        detail::iequals(name, "lemon")) {
        return 3;
    }
    if (detail::iequals(name, "lime") || detail::iequals(name, "chartreuse") ||
        detail::iequals(name, "neon green")) {
        return 4;
    }
    if (detail::iequals(name, "green") || detail::iequals(name, "emerald") ||
        detail::iequals(name, "jade") || detail::iequals(name, "mint") ||
        detail::iequals(name, "forest")) {
        return 5;
    }
    if (detail::iequals(name, "teal") || detail::iequals(name, "aqua") ||
        detail::iequals(name, "turquoise") || detail::iequals(name, "seafoam")) {
        return 6;
    }
    if (detail::iequals(name, "cyan") || detail::iequals(name, "sky") ||
        detail::iequals(name, "ice") || detail::iequals(name, "light blue")) {
        return 7;
    }
    if (detail::iequals(name, "blue") || detail::iequals(name, "royal") ||
        detail::iequals(name, "cobalt") || detail::iequals(name, "navy") ||
        detail::iequals(name, "sapphire")) {
        return 8;
    }
    if (detail::iequals(name, "purple") || detail::iequals(name, "violet") ||
        detail::iequals(name, "indigo") || detail::iequals(name, "lavender") ||
        detail::iequals(name, "lilac")) {
        return 9;
    }
    if (detail::iequals(name, "pink") || detail::iequals(name, "magenta") ||
        detail::iequals(name, "rose") || detail::iequals(name, "fuchsia") ||
        detail::iequals(name, "berry")) {
        return 10;
    }
    if (detail::iequals(name, "white") || detail::iequals(name, "silver") ||
        detail::iequals(name, "pearl") || detail::iequals(name, "snow")) {
        return 11;
    }
    if (detail::iequals(name, "black") || detail::iequals(name, "dark") ||
        detail::iequals(name, "shadow") || detail::iequals(name, "obsidian") ||
        detail::iequals(name, "charcoal")) {
        return 12;
    }
    if (detail::iequals(name, "rainbow") || detail::iequals(name, "prism") ||
        detail::iequals(name, "spectrum") || detail::iequals(name, "multicolor") ||
        detail::iequals(name, "tie-dye") || detail::iequals(name, "tiedye")) {
        return 13;
    }
    return -1;
}

inline uint32_t costume_color_rgb(int color, int coat = 0)
{
    static constexpr uint32_t COAT_MASK_RGB[6] = {
        0xFF3B2F,  // apricot: solar hero
        0x0077FF,  // midnight: cyber hero
        0xE01E84,  // blossom: ribbon hero
        0x168AAD,  // snow: frost hero
        0x0E9F6E,  // mint: emerald hero
        0x9B5DE5,  // rainbow: prism hero
    };
    static constexpr uint32_t CUSTOM_RGB[12] = {
        0xFF2D55,  // 1: red
        0xFF7B00,  // 2: orange
        0xFFD60A,  // 3: yellow
        0x84CC16,  // 4: lime
        0x10B981,  // 5: green
        0x14B8A6,  // 6: teal
        0x06B6D4,  // 7: cyan
        0x3B82F6,  // 8: blue
        0xA855F7,  // 9: purple
        0xEC4899,  // 10: pink
        0xF8FAFC,  // 11: white
        0x475569,  // 12: black (slate highlight so rim halo stays visible)
    };
    if (color >= 1 && color <= 12) {
        return CUSTOM_RGB[color - 1];
    }
    if (color == 13) {
        return 0x22D3EE;  // rainbow prism accent
    }
    const int c = (coat >= 0 && coat < 6) ? coat : 0;
    return COAT_MASK_RGB[c];
}

inline const char *barge_in_mode_name(int mode)
{
    switch (mode) {
    case 0: return "normal";
    case 1: return "sensitive";
    case 2: return "strict";
    case 3: return "off";
    default: return "unknown";
    }
}

inline int parse_barge_in_mode(std::string_view input)
{
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) {
        input.remove_prefix(1);
    }
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) {
        input.remove_suffix(1);
    }
    if (detail::iequals(input, "normal") || detail::iequals(input, "default") ||
        detail::iequals(input, "balanced") || detail::iequals(input, "standard")) {
        return 0;
    }
    if (detail::iequals(input, "sensitive") || detail::iequals(input, "easy") ||
        detail::iequals(input, "fast") || detail::iequals(input, "soft") ||
        detail::iequals(input, "responsive")) {
        return 1;
    }
    if (detail::iequals(input, "strict") || detail::iequals(input, "story") ||
        detail::iequals(input, "quiet") || detail::iequals(input, "careful") ||
        detail::iequals(input, "hard") || detail::iequals(input, "protective")) {
        return 2;
    }
    if (detail::iequals(input, "off") || detail::iequals(input, "disabled") ||
        detail::iequals(input, "manual") || detail::iequals(input, "touch") ||
        detail::iequals(input, "none")) {
        return 3;
    }
    return -1;
}

inline const char *ambient_mode_name(int mode)
{
    switch (mode) {
    case 0: return "normal";
    case 1: return "breathing";
    case 2: return "nightlight";
    default: return "unknown";
    }
}

inline int parse_ambient_mode(std::string_view input)
{
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) {
        input.remove_prefix(1);
    }
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) {
        input.remove_suffix(1);
    }
    if (detail::iequals(input, "normal") || detail::iequals(input, "off") ||
        detail::iequals(input, "none") || detail::iequals(input, "default")) {
        return 0;
    }
    if (detail::iequals(input, "breathing") || detail::iequals(input, "breathe") ||
        detail::iequals(input, "calm") || detail::iequals(input, "relax") ||
        detail::iequals(input, "meditate") || detail::iequals(input, "zen")) {
        return 1;
    }
    if (detail::iequals(input, "nightlight") || detail::iequals(input, "night") ||
        detail::iequals(input, "lamp") || detail::iequals(input, "glow") ||
        detail::iequals(input, "amber") || detail::iequals(input, "bedside")) {
        return 2;
    }
    return -1;
}

inline const char *clock_mode_name(int mode)
{
    switch (mode) {
    case 0: return "on_demand";
    case 1: return "always";
    case 2: return "bedside";
    default: return "unknown";
    }
}

inline int parse_clock_mode(std::string_view input)
{
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) {
        input.remove_prefix(1);
    }
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) {
        input.remove_suffix(1);
    }
    if (detail::iequals(input, "on_demand") || detail::iequals(input, "on-demand") ||
        detail::iequals(input, "demand") || detail::iequals(input, "ask") ||
        detail::iequals(input, "off") || detail::iequals(input, "hide") ||
        detail::iequals(input, "hidden") || detail::iequals(input, "none") ||
        detail::iequals(input, "never") || detail::iequals(input, "default")) {
        return 0;
    }
    if (detail::iequals(input, "always") || detail::iequals(input, "on") ||
        detail::iequals(input, "show") || detail::iequals(input, "desk") ||
        detail::iequals(input, "visible") || detail::iequals(input, "keep")) {
        return 1;
    }
    if (detail::iequals(input, "bedside") || detail::iequals(input, "sleep") ||
        detail::iequals(input, "auto") || detail::iequals(input, "night")) {
        return 2;
    }
    return -1;
}

inline int parse_locket_icon(std::string_view input)
{
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) {
        input.remove_prefix(1);
    }
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) {
        input.remove_suffix(1);
    }
    if (input.empty() || detail::iequals(input, "auto") || detail::iequals(input, "coat")) return 0;
    if (detail::iequals(input, "sun") || detail::iequals(input, "sunny") || detail::iequals(input, "clear")) return 1;
    if (detail::iequals(input, "moon") || detail::iequals(input, "night")) return 2;
    if (detail::iequals(input, "cloud") || detail::iequals(input, "cloudy") || detail::iequals(input, "fog")) return 3;
    if (detail::iequals(input, "drop") || detail::iequals(input, "rain") || detail::iequals(input, "humidity") || detail::iequals(input, "water")) return 4;
    if (detail::iequals(input, "leaf") || detail::iequals(input, "aqi") || detail::iequals(input, "air")) return 5;
    if (detail::iequals(input, "wind") || detail::iequals(input, "breeze") || detail::iequals(input, "smoke")) return 6;
    if (detail::iequals(input, "cal") || detail::iequals(input, "calendar") || detail::iequals(input, "date") || detail::iequals(input, "day")) return 7;
    if (detail::iequals(input, "temp") || detail::iequals(input, "temperature") || detail::iequals(input, "therm") || detail::iequals(input, "weather")) return 8;
    if (detail::iequals(input, "bolt") || detail::iequals(input, "storm") || detail::iequals(input, "battery") || detail::iequals(input, "power")) return 9;
    if (detail::iequals(input, "none") || detail::iequals(input, "blank")) return 10;
    return 0;
}

inline uint32_t parse_locket_color(std::string_view input, uint32_t fallback = 0xFFD166u)
{
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) {
        input.remove_prefix(1);
    }
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) {
        input.remove_suffix(1);
    }
    if (input.empty()) return fallback;
    if (input.front() == '#') input.remove_prefix(1);
    if (input.size() == 6) {
        uint32_t hex = 0;
        bool ok = true;
        for (char c : input) {
            hex <<= 4;
            if (c >= '0' && c <= '9') hex |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') hex |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') hex |= static_cast<uint32_t>(c - 'A' + 10);
            else { ok = false; break; }
        }
        if (ok) return hex;
    }
    if (detail::iequals(input, "good") || detail::iequals(input, "green") || detail::iequals(input, "mint")) return 0x34D399u;
    if (detail::iequals(input, "warn") || detail::iequals(input, "amber") || detail::iequals(input, "orange")) return 0xFB923Cu;
    if (detail::iequals(input, "bad") || detail::iequals(input, "red") || detail::iequals(input, "hot")) return 0xFF5A5Fu;
    if (detail::iequals(input, "cool") || detail::iequals(input, "blue") || detail::iequals(input, "cold")) return 0x60A5FAu;
    if (detail::iequals(input, "cyan") || detail::iequals(input, "aqua") || detail::iequals(input, "ice")) return 0x38D9FFu;
    if (detail::iequals(input, "purple") || detail::iequals(input, "violet")) return 0xC084FCu;
    if (detail::iequals(input, "pink") || detail::iequals(input, "rose")) return 0xFF7EB6u;
    if (detail::iequals(input, "gold") || detail::iequals(input, "yellow")) return 0xFFD166u;
    if (detail::iequals(input, "white")) return 0xF8FAFCu;
    return fallback;
}

inline uint32_t aqi_accent_color(int us_aqi)
{
    if (us_aqi <= 50) return 0x34D399u;   // Good (emerald)
    if (us_aqi <= 100) return 0xFDE047u;  // Moderate (yellow)
    if (us_aqi <= 150) return 0xFB923Cu;  // Sensitive (orange)
    if (us_aqi <= 200) return 0xFF5A5Fu;  // Unhealthy (red)
    return 0xC084FCu;                     // Very Unhealthy / Hazardous (purple)
}

inline const char *aqi_label(int us_aqi)
{
    if (us_aqi <= 50) return "Good";
    if (us_aqi <= 100) return "Moderate";
    if (us_aqi <= 150) return "Unhealthy for sensitive groups";
    if (us_aqi <= 200) return "Unhealthy";
    if (us_aqi <= 300) return "Very unhealthy";
    return "Hazardous";
}

inline const char *wmo_weather_desc(int code)
{
    if (code == 0) return "clear";
    if (code <= 2) return "partly cloudy";
    if (code == 3) return "cloudy";
    if (code == 45 || code == 48) return "foggy";
    if (code >= 51 && code <= 57) return "drizzling";
    if ((code >= 61 && code <= 67) || (code >= 80 && code <= 82)) return "rainy";
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return "snowy";
    if (code >= 95) return "stormy";
    return "mild";
}

inline int wmo_weather_icon(int code, bool is_day = true)
{
    if (code == 0) return is_day ? 1 : 2;
    if (code <= 3 || code == 45 || code == 48) return 3;
    if (code >= 51 && code <= 67) return 4;
    if (code >= 71 && code <= 77) return 3;
    if (code >= 80 && code <= 82) return 4;
    if (code >= 85 && code <= 86) return 3;
    if (code >= 95) return 9;
    return 8;
}

inline std::string format_temp_badge(int temp_f)
{
    return std::to_string(temp_f) + "\xC2\xB0" "F";
}

inline std::string format_aqi_badge(int us_aqi)
{
    if (us_aqi < 0) us_aqi = 0;
    if (us_aqi > 999) us_aqi = 999;
    return "AQI " + std::to_string(us_aqi);
}

inline std::string format_date_badge(int mon0_11, int mday)
{
    static constexpr const char *MONTHS[12] = {
        "JAN", "FEB", "MAR", "APR", "MAY", "JUN",
        "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"
    };
    if (mon0_11 < 0) mon0_11 = 0;
    if (mon0_11 > 11) mon0_11 = 11;
    if (mday < 1) mday = 1;
    if (mday > 31) mday = 31;
    return std::string(MONTHS[mon0_11]) + " " + std::to_string(mday);
}

inline void default_city_for_tz(std::string_view tz_label, double &lat, double &lon, std::string &city)
{
    if (detail::icontains(tz_label, "Los_Angeles") || detail::icontains(tz_label, "Pacific")) {
        lat = 34.0522; lon = -118.2437; city = "Los Angeles";
    } else if (detail::icontains(tz_label, "Phoenix") || detail::icontains(tz_label, "Arizona")) {
        lat = 33.4484; lon = -112.0740; city = "Phoenix";
    } else if (detail::icontains(tz_label, "Chicago") || detail::icontains(tz_label, "Central")) {
        lat = 41.8781; lon = -87.6298; city = "Chicago";
    } else if (detail::icontains(tz_label, "New_York") || detail::icontains(tz_label, "Eastern")) {
        lat = 40.7128; lon = -74.0060; city = "New York";
    } else if (detail::icontains(tz_label, "Anchorage") || detail::icontains(tz_label, "Alaska")) {
        lat = 61.2181; lon = -149.9003; city = "Anchorage";
    } else if (detail::icontains(tz_label, "Honolulu") || detail::icontains(tz_label, "Hawaii")) {
        lat = 21.3069; lon = -157.8583; city = "Honolulu";
    } else if (detail::icontains(tz_label, "London")) {
        lat = 51.5072; lon = -0.1276; city = "London";
    } else if (detail::icontains(tz_label, "Paris")) {
        lat = 48.8566; lon = 2.3522; city = "Paris";
    } else if (detail::icontains(tz_label, "Berlin")) {
        lat = 52.5200; lon = 13.4050; city = "Berlin";
    } else if (detail::icontains(tz_label, "Tokyo")) {
        lat = 35.6762; lon = 139.6503; city = "Tokyo";
    } else if (detail::icontains(tz_label, "Sydney")) {
        lat = -33.8688; lon = 151.2093; city = "Sydney";
    } else if (detail::icontains(tz_label, "Shanghai")) {
        lat = 31.2304; lon = 121.4737; city = "Shanghai";
    } else if (detail::icontains(tz_label, "Kolkata")) {
        lat = 22.5726; lon = 88.3639; city = "Kolkata";
    } else {
        lat = 39.7392; lon = -104.9903; city = "Denver";
    }
}

inline std::string url_encode_simple(std::string_view input)
{
    static constexpr char HEX[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(input.size() * 2);
    for (unsigned char c : input) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out += "%20";
        } else {
            out.push_back('%');
            out.push_back(HEX[(c >> 4) & 0x0F]);
            out.push_back(HEX[c & 0x0F]);
        }
    }
    return out;
}

inline bool parse_level_or_delta(std::string_view val, int current, int min_val, int max_val, int &out)
{
    while (!val.empty() && std::isspace(static_cast<unsigned char>(val.front()))) {
        val.remove_prefix(1);
    }
    while (!val.empty() && std::isspace(static_cast<unsigned char>(val.back()))) {
        val.remove_suffix(1);
    }
    if (val.empty()) {
        return false;
    }
    const bool is_rel = (val.front() == '+' || val.front() == '-');
    std::string buf(val);
    char *endptr = nullptr;
    const long num = std::strtol(buf.c_str(), &endptr, 10);
    if (endptr == buf.c_str()) {
        return false;
    }
    if (is_rel) {
        out = std::clamp(current + static_cast<int>(num), min_val, max_val);
    } else {
        out = std::clamp(static_cast<int>(num), min_val, max_val);
    }
    return true;
}

inline bool parse_timer_spec(
    std::string_view val,
    std::string_view default_label,
    uint32_t &seconds_out,
    std::string &label_out
)
{
    while (!val.empty() && std::isspace(static_cast<unsigned char>(val.front()))) {
        val.remove_prefix(1);
    }
    while (!val.empty() && std::isspace(static_cast<unsigned char>(val.back()))) {
        val.remove_suffix(1);
    }
    if (val.empty()) {
        return false;
    }
    std::string_view sec_part = val;
    std::string_view lbl_part = default_label;
    const size_t colon = val.find(':');
    if (colon != std::string_view::npos) {
        sec_part = val.substr(0, colon);
        lbl_part = val.substr(colon + 1);
        while (!sec_part.empty() && std::isspace(static_cast<unsigned char>(sec_part.back()))) {
            sec_part.remove_suffix(1);
        }
        while (!lbl_part.empty() && std::isspace(static_cast<unsigned char>(lbl_part.front()))) {
            lbl_part.remove_prefix(1);
        }
        while (!lbl_part.empty() && std::isspace(static_cast<unsigned char>(lbl_part.back()))) {
            lbl_part.remove_suffix(1);
        }
        if (lbl_part.empty()) {
            lbl_part = default_label;
        }
    }
    std::string sec_buf(sec_part);
    char *endptr = nullptr;
    const long sec_l = std::strtol(sec_buf.c_str(), &endptr, 10);
    if (endptr == sec_buf.c_str() || sec_l <= 0 || sec_l > 86400L) {
        return false;
    }
    seconds_out = static_cast<uint32_t>(sec_l);
    label_out = lbl_part.empty() ? std::string("timer") : std::string(lbl_part);
    return true;
}

inline bool roll_random_spec(std::string_view spec, uint32_t rng_val, std::string &out_msg)
{
    while (!spec.empty() && std::isspace(static_cast<unsigned char>(spec.front()))) {
        spec.remove_prefix(1);
    }
    while (!spec.empty() && std::isspace(static_cast<unsigned char>(spec.back()))) {
        spec.remove_suffix(1);
    }
    if (spec.empty() || detail::iequals(spec, "d6") || detail::iequals(spec, "die") ||
        detail::iequals(spec, "dice")) {
        out_msg = "rolled d6: " + std::to_string(1U + (rng_val % 6U));
        return true;
    }
    if (detail::iequals(spec, "coin") || detail::iequals(spec, "flip")) {
        out_msg = (rng_val & 1U) ? "flipped coin: tails" : "flipped coin: heads";
        return true;
    }
    if ((spec.front() == 'd' || spec.front() == 'D') && spec.size() >= 2) {
        std::string sides_buf(spec.substr(1));
        char *endptr = nullptr;
        const long sides = std::strtol(sides_buf.c_str(), &endptr, 10);
        if (endptr != sides_buf.c_str() && *endptr == '\0' && sides >= 2 && sides <= 1000) {
            const uint32_t n = static_cast<uint32_t>(sides);
            out_msg = "rolled d" + std::to_string(n) + ": " + std::to_string(1U + (rng_val % n));
            return true;
        }
        out_msg = "Die size must be between d2 and d1000.";
        return false;
    }
    const size_t dash = spec.find('-');
    if (dash != std::string_view::npos && dash > 0 && dash + 1 < spec.size()) {
        std::string lo_buf(spec.substr(0, dash));
        std::string hi_buf(spec.substr(dash + 1));
        char *e1 = nullptr;
        char *e2 = nullptr;
        const long lo = std::strtol(lo_buf.c_str(), &e1, 10);
        const long hi = std::strtol(hi_buf.c_str(), &e2, 10);
        if (e1 != lo_buf.c_str() && e2 != hi_buf.c_str() && lo < hi && (hi - lo) <= 100000L) {
            const uint32_t span = static_cast<uint32_t>(hi - lo + 1L);
            const long result = lo + static_cast<long>(rng_val % span);
            out_msg = "picked " + std::to_string(lo) + "-" + std::to_string(hi) + ": " + std::to_string(result);
            return true;
        }
        out_msg = "Range must be lo-hi with lo < hi and span <= 100000.";
        return false;
    }
    out_msg = "Unrecognized roll spec. Try 'coin', 'd6', 'd20', or '1-100'.";
    return false;
}

inline std::string format_roll_badge(std::string_view roll_msg)
{
    if (roll_msg.find("heads") != std::string_view::npos) {
        return "HEADS";
    }
    if (roll_msg.find("tails") != std::string_view::npos) {
        return "TAILS";
    }
    const size_t colon = roll_msg.find(':');
    if (colon == std::string_view::npos) {
        return "ROLL";
    }
    std::string_view val = roll_msg.substr(colon + 1);
    while (!val.empty() && std::isspace(static_cast<unsigned char>(val.front()))) {
        val.remove_prefix(1);
    }
    while (!val.empty() && std::isspace(static_cast<unsigned char>(val.back()))) {
        val.remove_suffix(1);
    }
    if (roll_msg.rfind("rolled ", 0) == 0 && colon > 7) {
        std::string_view die = roll_msg.substr(7, colon - 7);
        std::string label;
        for (char ch : die) {
            label.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
        }
        std::string full = label + ": " + std::string(val);
        if (full.size() <= 8) {
            return full;
        }
    }
    std::string num(val);
    if (num.size() > 8) {
        num.resize(8);
    }
    return num.empty() ? std::string("ROLL") : num;
}

struct DiceRollResult {
    std::string message;
    std::string badge;
    int count = 1;
    int sides = 6;
    int modifier = 0;
    int total = 0;
    int primary_die = 0;
    int secondary_die = 0;
    bool show_two_dice = false;
    bool is_coin = false;
    bool is_percentile = false;
    bool is_crit_high = false;
    bool is_crit_low = false;
    std::vector<int> rolls;
    std::vector<bool> kept;
};

template <typename RngFn>
inline uint32_t uniform_roll_u32(uint32_t sides, RngFn &&next_u32)
{
    if (sides <= 1U) {
        return 1U;
    }
    const uint64_t limit = (0x100000000ULL / static_cast<uint64_t>(sides)) * static_cast<uint64_t>(sides);
    uint32_t r = 0;
    do {
        r = static_cast<uint32_t>(next_u32());
    } while (static_cast<uint64_t>(r) >= limit);
    return 1U + (r % sides);
}

template <typename RngFn>
inline bool roll_dnd_dice(std::string_view raw_spec, RngFn &&next_u32, DiceRollResult &out)
{
    out = DiceRollResult{};
    auto trim = [](std::string_view sv) {
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
        return sv;
    };
    std::string_view spec = trim(raw_spec);
    if (spec.empty()) {
        spec = "d6";
    }

    std::string s;
    s.reserve(spec.size());
    for (char ch : spec) {
        s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }

    // Coin flip
    if (s == "coin" || s == "flip") {
        const uint32_t v = uniform_roll_u32(2U, next_u32);
        out.count = 1;
        out.sides = 2;
        out.is_coin = true;
        out.primary_die = static_cast<int>(v);
        out.total = static_cast<int>(v);
        out.rolls.push_back(static_cast<int>(v));
        out.kept.push_back(true);
        out.badge = (v == 1U) ? "HEADS" : "TAILS";
        out.message = (v == 1U) ? "flipped coin: heads" : "flipped coin: tails";
        return true;
    }

    // Numeric range lo-hi (only when starting with digit or sign and containing '-' with no 'd')
    if (s.find('d') == std::string::npos && s.find('%') == std::string::npos &&
        s != "stat" && s != "ability" && s != "ability score" && s != "percentile") {
        const size_t dash = s.find('-', (s[0] == '-') ? 1 : 0);
        if (dash != std::string::npos && dash > 0 && dash + 1 < s.size()) {
            std::string lo_buf(trim(std::string_view(s).substr(0, dash)));
            std::string hi_buf(trim(std::string_view(s).substr(dash + 1)));
            char *e1 = nullptr;
            char *e2 = nullptr;
            const long lo = std::strtol(lo_buf.c_str(), &e1, 10);
            const long hi = std::strtol(hi_buf.c_str(), &e2, 10);
            if (e1 != lo_buf.c_str() && *e1 == '\0' && e2 != hi_buf.c_str() && *e2 == '\0') {
                if (lo < hi && (hi - lo) <= 100000L) {
                    const uint32_t span = static_cast<uint32_t>(hi - lo + 1L);
                    const long result = lo + static_cast<long>(uniform_roll_u32(span, next_u32) - 1U);
                    out.count = 1;
                    out.sides = 0;
                    out.total = static_cast<int>(result);
                    out.primary_die = out.total;
                    out.rolls.push_back(out.total);
                    out.kept.push_back(true);
                    out.message = "picked " + std::to_string(lo) + "-" + std::to_string(hi) + ": " + std::to_string(result);
                    out.badge = std::to_string(result);
                    if (out.badge.size() > 8) out.badge.resize(8);
                    return true;
                }
                out.message = "Range must be lo-hi with lo < hi and span <= 100000.";
                return false;
            }
        }
        if (s == "die" || s == "dice") {
            s = "d6";
        }
    }

    // Aliases
    if (s == "stat" || s == "ability" || s == "ability score") {
        s = "4d6dl1";
    } else if (s == "percentile") {
        s = "d100";
    }

    // Strip optional trailing advantage / disadvantage / phrase modifiers
    bool adv = false;
    bool dis = false;
    int keep_mode = 0;  // 0=all, 1=kh, 2=kl, 3=dh, 4=dl
    int keep_n = 0;

    auto strip_suffix = [&](std::string_view suf) -> bool {
        if (s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0) {
            s.resize(s.size() - suf.size());
            s = std::string(trim(s));
            return true;
        }
        return false;
    };

    if (strip_suffix(" with advantage") || strip_suffix(" advantage") || strip_suffix(" adv")) {
        adv = true;
    } else if (strip_suffix(" with disadvantage") || strip_suffix(" disadvantage") || strip_suffix(" dis")) {
        dis = true;
    }
    if (strip_suffix(" drop lowest")) {
        keep_mode = 4;
        keep_n = 1;
    } else if (strip_suffix(" drop highest")) {
        keep_mode = 3;
        keep_n = 1;
    } else if (strip_suffix(" keep highest")) {
        keep_mode = 1;
        keep_n = 1;
    } else if (strip_suffix(" keep lowest")) {
        keep_mode = 2;
        keep_n = 1;
    }

    // Remove internal spaces so "2d20 + 5" and "4d6 dl1" parse uniformly
    std::string c;
    c.reserve(s.size());
    for (char ch : s) {
        if (!std::isspace(static_cast<unsigned char>(ch))) {
            c.push_back(ch);
        }
    }

    size_t pos = 0;
    int count = 1;
    if (pos < c.size() && std::isdigit(static_cast<unsigned char>(c[pos]))) {
        char *ep = nullptr;
        const long n_l = std::strtol(c.c_str() + pos, &ep, 10);
        if (ep == c.c_str() + pos) {
            out.message = "Unrecognized dice spec.";
            return false;
        }
        count = static_cast<int>(n_l);
        pos = static_cast<size_t>(ep - c.c_str());
    }
    if (pos >= c.size() || c[pos] != 'd') {
        out.message = "Unrecognized roll spec. Try 'coin', 'd6', 'd20', 'd%', '4d6dl1', 'd20+5 adv', or '1-100'.";
        return false;
    }
    pos++;

    int sides = 0;
    bool percent_syntax = false;
    if (pos < c.size() && c[pos] == '%') {
        sides = 100;
        percent_syntax = true;
        pos++;
    } else {
        if (pos >= c.size() || !std::isdigit(static_cast<unsigned char>(c[pos]))) {
            out.message = "Missing die sides. Try 'd6', 'd20', or 'd%'.";
            return false;
        }
        char *ep = nullptr;
        const long s_l = std::strtol(c.c_str() + pos, &ep, 10);
        if (ep == c.c_str() + pos) {
            out.message = "Invalid die sides.";
            return false;
        }
        if (s_l < 2 || s_l > 1000) {
            out.message = "Die size must be between d2 and d1000.";
            return false;
        }
        sides = static_cast<int>(s_l);
        pos = static_cast<size_t>(ep - c.c_str());
    }

    if (count < 1 || count > 100) {
        out.message = "Dice count must be between 1 and 100.";
        return false;
    }

    // Parse optional keep/drop and +M/-M modifier in either order
    int modifier = 0;
    bool parsed_mod = false;
    while (pos < c.size()) {
        if ((c[pos] == 'k' || c[pos] == 'd') && pos + 1 < c.size() && (c[pos + 1] == 'h' || c[pos + 1] == 'l')) {
            const char k0 = c[pos];
            const char k1 = c[pos + 1];
            pos += 2;
            int kn = 1;
            if (pos < c.size() && std::isdigit(static_cast<unsigned char>(c[pos]))) {
                char *ep = nullptr;
                const long kn_l = std::strtol(c.c_str() + pos, &ep, 10);
                if (ep == c.c_str() + pos || kn_l <= 0) {
                    out.message = "Keep/drop count must be at least 1.";
                    return false;
                }
                kn = static_cast<int>(kn_l);
                pos = static_cast<size_t>(ep - c.c_str());
            }
            if (k0 == 'k' && k1 == 'h') keep_mode = 1;
            else if (k0 == 'k' && k1 == 'l') keep_mode = 2;
            else if (k0 == 'd' && k1 == 'h') keep_mode = 3;
            else keep_mode = 4;
            keep_n = kn;
        } else if ((c[pos] == '+' || c[pos] == '-') && !parsed_mod) {
            const int sign = (c[pos] == '-') ? -1 : 1;
            pos++;
            if (pos >= c.size() || !std::isdigit(static_cast<unsigned char>(c[pos]))) {
                out.message = "Invalid modifier value.";
                return false;
            }
            char *ep = nullptr;
            const long m_l = std::strtol(c.c_str() + pos, &ep, 10);
            if (ep == c.c_str() + pos || m_l > 10000L) {
                out.message = "Modifier must be between -10000 and +10000.";
                return false;
            }
            modifier = sign * static_cast<int>(m_l);
            parsed_mod = true;
            pos = static_cast<size_t>(ep - c.c_str());
        } else {
            out.message = "Unrecognized trailing syntax in dice spec.";
            return false;
        }
    }

    if ((adv || dis) && keep_mode == 0) {
        if (count == 1) {
            count = 2;
        }
        keep_mode = adv ? 1 : 2;
        keep_n = 1;
    }

    if (keep_mode == 1 || keep_mode == 2) {
        if (keep_n < 1 || keep_n > count) {
            out.message = "Keep count must be between 1 and the number of dice.";
            return false;
        }
    } else if (keep_mode == 3 || keep_mode == 4) {
        if (keep_n < 1 || keep_n >= count) {
            out.message = "Drop count must leave at least 1 die.";
            return false;
        }
    }

    out.count = count;
    out.sides = sides;
    out.modifier = modifier;
    out.is_percentile = (count == 1 && (percent_syntax || sides == 100));
    out.rolls.reserve(static_cast<size_t>(count));
    out.kept.assign(static_cast<size_t>(count), true);

    for (int i = 0; i < count; ++i) {
        out.rolls.push_back(static_cast<int>(uniform_roll_u32(static_cast<uint32_t>(sides), next_u32)));
    }

    if (keep_mode != 0) {
        std::vector<int> idx(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) idx[static_cast<size_t>(i)] = i;
        std::stable_sort(idx.begin(), idx.end(), [&](int a, int b) {
            return out.rolls[static_cast<size_t>(a)] < out.rolls[static_cast<size_t>(b)];
        });
        if (keep_mode == 1) {  // keep highest keep_n
            for (int i = 0; i < count - keep_n; ++i) out.kept[static_cast<size_t>(idx[static_cast<size_t>(i)])] = false;
        } else if (keep_mode == 2) {  // keep lowest keep_n
            for (int i = keep_n; i < count; ++i) out.kept[static_cast<size_t>(idx[static_cast<size_t>(i)])] = false;
        } else if (keep_mode == 3) {  // drop highest keep_n
            for (int i = count - keep_n; i < count; ++i) out.kept[static_cast<size_t>(idx[static_cast<size_t>(i)])] = false;
        } else if (keep_mode == 4) {  // drop lowest keep_n
            for (int i = 0; i < keep_n; ++i) out.kept[static_cast<size_t>(idx[static_cast<size_t>(i)])] = false;
        }
    }

    int sum = 0;
    int kept_count = 0;
    int single_kept_val = 0;
    int min_r = out.rolls[0];
    int max_r = out.rolls[0];
    int max_kept = -1;
    int first_kept_idx = 0;
    bool found_kept = false;
    for (int i = 0; i < count; ++i) {
        const int rv = out.rolls[static_cast<size_t>(i)];
        if (rv < min_r) min_r = rv;
        if (rv > max_r) max_r = rv;
        if (out.kept[static_cast<size_t>(i)]) {
            sum += rv;
            kept_count++;
            single_kept_val = rv;
            if (!found_kept) {
                first_kept_idx = i;
                found_kept = true;
            }
            if (rv > max_kept) max_kept = rv;
        }
    }
    out.total = sum + modifier;

    if (out.is_percentile) {
        const int v = out.rolls[0];
        const int tens = (v == 100) ? 0 : (v / 10) * 10;
        const int ones = v % 10;
        out.show_two_dice = true;
        out.primary_die = tens;
        out.secondary_die = ones;
        out.is_crit_high = (v == 100);
        out.is_crit_low = (v == 1);
    } else if (count == 2) {
        out.show_two_dice = true;
        out.primary_die = out.rolls[static_cast<size_t>(first_kept_idx)];
        out.secondary_die = out.rolls[static_cast<size_t>(1 - first_kept_idx)];
    } else {
        out.show_two_dice = false;
        out.primary_die = (max_kept >= 0) ? max_kept : out.rolls[0];
    }

    if (sides == 20 && kept_count == 1) {
        if (single_kept_val == 20) out.is_crit_high = true;
        else if (single_kept_val == 1) out.is_crit_low = true;
    }

    // Build compact display badge (<= 8 chars)
    if (out.is_crit_high && sides == 20 && modifier == 0) {
        out.badge = "NAT 20!";
    } else if (out.is_crit_low && sides == 20 && modifier == 0) {
        out.badge = "NAT 1!";
    } else if (out.is_percentile && modifier == 0) {
        out.badge = "D%: " + std::to_string(out.total);
        if (out.badge.size() > 8) out.badge = std::to_string(out.total);
    } else {
        std::string head = (count > 1 ? std::to_string(count) : std::string()) + "D" + std::to_string(sides);
        if (percent_syntax && count == 1) head = "D%";
        std::string candidate = head + ": " + std::to_string(out.total);
        if (candidate.size() <= 8) {
            out.badge = candidate;
        } else {
            out.badge = std::to_string(out.total);
            if (out.badge.size() > 8) out.badge.resize(8);
        }
    }

    // Build descriptive voice/log message
    std::string label = (count == 1 && !percent_syntax)
        ? ("d" + std::to_string(sides))
        : (std::to_string(count) + "d" + std::to_string(sides));
    if (out.is_percentile && percent_syntax) label = "d%";
    if (keep_mode == 1) label += "kh" + std::to_string(keep_n);
    else if (keep_mode == 2) label += "kl" + std::to_string(keep_n);
    else if (keep_mode == 3) label += "dh" + std::to_string(keep_n);
    else if (keep_mode == 4) label += "dl" + std::to_string(keep_n);
    if (modifier > 0) label += "+" + std::to_string(modifier);
    else if (modifier < 0) label += std::to_string(modifier);

    if (out.is_percentile) {
        const int v = out.rolls[0];
        const int tens = (v == 100) ? 0 : (v / 10) * 10;
        const int ones = v % 10;
        std::string tens_s = (tens == 0) ? "00" : std::to_string(tens);
        out.message = "rolled " + label + ": " + std::to_string(out.total) +
                      " (tens " + tens_s + " + ones " + std::to_string(ones) +
                      (modifier != 0 ? (modifier > 0 ? " +" + std::to_string(modifier) : " " + std::to_string(modifier)) : std::string()) +
                      ")";
    } else if (count == 1) {
        out.message = "rolled " + label + ": " + std::to_string(out.total);
        if (modifier != 0) {
            out.message += " (die " + std::to_string(out.rolls[0]) + ")";
        }
    } else if (count <= 12) {
        out.message = "rolled " + label + ": " + std::to_string(out.total) + " [";
        for (int i = 0; i < count; ++i) {
            if (i > 0) out.message += ", ";
            const std::string rs = std::to_string(out.rolls[static_cast<size_t>(i)]);
            if (out.kept[static_cast<size_t>(i)]) out.message += rs;
            else out.message += "(" + rs + ")";
        }
        out.message += "]";
    } else {
        out.message = "rolled " + label + ": total " + std::to_string(out.total) +
                      " (min " + std::to_string(min_r) + ", max " + std::to_string(max_r) + ")";
    }
    if (out.is_crit_high && sides == 20) out.message += " (NATURAL 20!)";
    else if (out.is_crit_low && sides == 20) out.message += " (CRITICAL FAIL!)";
    return true;
}

inline std::string format_clock_12h(int hour24, int minute)
{
    const int h24 = std::clamp(hour24, 0, 23);
    const int m = std::clamp(minute, 0, 59);
    int h12 = h24 % 12;
    if (h12 == 0) {
        h12 = 12;
    }
    std::string out = std::to_string(h12) + ":";
    if (m < 10) {
        out.push_back('0');
    }
    out += std::to_string(m);
    return out;
}

inline int step_costume_color(int current, int delta, int num_colors = 14)
{
    if (num_colors <= 0) {
        return 0;
    }
    int next = (current + delta) % num_colors;
    if (next < 0) {
        next += num_colors;
    }
    return next;
}

// Returns 1=on, 0=off, 2=toggle, 3=next/cycle, -1=unknown.
inline int parse_costume_action(std::string_view input)
{
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) {
        input.remove_prefix(1);
    }
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) {
        input.remove_suffix(1);
    }
    if (detail::iequals(input, "on") || detail::iequals(input, "hero") ||
        detail::iequals(input, "suit") || detail::iequals(input, "costume") ||
        detail::iequals(input, "mask") || detail::iequals(input, "super") ||
        detail::iequals(input, "enable") || detail::iequals(input, "true")) {
        return 1;
    }
    if (detail::iequals(input, "off") || detail::iequals(input, "normal") ||
        detail::iequals(input, "casual") || detail::iequals(input, "none") ||
        detail::iequals(input, "disable") || detail::iequals(input, "false")) {
        return 0;
    }
    if (detail::iequals(input, "toggle") || detail::iequals(input, "switch") ||
        detail::iequals(input, "change")) {
        return 2;
    }
    if (detail::iequals(input, "next") || detail::iequals(input, "cycle")) {
        return 3;
    }
    return -1;
}

// Walks casual -> hero suit (same coat) -> next coats' hero suits -> back to apricot casual.
inline void advance_costume_cycle(int &coat, int &costume, int num_coats = 5)
{
    if (num_coats <= 0) {
        coat = 0;
        costume = 0;
        return;
    }
    if (coat < 0 || coat >= num_coats) {
        coat = 0;
    }
    if (costume == 0) {
        costume = 1;
    } else if (coat + 1 < num_coats) {
        coat += 1;
    } else {
        coat = 0;
        costume = 0;
    }
}

inline std::string format_duration_sec(uint32_t seconds)
{
    const uint32_t h = seconds / 3600U;
    const uint32_t m = (seconds % 3600U) / 60U;
    const uint32_t s = seconds % 60U;

    std::string out;
    auto append_unit = [&out](uint32_t v, const char *singular, const char *plural) {
        if (v == 0) {
            return;
        }
        if (!out.empty()) {
            out += ' ';
        }
        out += std::to_string(v);
        out += ' ';
        out += (v == 1) ? singular : plural;
    };

    append_unit(h, "hour", "hours");
    append_unit(m, "minute", "minutes");
    append_unit(s, "second", "seconds");
    if (out.empty()) {
        out = "0 seconds";
    }
    return out;
}

class CountdownTimerQueue {
public:
    static constexpr size_t MAX_TIMERS = 4;
    static constexpr uint32_t MAX_DURATION_SEC = 86400U;

    struct ExpiredTimer {
        std::string label;
        uint32_t duration_sec = 0;
    };

    bool add(uint64_t now_ms, uint32_t duration_sec, std::string_view label, std::string &out_msg)
    {
        if (duration_sec == 0 || duration_sec > MAX_DURATION_SEC) {
            out_msg = "Timer duration must be between 1 second and 24 hours.";
            return false;
        }
        for (auto &slot : slots_) {
            if (!slot.active) {
                slot.active = true;
                slot.deadline_ms = now_ms + static_cast<uint64_t>(duration_sec) * 1000ULL;
                slot.duration_sec = duration_sec;
                slot.label = label.empty() ? std::string("timer") : std::string(label);
                out_msg = "Started \"" + slot.label + "\" timer for " + format_duration_sec(duration_sec) + ".";
                return true;
            }
        }
        out_msg = "Already running 4 timers. Cancel one before adding another.";
        return false;
    }

    int cancel(std::string_view label)
    {
        int cancelled = 0;
        for (auto &slot : slots_) {
            if (!slot.active) {
                continue;
            }
            if (label.empty() || detail::icontains(slot.label, label)) {
                slot.active = false;
                slot.label.clear();
                cancelled++;
            }
        }
        return cancelled;
    }

    std::vector<ExpiredTimer> poll_expired(uint64_t now_ms)
    {
        std::vector<ExpiredTimer> expired;
        for (auto &slot : slots_) {
            if (slot.active && now_ms >= slot.deadline_ms) {
                expired.push_back(ExpiredTimer{slot.label, slot.duration_sec});
                slot.active = false;
                slot.label.clear();
            }
        }
        return expired;
    }

    bool has_active() const
    {
        for (const auto &slot : slots_) {
            if (slot.active) {
                return true;
            }
        }
        return false;
    }

    size_t active_count() const
    {
        size_t count = 0;
        for (const auto &slot : slots_) {
            if (slot.active) {
                count++;
            }
        }
        return count;
    }

    std::string describe_active(uint64_t now_ms) const
    {
        std::string out;
        for (const auto &slot : slots_) {
            if (!slot.active) {
                continue;
            }
            if (!out.empty()) {
                out += ", ";
            }
            const uint64_t rem_ms = slot.deadline_ms > now_ms ? (slot.deadline_ms - now_ms) : 0ULL;
            const uint32_t rem_s = static_cast<uint32_t>((rem_ms + 999ULL) / 1000ULL);
            out += slot.label + " (" + format_duration_sec(rem_s) + " left)";
        }
        return out.empty() ? std::string("none") : out;
    }

    // Returns progress in [0..1] (1 = just started, 0 = done) for the soonest active timer.
    bool nearest_active_progress(uint64_t now_ms, float &progress_out, uint32_t &remaining_sec_out) const
    {
        bool found = false;
        uint64_t best_rem_ms = 0;
        uint32_t best_dur_sec = 1;
        for (const auto &slot : slots_) {
            if (!slot.active) {
                continue;
            }
            const uint64_t rem_ms = slot.deadline_ms > now_ms ? (slot.deadline_ms - now_ms) : 0ULL;
            if (!found || rem_ms < best_rem_ms) {
                found = true;
                best_rem_ms = rem_ms;
                best_dur_sec = std::max<uint32_t>(1U, slot.duration_sec);
            }
        }
        if (!found) {
            progress_out = 0.0F;
            remaining_sec_out = 0U;
            return false;
        }
        const double total_ms = static_cast<double>(best_dur_sec) * 1000.0;
        progress_out = std::clamp(static_cast<float>(static_cast<double>(best_rem_ms) / total_ms), 0.0F, 1.0F);
        remaining_sec_out = static_cast<uint32_t>((best_rem_ms + 999ULL) / 1000ULL);
        return true;
    }

private:
    struct Slot {
        bool active = false;
        uint64_t deadline_ms = 0;
        uint32_t duration_sec = 0;
        std::string label;
    };

    std::array<Slot, MAX_TIMERS> slots_{};
};

// Bounded persistent memory of short user facts (saved in /storage FATFS with NVS fallback).
class MemoryStore {
public:
    static constexpr size_t MAX_MEMORIES = 8;
    static constexpr size_t MAX_FACT_LEN = 96;

    explicit MemoryStore(size_t max_memories = MAX_MEMORIES, size_t max_fact_len = MAX_FACT_LEN)
        : max_memories_(std::max<size_t>(1, max_memories)),
          max_fact_len_(std::max<size_t>(16, max_fact_len)) {}

    bool remember(std::string_view fact, std::string &out_msg)
    {
        std::string clean = sanitize(fact, max_fact_len_);
        if (clean.empty()) {
            out_msg = "Nothing to remember.";
            return false;
        }
        // Update matching entry in place (case-insensitive exact match).
        for (auto &entry : facts_) {
            if (detail::iequals(entry, clean)) {
                entry = clean;
                out_msg = "I already remembered: \"" + clean + "\".";
                return true;
            }
        }
        if (facts_.size() >= max_memories_) {
            facts_.erase(facts_.begin());
        }
        facts_.push_back(clean);
        out_msg = "Remembered: \"" + clean + "\".";
        return true;
    }

    int forget(std::string_view query)
    {
        std::string clean = sanitize(query, max_fact_len_);
        if (clean.empty() || detail::iequals(clean, "all")) {
            const int n = static_cast<int>(facts_.size());
            facts_.clear();
            return n;
        }
        int removed = 0;
        for (auto it = facts_.begin(); it != facts_.end();) {
            if (detail::icontains(*it, clean)) {
                it = facts_.erase(it);
                removed++;
            } else {
                ++it;
            }
        }
        return removed;
    }

    std::string list() const
    {
        if (facts_.empty()) {
            return "none";
        }
        std::string out;
        for (size_t i = 0; i < facts_.size(); ++i) {
            if (i > 0) {
                out += "; ";
            }
            out += facts_[i];
        }
        return out;
    }

    std::string search(std::string_view query) const
    {
        std::string clean = sanitize(query, max_fact_len_);
        if (clean.empty()) {
            return list();
        }
        std::string out;
        for (const auto &fact : facts_) {
            if (!detail::icontains(fact, clean)) {
                continue;
            }
            if (!out.empty()) {
                out += "; ";
            }
            out += fact;
        }
        return out.empty() ? std::string("none") : out;
    }

    std::string format_for_prompt(size_t max_chars = 1800) const
    {
        if (facts_.empty()) {
            return {};
        }
        // Include newest facts first if total exceeds max_chars so prompt stays bounded.
        std::vector<size_t> chosen;
        size_t used = 40;
        for (size_t idx = facts_.size(); idx > 0; --idx) {
            const size_t i = idx - 1;
            const size_t add = facts_[i].size() + 5;
            if (!chosen.empty() && used + add > max_chars) {
                break;
            }
            chosen.push_back(i);
            used += add;
        }
        std::reverse(chosen.begin(), chosen.end());
        std::string out = " Things you remember about the person:";
        for (size_t k = 0; k < chosen.size(); ++k) {
            out += (k == 0) ? " - " : "; - ";
            out += facts_[chosen[k]];
        }
        out += '.';
        return out;
    }

    std::string serialize() const
    {
        std::string out;
        for (size_t i = 0; i < facts_.size(); ++i) {
            if (i > 0) {
                out += '\n';
            }
            out += facts_[i];
        }
        return out;
    }

    void deserialize(std::string_view data)
    {
        facts_.clear();
        size_t pos = 0;
        while (pos < data.size() && facts_.size() < max_memories_) {
            const size_t nl = data.find('\n', pos);
            const std::string_view line = (nl == std::string_view::npos)
                ? data.substr(pos)
                : data.substr(pos, nl - pos);
            const std::string clean = sanitize(line, max_fact_len_);
            if (!clean.empty()) {
                facts_.push_back(clean);
            }
            if (nl == std::string_view::npos) {
                break;
            }
            pos = nl + 1;
        }
    }

    size_t count() const { return facts_.size(); }
    size_t capacity() const { return max_memories_; }

private:
    static std::string sanitize(std::string_view raw, size_t max_len)
    {
        std::string out;
        out.reserve(std::min(raw.size(), max_len));
        for (char ch : raw) {
            if (ch == '\r' || ch == '\n') {
                out += ' ';
                continue;
            }
            if (static_cast<unsigned char>(ch) < 0x20) {
                continue;
            }
            out += ch;
            if (out.size() >= max_len) {
                break;
            }
        }
        while (!out.empty() && std::isspace(static_cast<unsigned char>(out.front()))) {
            out.erase(out.begin());
        }
        while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) {
            out.pop_back();
        }
        return out;
    }

    size_t max_memories_ = MAX_MEMORIES;
    size_t max_fact_len_ = MAX_FACT_LEN;
    std::vector<std::string> facts_;
};

// User-defined persistent macro/tool store (saved in /storage/tools.txt FATFS with NVS fallback).
// Each tool holds up to 6 semicolon-separated `key=value` steps plus a persistent integer counter.
class CustomToolStore {
public:
    static constexpr size_t MAX_TOOLS = 12;
    static constexpr size_t MAX_STEPS = 6;
    static constexpr size_t MAX_NAME_LEN = 32;
    static constexpr size_t MAX_DESC_LEN = 96;
    static constexpr size_t MAX_STEPS_LEN = 220;

    struct Tool {
        std::string name;
        std::string description;
        std::string steps;
        int32_t counter = 0;
    };

    static std::vector<std::pair<std::string, std::string>> parse_steps(std::string_view raw)
    {
        std::vector<std::pair<std::string, std::string>> out;
        size_t pos = 0;
        while (pos < raw.size() && out.size() < MAX_STEPS) {
            const size_t semi = raw.find(';', pos);
            std::string_view tok = (semi == std::string_view::npos)
                ? raw.substr(pos)
                : raw.substr(pos, semi - pos);
            trim(tok);
            const size_t eq = tok.find('=');
            if (eq != std::string_view::npos) {
                std::string_view k = tok.substr(0, eq);
                std::string_view v = tok.substr(eq + 1);
                trim(k);
                trim(v);
                if (!k.empty() && !v.empty()) {
                    std::string kl;
                    kl.reserve(k.size());
                    for (char ch : k) {
                        kl.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
                    }
                    out.emplace_back(std::move(kl), std::string(v));
                }
            }
            if (semi == std::string_view::npos) {
                break;
            }
            pos = semi + 1;
        }
        return out;
    }

    bool create_or_update(
        std::string_view name,
        std::string_view description,
        std::string_view steps,
        std::string &out_msg
    )
    {
        const std::string cname = sanitize_field(name, MAX_NAME_LEN);
        const std::string cdesc = sanitize_field(description, MAX_DESC_LEN);
        const std::string csteps = sanitize_field(steps, MAX_STEPS_LEN);
        if (cname.empty()) {
            out_msg = "Custom tool needs a short name.";
            return false;
        }
        const auto parsed = parse_steps(csteps);
        if (parsed.empty()) {
            out_msg = "Custom tool needs at least one key=value step (e.g. brightness=20; volume=30; timer=60).";
            return false;
        }
        for (auto &t : tools_) {
            if (detail::iequals(t.name, cname)) {
                t.name = cname;
                t.description = cdesc;
                t.steps = csteps;
                out_msg = "Updated custom tool \"" + cname + "\".";
                return true;
            }
        }
        if (tools_.size() >= MAX_TOOLS) {
            out_msg = "Already saved 12 custom tools. Delete one before creating another.";
            return false;
        }
        tools_.push_back(Tool{cname, cdesc, csteps, 0});
        out_msg = "Saved custom tool \"" + cname + "\" (" + std::to_string(parsed.size()) +
                  (parsed.size() == 1 ? " step)." : " steps).");
        return true;
    }

    Tool *find_mut(std::string_view name)
    {
        std::string_view q = name;
        trim(q);
        if (q.empty()) {
            return nullptr;
        }
        for (auto &t : tools_) {
            if (detail::iequals(t.name, q)) {
                return &t;
            }
        }
        for (auto &t : tools_) {
            if (detail::icontains(t.name, q)) {
                return &t;
            }
        }
        return nullptr;
    }

    const Tool *find(std::string_view name) const
    {
        std::string_view q = name;
        trim(q);
        if (q.empty()) {
            return nullptr;
        }
        for (const auto &t : tools_) {
            if (detail::iequals(t.name, q)) {
                return &t;
            }
        }
        for (const auto &t : tools_) {
            if (detail::icontains(t.name, q)) {
                return &t;
            }
        }
        return nullptr;
    }

    bool remove(std::string_view name, std::string &out_msg)
    {
        std::string_view q = name;
        trim(q);
        if (detail::iequals(q, "all")) {
            const size_t n = tools_.size();
            tools_.clear();
            out_msg = "Deleted " + std::to_string(n) + " custom tools.";
            return n > 0;
        }
        for (auto it = tools_.begin(); it != tools_.end(); ++it) {
            if (detail::iequals(it->name, q) || detail::icontains(it->name, q)) {
                const std::string removed_name = it->name;
                tools_.erase(it);
                out_msg = "Deleted custom tool \"" + removed_name + "\".";
                return true;
            }
        }
        out_msg = "No custom tool matched \"" + std::string(q) + "\".";
        return false;
    }

    std::string list() const
    {
        if (tools_.empty()) {
            return "none";
        }
        std::string out;
        for (size_t i = 0; i < tools_.size(); ++i) {
            if (i > 0) {
                out += "; ";
            }
            out += tools_[i].name;
            if (!tools_[i].description.empty()) {
                out += " (" + tools_[i].description + ")";
            }
            if (tools_[i].counter != 0) {
                out += " [count=" + std::to_string(tools_[i].counter) + "]";
            }
        }
        return out;
    }

    std::string format_for_prompt(size_t max_chars = 900) const
    {
        if (tools_.empty()) {
            return {};
        }
        std::string out = " Saved custom user tools (run with custom_tool action='run'):";
        for (size_t i = 0; i < tools_.size(); ++i) {
            std::string entry = (i == 0 ? " " : "; ") + tools_[i].name;
            if (!tools_[i].description.empty()) {
                entry += " (" + tools_[i].description + ")";
            }
            if (out.size() + entry.size() + 1 > max_chars) {
                break;
            }
            out += entry;
        }
        out += '.';
        return out;
    }

    std::string serialize() const
    {
        std::string out;
        for (const auto &t : tools_) {
            out += t.name;
            out += '\t';
            out += std::to_string(t.counter);
            out += '\t';
            out += t.description;
            out += '\t';
            out += t.steps;
            out += '\n';
        }
        return out;
    }

    void deserialize(std::string_view data)
    {
        tools_.clear();
        size_t pos = 0;
        while (pos < data.size() && tools_.size() < MAX_TOOLS) {
            const size_t nl = data.find('\n', pos);
            const std::string_view line = (nl == std::string_view::npos)
                ? data.substr(pos)
                : data.substr(pos, nl - pos);
            const size_t t1 = line.find('\t');
            const size_t t2 = (t1 == std::string_view::npos) ? t1 : line.find('\t', t1 + 1);
            const size_t t3 = (t2 == std::string_view::npos) ? t2 : line.find('\t', t2 + 1);
            if (t1 != std::string_view::npos && t2 != std::string_view::npos && t3 != std::string_view::npos) {
                Tool tool;
                tool.name = sanitize_field(line.substr(0, t1), MAX_NAME_LEN);
                std::string cstr(line.substr(t1 + 1, t2 - t1 - 1));
                tool.counter = static_cast<int32_t>(std::strtol(cstr.c_str(), nullptr, 10));
                tool.description = sanitize_field(line.substr(t2 + 1, t3 - t2 - 1), MAX_DESC_LEN);
                tool.steps = sanitize_field(line.substr(t3 + 1), MAX_STEPS_LEN);
                if (!tool.name.empty() && !parse_steps(tool.steps).empty()) {
                    tools_.push_back(std::move(tool));
                }
            }
            if (nl == std::string_view::npos) {
                break;
            }
            pos = nl + 1;
        }
    }

    size_t count() const { return tools_.size(); }

private:
    static void trim(std::string_view &sv)
    {
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
            sv.remove_prefix(1);
        }
        while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
            sv.remove_suffix(1);
        }
    }

    static std::string sanitize_field(std::string_view raw, size_t max_len)
    {
        std::string out;
        out.reserve(std::min(raw.size(), max_len));
        for (char ch : raw) {
            if (ch == '\r' || ch == '\n' || ch == '\t') {
                out += ' ';
                continue;
            }
            if (static_cast<unsigned char>(ch) < 0x20) {
                continue;
            }
            out += ch;
            if (out.size() >= max_len) {
                break;
            }
        }
        std::string_view sv(out);
        trim(sv);
        return std::string(sv);
    }

    std::vector<Tool> tools_;
};

// Simple host-tested stopwatch supporting start/resume, pause/stop, laps (up to 8), and reset.
class Stopwatch {
public:
    static constexpr size_t MAX_LAPS = 8;

    static std::string format_ms(uint64_t ms)
    {
        if (ms < 60000ULL) {
            const uint64_t tenths = (ms + 50ULL) / 100ULL;
            return std::to_string(tenths / 10ULL) + "." + std::to_string(tenths % 10ULL) + " seconds";
        }
        return format_duration_sec(static_cast<uint32_t>((ms + 500ULL) / 1000ULL));
    }

    void start(uint64_t now_ms)
    {
        if (!running_) {
            start_ms_ = now_ms;
            running_ = true;
        }
    }

    bool lap(uint64_t now_ms, uint64_t &lap_ms_out)
    {
        if (!running_ || laps_.size() >= MAX_LAPS) {
            lap_ms_out = 0ULL;
            return false;
        }
        lap_ms_out = elapsed_ms(now_ms);
        laps_.push_back(lap_ms_out);
        return true;
    }

    bool stop(uint64_t now_ms, uint64_t &total_ms_out)
    {
        if (!running_) {
            total_ms_out = accumulated_ms_;
            return false;
        }
        accumulated_ms_ = elapsed_ms(now_ms);
        running_ = false;
        total_ms_out = accumulated_ms_;
        return true;
    }

    void reset()
    {
        running_ = false;
        start_ms_ = 0ULL;
        accumulated_ms_ = 0ULL;
        laps_.clear();
    }

    uint64_t elapsed_ms(uint64_t now_ms) const
    {
        if (!running_) {
            return accumulated_ms_;
        }
        return accumulated_ms_ + (now_ms >= start_ms_ ? (now_ms - start_ms_) : 0ULL);
    }

    bool is_running() const { return running_; }
    bool has_elapsed() const { return running_ || accumulated_ms_ > 0ULL; }
    size_t lap_count() const { return laps_.size(); }

    std::string describe(uint64_t now_ms) const
    {
        if (!running_ && accumulated_ms_ == 0ULL) {
            return "reset";
        }
        std::string out = std::string(running_ ? "running at " : "stopped at ") + format_ms(elapsed_ms(now_ms));
        if (!laps_.empty()) {
            out += " (" + std::to_string(laps_.size()) + (laps_.size() == 1 ? " lap)" : " laps)");
        }
        return out;
    }

private:
    bool running_ = false;
    uint64_t start_ms_ = 0ULL;
    uint64_t accumulated_ms_ = 0ULL;
    std::vector<uint64_t> laps_;
};

// ---------------------------------------------------------------- Fun Buddy Helpers & Simon Says Game

inline const char *accessory_name(int mode)
{
    switch (mode) {
    case 0: return "none";
    case 1: return "sunglasses";
    case 2: return "glasses";
    case 3: return "party";
    default: return "none";
    }
}

inline int parse_accessory(std::string_view input)
{
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) input.remove_prefix(1);
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) input.remove_suffix(1);
    if (detail::iequals(input, "none") || detail::iequals(input, "off") ||
        detail::iequals(input, "clear") || detail::iequals(input, "remove")) return 0;
    if (detail::iequals(input, "sunglasses") || detail::iequals(input, "shades") ||
        detail::iequals(input, "cool") || detail::iequals(input, "sun")) return 1;
    if (detail::iequals(input, "glasses") || detail::iequals(input, "reading") ||
        detail::iequals(input, "focus") || detail::iequals(input, "study") ||
        detail::iequals(input, "specs") || detail::iequals(input, "eyeglasses")) return 2;
    if (detail::iequals(input, "party") || detail::iequals(input, "hat") ||
        detail::iequals(input, "birthday") || detail::iequals(input, "party_hat")) return 3;
    return -1;
}

inline const char *treat_kind_name(int kind)
{
    switch (kind) {
    case 0: return "fish";
    case 1: return "cookie";
    case 2: return "berry";
    default: return "fish";
    }
}

inline int parse_treat_kind(std::string_view input)
{
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) input.remove_prefix(1);
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) input.remove_suffix(1);
    if (input.empty() || detail::iequals(input, "fish") || detail::iequals(input, "salmon") ||
        detail::iequals(input, "tuna") || detail::iequals(input, "sardine")) return 0;
    if (detail::iequals(input, "cookie") || detail::iequals(input, "biscuit") ||
        detail::iequals(input, "snack") || detail::iequals(input, "treat")) return 1;
    if (detail::iequals(input, "berry") || detail::iequals(input, "strawberry") ||
        detail::iequals(input, "fruit")) return 2;
    return 0;
}

inline int parse_weather_fx(std::string_view input)
{
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.front()))) input.remove_prefix(1);
    while (!input.empty() && std::isspace(static_cast<unsigned char>(input.back()))) input.remove_suffix(1);
    if (detail::iequals(input, "sun") || detail::iequals(input, "sunny") || detail::iequals(input, "sunbeams") || detail::iequals(input, "clear")) return 1;
    if (detail::iequals(input, "rain") || detail::iequals(input, "rainy") || detail::iequals(input, "drizzle") || detail::iequals(input, "storm")) return 2;
    if (detail::iequals(input, "snow") || detail::iequals(input, "snowy") || detail::iequals(input, "flurries")) return 3;
    if (detail::iequals(input, "disco") || detail::iequals(input, "party") || detail::iequals(input, "sparkles")) return 4;
    return 0;
}

inline std::string format_forecast_badge(int hi_f, int lo_f)
{
    std::string s = std::to_string(hi_f) + "/" + std::to_string(lo_f);
    if (s.size() + 2 <= 8) return s + "\xC2\xB0" "F";
    if (s.size() + 1 <= 8) return s + "F";
    return s.substr(0, 8);
}

// Maps a tap on the 360x360 round screen into Bezel Simon Says quadrants (0=TR, 1=BR, 2=BL, 3=TL; -1=center deadzone).
inline int simon_quadrant_from_xy(int x, int y)
{
    const int dx = x - 180;
    const int dy = y - 180;
    if (dx * dx + dy * dy < 22 * 22) return -1;
    if (dx >= 0 && dy < 0) return 0;   // Top-Right (Gold)
    if (dx >= 0 && dy >= 0) return 1;  // Bottom-Right (Emerald)
    if (dx < 0 && dy >= 0) return 2;   // Bottom-Left (Sky Blue)
    return 3;                          // Top-Left (Coral Pink)
}

class SimonGame {
public:
    enum class State { Idle = 0, Showing, WaitingInput, RoundClear, GameOver };
    static constexpr size_t MAX_SEQ = 32;

    void set_high_score(int best) { high_score_ = std::max(0, best); }
    int high_score() const { return high_score_; }
    int score() const { return score_; }
    bool is_active() const { return state_ != State::Idle && state_ != State::GameOver; }
    int lit_quad() const { return lit_quad_; }
    int flash_mode() const { return state_ == State::RoundClear ? 1 : (state_ == State::GameOver ? 2 : 0); }

    void start(uint32_t seed, uint64_t now_ms)
    {
        rng_ = seed ? seed : 0x51A09123u;
        seq_len_ = 0;
        show_idx_ = 0;
        input_idx_ = 0;
        score_ = 0;
        lit_quad_ = -1;
        state_ = State::Showing;
        next_step_ms_ = now_ms + 320ULL;
        lit_until_ms_ = 0ULL;
        append_step();
    }

    void stop()
    {
        state_ = State::Idle;
        lit_quad_ = -1;
        show_idx_ = 0;
        input_idx_ = 0;
    }

    // Advances playback / round-clear flashes. Outputs tone_to_play (0..3, or -1 if none) and round_won flag.
    void tick(uint64_t now_ms, int &tone_to_play, bool &round_won, bool &finished)
    {
        tone_to_play = -1;
        round_won = false;
        finished = false;
        if (state_ == State::Showing) {
            if (lit_quad_ >= 0 && now_ms >= lit_until_ms_) {
                lit_quad_ = -1;
                show_idx_++;
                next_step_ms_ = now_ms + 180ULL;
            } else if (lit_quad_ < 0 && now_ms >= next_step_ms_) {
                if (show_idx_ < seq_len_) {
                    lit_quad_ = static_cast<int>(seq_[show_idx_]);
                    tone_to_play = lit_quad_;
                    lit_until_ms_ = now_ms + 420ULL;
                } else {
                    state_ = State::WaitingInput;
                    input_idx_ = 0;
                    lit_quad_ = -1;
                }
            }
        } else if (state_ == State::WaitingInput) {
            if (lit_quad_ >= 0 && now_ms >= lit_until_ms_) {
                lit_quad_ = -1;
            }
        } else if (state_ == State::RoundClear) {
            if (now_ms >= next_step_ms_) {
                lit_quad_ = -1;
                if (seq_len_ >= MAX_SEQ) {
                    state_ = State::Idle;
                    finished = true;
                } else {
                    append_step();
                    show_idx_ = 0;
                    state_ = State::Showing;
                    next_step_ms_ = now_ms + 300ULL;
                }
            }
        } else if (state_ == State::GameOver) {
            if (now_ms >= next_step_ms_) {
                lit_quad_ = -1;
                state_ = State::Idle;
                finished = true;
            }
        }
    }

    // Handles a user quadrant tap. Returns true if the tap belonged to the active game.
    bool tap(int quad, uint64_t now_ms, int &tone_to_play, bool &round_won, bool &game_over, bool &new_best)
    {
        tone_to_play = -1;
        round_won = false;
        game_over = false;
        new_best = false;
        if (!is_active() || quad < 0 || quad > 3) return false;
        if (state_ != State::WaitingInput) return true;  // swallow taps while showing sequence
        lit_quad_ = quad;
        lit_until_ms_ = now_ms + 220ULL;
        if (static_cast<int>(seq_[input_idx_]) != quad) {
            state_ = State::GameOver;
            game_over = true;
            next_step_ms_ = now_ms + 1100ULL;
            return true;
        }
        tone_to_play = quad;
        input_idx_++;
        if (input_idx_ >= seq_len_) {
            score_ = static_cast<int>(seq_len_);
            if (score_ > high_score_) {
                high_score_ = score_;
                new_best = true;
            }
            round_won = true;
            state_ = State::RoundClear;
            next_step_ms_ = now_ms + 650ULL;
        }
        return true;
    }

private:
    void append_step()
    {
        if (seq_len_ >= MAX_SEQ) return;
        rng_ ^= rng_ << 13; rng_ ^= rng_ >> 17; rng_ ^= rng_ << 5;
        seq_[seq_len_++] = static_cast<uint8_t>(rng_ & 3u);
    }

    State state_ = State::Idle;
    uint32_t rng_ = 0x51A09123u;
    uint8_t seq_[MAX_SEQ]{};
    size_t seq_len_ = 0;
    size_t show_idx_ = 0;
    size_t input_idx_ = 0;
    int score_ = 0;
    int high_score_ = 0;
    int lit_quad_ = -1;
    uint64_t next_step_ms_ = 0ULL;
    uint64_t lit_until_ms_ = 0ULL;
};

} // namespace esp_brookesia::agent::device_tools
