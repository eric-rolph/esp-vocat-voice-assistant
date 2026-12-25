// Fast handling of the messages that carry sound, which are nearly all of them.
//
// A general JSON parser copies such a message, and mbed TLS decodes Base64 slowly on purpose, because it is
// made for secret keys. Together they took so much time that the face stood still while an answer came in.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace sound_message {

inline constexpr char LETTERS[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
inline constexpr uint8_t NO_LETTER = 0x80;

inline constexpr std::array<uint8_t, 256> VALUES = [] {
    std::array<uint8_t, 256> values{};
    for (auto &value : values) {
        value = NO_LETTER;
    }
    for (uint8_t i = 0; i < 64; i++) {
        values[static_cast<uint8_t>(LETTERS[i])] = i;
    }
    return values;
}();

// Returns the number of bytes, or nothing if the text isn't Base64 or doesn't fit.
inline std::optional<size_t> decode(std::string_view text, uint8_t *out, size_t room)
{
    if (text.size() % 4 != 0) {
        return std::nullopt;
    }
    size_t padding = 0;
    while (padding < 2 && padding < text.size() && text[text.size() - 1 - padding] == '=') {
        padding++;
    }
    const size_t size = text.size() / 4 * 3 - padding;
    if (size > room) {
        return std::nullopt;
    }
    const auto *in = reinterpret_cast<const uint8_t *>(text.data());
    const size_t groups = text.size() / 4 - (padding > 0 ? 1 : 0);
    uint8_t bad = 0;
    for (size_t i = 0; i < groups; i++, in += 4, out += 3) {
        const uint8_t a = VALUES[in[0]];
        const uint8_t b = VALUES[in[1]];
        const uint8_t c = VALUES[in[2]];
        const uint8_t d = VALUES[in[3]];
        bad |= a | b | c | d;
        const uint32_t bits = (static_cast<uint32_t>(a) << 18) | (static_cast<uint32_t>(b) << 12) |
                              (static_cast<uint32_t>(c) << 6) | static_cast<uint32_t>(d);
        out[0] = static_cast<uint8_t>(bits >> 16);
        out[1] = static_cast<uint8_t>(bits >> 8);
        out[2] = static_cast<uint8_t>(bits);
    }
    if (padding > 0) {
        const uint8_t a = VALUES[in[0]];
        const uint8_t b = VALUES[in[1]];
        const uint8_t c = padding == 1 ? VALUES[in[2]] : 0;
        bad |= a | b | c;
        out[0] = static_cast<uint8_t>((a << 2) | (b >> 4));
        if (padding == 1) {
            out[1] = static_cast<uint8_t>((b << 4) | (c >> 2));
        }
    }
    return (bad & NO_LETTER) ? std::nullopt : std::optional<size_t>(size);
}

// Writes the text without an end mark. Returns its length, or 0 if it doesn't fit.
inline size_t encode(const uint8_t *data, size_t size, char *out, size_t room)
{
    const size_t length = (size + 2) / 3 * 4;
    if (length > room) {
        return 0;
    }
    size_t i = 0;
    for (; i + 2 < size; i += 3) {
        const uint32_t bits = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
        *out++ = LETTERS[bits >> 18];
        *out++ = LETTERS[(bits >> 12) & 63];
        *out++ = LETTERS[(bits >> 6) & 63];
        *out++ = LETTERS[bits & 63];
    }
    if (i < size) {
        const bool has_two = i + 1 < size;
        const uint32_t bits = (data[i] << 16) | (has_two ? data[i + 1] << 8 : 0);
        *out++ = LETTERS[bits >> 18];
        *out++ = LETTERS[(bits >> 12) & 63];
        *out++ = has_two ? LETTERS[(bits >> 6) & 63] : '=';
        *out++ = '=';
    }
    return length;
}

struct Sound {
    std::string_view response_id;
    std::string_view item_id;
    std::string_view base64;
};

// The text of a field whose value is a plain string: no escapes, and only one field of that name.
inline std::optional<std::string_view> field(std::string_view json, std::string_view quoted_name)
{
    size_t at = json.find(quoted_name);
    if (at == std::string_view::npos) {
        return std::nullopt;
    }
    at += quoted_name.size();
    const auto skip_spaces = [&] {
        while (at < json.size() && (json[at] == ' ' || json[at] == '\n' || json[at] == '\t' || json[at] == '\r')) {
            at++;
        }
    };
    skip_spaces();
    if (at >= json.size() || json[at] != ':') {
        return std::nullopt;
    }
    at++;
    skip_spaces();
    if (at >= json.size() || json[at] != '"') {
        return std::nullopt;
    }
    at++;
    const size_t end = json.find('"', at);
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    return json.substr(at, end - at);
}

// The parts of a message with a piece of the answer's sound. Nothing: it is another message, or an unusual
// one, and needs the JSON parser.
inline std::optional<Sound> read(std::string_view json)
{
    // The sound is long and holds no quotes, so look at the short text before it first.
    const size_t name = json.find("\"delta\"");
    if (name == std::string_view::npos) {
        return std::nullopt;
    }
    const auto base64 = field(json.substr(name), "\"delta\"");
    if (!base64 || base64->find('\\') != std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view before = json.substr(0, name);
    const std::string_view after = json.substr(base64->data() + base64->size() - json.data());
    const auto find = [&](std::string_view quoted_name) {
        const auto value = field(before, quoted_name);
        return value ? value : field(after, quoted_name);
    };
    const auto type = find("\"type\"");
    if (!type || (*type != "response.output_audio.delta" && *type != "response.audio.delta")) {
        return std::nullopt;
    }
    return Sound{find("\"response_id\"").value_or(""), find("\"item_id\"").value_or(""), *base64};
}

} // namespace sound_message
