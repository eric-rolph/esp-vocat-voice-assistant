// Tests the store between the server's speech and the loudspeaker.
#include <cassert>
#include <cstdio>
#include <vector>

#include "speech_buffer.hpp"

namespace {

std::vector<uint8_t> memory(20000);

void test_order_across_the_end()
{
    SpeechBuffer speech(memory.data(), memory.size());
    uint8_t next_in = 0;
    uint8_t next_out = 0;
    size_t in = 0;
    size_t out = 0;
    std::vector<uint8_t> piece;
    for (int round = 0; round < 400; round++) {
        piece.assign(1 + (round * 977) % 6000, 0);
        for (auto &byte : piece) {
            byte = next_in++;
        }
        const size_t taken = speech.push(piece.data(), piece.size(), 1000);
        next_in = static_cast<uint8_t>(next_in - (piece.size() - taken));  // the rest comes again
        in += taken;
        assert(speech.size() == in - out && speech.size() <= memory.size());
        uint8_t played[1920];
        const size_t count = speech.take(played, sizeof(played), 5000);
        for (size_t i = 0; i < count; i++) {
            assert(played[i] == next_out++);
        }
        out += count;
    }
    assert(out > 5 * memory.size());
}

void test_start()
{
    SpeechBuffer speech(memory.data(), memory.size());
    const std::vector<uint8_t> sound(SpeechBuffer::START_BYTES, 1);
    uint8_t played[1920];
    assert(speech.take(played, sizeof(played), 1000) == 0);

    // It waits for a little sound first...
    assert(speech.push(sound.data(), 2000, 1000) == 2000);
    assert(speech.take(played, sizeof(played), 1100) == 0);
    speech.push(sound.data(), sound.size() - 2000, 1120);
    assert(speech.take(played, sizeof(played), 1121) == sizeof(played));

    // ...but plays an answer of one short word too.
    speech.clear();
    speech.push(sound.data(), 1000, 3000);
    assert(speech.take(played, sizeof(played), 3000 + SpeechBuffer::START_MS - 1) == 0);
    assert(speech.take(played, sizeof(played), 3000 + SpeechBuffer::START_MS) == 1000);
    assert(speech.take(played, sizeof(played), 3300) == 0);
}

void test_interruption()
{
    SpeechBuffer speech(memory.data(), memory.size());
    const std::vector<uint8_t> sound(30000, 7);
    assert(speech.push(sound.data(), sound.size(), 1000) == memory.size());
    assert(speech.push(sound.data(), 100, 1000) == 0);
    uint8_t played[1920];
    assert(speech.take(played, sizeof(played), 1000) == sizeof(played));
    speech.clear();
    assert(speech.size() == 0 && speech.take(played, sizeof(played), 9000) == 0);
}

void test_push_immediate()
{
    SpeechBuffer speech(memory.data(), memory.size());
    const std::vector<uint8_t> chime(1200, 3);
    uint8_t played[1920];
    // Regular push buffers below START_BYTES.
    assert(speech.push(chime.data(), chime.size(), 1000) == chime.size());
    assert(speech.take(played, sizeof(played), 1000) == 0);
    speech.clear();
    // push_immediate starts playback at 0 ms delay even below START_BYTES.
    assert(speech.push_immediate(chime.data(), chime.size(), 2000) == chime.size());
    assert(speech.take(played, sizeof(played), 2000) == chime.size());
    assert(speech.take(played, sizeof(played), 2010) == 0);
}

} // namespace

int main()
{
    test_order_across_the_end();
    test_start();
    test_interruption();
    test_push_immediate();
    std::puts("All speech buffer tests passed");
}
