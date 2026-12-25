// Offline custom wake-word engine ("Hey Mango") built on ESP-SR MultiNet7 English (mn7_en).
// WakeChunkBuffer is pure C++ so it is unit-tested on the host under ASan/UBSan.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace esp_brookesia::agent {

class WakeChunkBuffer {
public:
    explicit WakeChunkBuffer(size_t chunk_samples = 512)
        : chunk_samples_(chunk_samples > 0 ? chunk_samples : 512) {}

    void set_chunk_samples(size_t chunk_samples)
    {
        chunk_samples_ = chunk_samples > 0 ? chunk_samples : 512;
        reset();
    }

    size_t chunk_samples() const { return chunk_samples_; }
    size_t available_samples() const { return samples_.size() - read_pos_; }

    void reset()
    {
        samples_.clear();
        read_pos_ = 0;
    }

    void push_pcm16_le(const uint8_t *pcm, size_t size, float gain = 1.0F)
    {
        if (!pcm || size < 2) {
            return;
        }
        const size_t n = size / 2;
        if (read_pos_ > 0 && read_pos_ >= chunk_samples_) {
            samples_.erase(samples_.begin(), samples_.begin() + static_cast<std::ptrdiff_t>(read_pos_));
            read_pos_ = 0;
        }
        samples_.reserve(samples_.size() + n);
        for (size_t i = 0; i < n; ++i) {
            const float raw = static_cast<float>(static_cast<int16_t>(
                static_cast<uint16_t>(pcm[2 * i]) | (static_cast<uint16_t>(pcm[2 * i + 1]) << 8)
            ));
            const float scaled = std::clamp(raw * gain, -32768.0F, 32767.0F);
            samples_.push_back(static_cast<int16_t>(scaled));
        }
    }

    bool pop_chunk(int16_t *out)
    {
        if (!out || available_samples() < chunk_samples_) {
            return false;
        }
        std::copy_n(samples_.data() + read_pos_, chunk_samples_, out);
        read_pos_ += chunk_samples_;
        if (read_pos_ == samples_.size()) {
            samples_.clear();
            read_pos_ = 0;
        }
        return true;
    }

private:
    size_t chunk_samples_ = 512;
    std::vector<int16_t> samples_;
    size_t read_pos_ = 0;
};

class WakeWord {
public:
    WakeWord() = default;
    ~WakeWord();

    bool init();
    void deinit();
    void reset();
    bool is_ready() const { return ready_; }

    // Feeds 16 kHz mono 16-bit LE PCM (raw AFE output). Returns true when a wake phrase triggers.
    bool feed(
        const uint8_t *pcm16k,
        size_t size,
        float gain,
        std::string &matched_phrase,
        float &matched_prob
    );

private:
    bool ready_ = false;
    void *models_ = nullptr;
    void *mn_iface_ = nullptr;
    void *mn_data_ = nullptr;
    WakeChunkBuffer chunk_buf_{512};
    std::vector<int16_t> chunk_;
};

} // namespace esp_brookesia::agent
