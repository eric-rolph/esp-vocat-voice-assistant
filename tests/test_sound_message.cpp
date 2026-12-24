// Tests the fast handling of the messages that carry sound.
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

#include "sound_message.hpp"

namespace {

using namespace sound_message;

std::string text_of(const std::string &data)
{
    std::string out(data.size() * 2 + 4, '?');
    out.resize(encode(reinterpret_cast<const uint8_t *>(data.data()), data.size(), out.data(), out.size()));
    return out;
}

std::string data_of(std::string_view text)
{
    std::string out(text.size() + 1, '?');
    const auto size = decode(text, reinterpret_cast<uint8_t *>(out.data()), out.size());
    return size ? out.substr(0, *size) : "invalid";
}

void test_base64()
{
    // The examples of RFC 4648
    const char *examples[][2] = {{"", ""}, {"f", "Zg=="}, {"fo", "Zm8="}, {"foo", "Zm9v"}, {"foob", "Zm9vYg=="},
                                 {"fooba", "Zm9vYmE="}, {"foobar", "Zm9vYmFy"}};
    for (const auto &[data, text] : examples) {
        assert(text_of(data) == text && data_of(text) == data);
    }
    std::string all;
    for (int i = 0; i < 1000; i++) {
        all.push_back(static_cast<char>(i * 7 + i / 256));
        assert(data_of(text_of(all)) == all);
    }
    assert(text_of("\xfb\xff\xfe") == "+//+");

    for (const char *wrong : {"Zg=", "Zg", "Z===", "====", "Zm9*", "Zm 9", "=m9v", "Zg==Zg==", "Zm9\xff"}) {
        assert(data_of(wrong) == "invalid");
    }
    uint8_t small[2];
    char short_text[7];
    assert(!decode("Zm9v", small, sizeof(small)) && decode("Zm8=", small, sizeof(small)) == 2);
    assert(encode(small, 2, short_text, 3) == 0);
}

void test_messages()
{
    const auto sound = read(R"({"type":"response.output_audio.delta","event_id":"e1","response_id":"r1","item_id":"i1",)"
                            R"("output_index":0,"content_index":0,"delta":"Zm9v","obfuscation":"x"})");
    assert(sound && sound->response_id == "r1" && sound->item_id == "i1" && sound->base64 == "Zm9v");
    const auto turned = read(R"({ "delta" : "Zm9v", "item_id": "i2", "type" : "response.audio.delta" })");
    assert(turned && turned->item_id == "i2" && turned->response_id.empty() && turned->base64 == "Zm9v");

    assert(!read(R"({"type":"response.output_audio_transcript.delta","item_id":"i1","delta":"Hello \"you\""})"));
    assert(!read(R"({"type":"response.done","response":{"id":"r1"}})"));
    assert(!read(R"({"type":"response.output_audio.delta","delta":null})"));
    assert(!read(R"({"type":"response.output_audio.delta","delta":"Zm9)"));
    assert(!read(R"({"type":"response.output_audio.delta","delta":"Zm9\/"})"));
    assert(!read("") && !read("\"delta\"") && !read("\"delta\":"));
}

} // namespace

int main()
{
    test_base64();
    test_messages();
    std::puts("All sound message tests passed");
}
