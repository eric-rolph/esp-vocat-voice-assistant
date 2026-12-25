// Turns the sound of the voice into mouth movements.
//
// Speech arrives from the server faster than it is played, so every 20 ms of it becomes one small
// entry in a list, and the mouth reads the list at the pace of the loudspeaker.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

class VoiceMouth {
public:
    struct Pose {
        float level = 0;     // how far open, 0 to 1
        float shape = 0.5F;  // 0 round as in "oo", 1 wide as in "ee"
    };

    struct Config {
        uint32_t sample_rate_hz = 24000;
        uint32_t start_delay_ms = 90;  // from handing over the first sound to hearing it
        size_t max_entries = 9000;     // three minutes of speech
    };

    static constexpr uint32_t ENTRY_MS = 20;

    VoiceMouth(): VoiceMouth(Config{}) {}
    explicit VoiceMouth(const Config &config):
        config_(config), samples_per_entry_(config.sample_rate_hz * ENTRY_MS / 1000)
    {
        entries_.reserve(config.max_entries);  // once, so that talking never has to look for memory
    }

    // Adds 16-bit little-endian sound. A piece may end anywhere, even in the middle of a sample.
    void push(const uint8_t *data, size_t size, uint64_t now_ms)
    {
        if (!data || size == 0) {
            return;
        }
        if (now_ms >= end_ms()) {  // a new answer, or the sound ran dry
            stop();
            start_ms_ = now_ms + config_.start_delay_ms;
        }
        size_t i = 0;
        if (has_half_) {
            add_sample(static_cast<int16_t>(half_ | (data[i++] << 8)));
            has_half_ = false;
        }
        for (; i + 1 < size; i += 2) {
            add_sample(static_cast<int16_t>(data[i] | (data[i + 1] << 8)));
        }
        if (i < size) {
            half_ = data[i];
            has_half_ = true;
        }
    }

    void stop()
    {
        entries_.clear();
        start_ms_ = 0;
        count_ = 0;
        energy_i_ = rise_i_ = 0;
        last_i_ = 0;
        has_half_ = false;
    }

    bool is_talking(uint64_t now_ms) const
    {
        return !entries_.empty() && now_ms < end_ms();
    }

    // The mouth at this moment. It opens a little early, as people's mouths do.
    Pose at(uint64_t now_ms) const
    {
        static constexpr uint64_t EARLY_MS = 40;
        const uint64_t t = now_ms + EARLY_MS;
        if (!is_talking(now_ms) || t < start_ms_) {
            return {};
        }
        const size_t i = static_cast<size_t>((t - start_ms_) / ENTRY_MS);
        if (i >= entries_.size()) {
            return {};
        }
        return {entries_[i].level / 255.0F, entries_[i].shape / 255.0F};
    }

private:
    struct Entry {
        uint8_t level;
        uint8_t shape;
    };

    uint64_t end_ms() const
    {
        return start_ms_ + entries_.size() * ENTRY_MS;
    }

    void add_sample(int16_t sample)
    {
        // Integer accumulation avoids 48,000 float ops/sec inside websocket_task; convert once per 20 ms window.
        const int32_t v = sample;
        const int32_t d = v - last_i_;
        last_i_ = v;
        energy_i_ += static_cast<uint64_t>(static_cast<int64_t>(v) * v);
        rise_i_ += static_cast<uint64_t>(static_cast<int64_t>(d) * d);
        if (++count_ < samples_per_entry_) {
            return;
        }

        const float energy = static_cast<float>(energy_i_);
        const float rise = static_cast<float>(rise_i_);
        const float loud = std::sqrt(energy / static_cast<float>(count_));
        // Follows how loud this voice usually is, so quiet and loud voices both use the whole mouth.
        usual_ = std::max({loud, usual_ * 0.998F, 900.0F});
        const float level = std::clamp((loud / usual_ - 0.06F) / 0.80F, 0.0F, 1.0F);
        // Quick changes mean a bright sound: low for "oo", higher for "ee", highest for "s".
        const float bright = std::log10(std::max(rise, 1.0F) / std::max(energy, 1.0F));
        const float shape = level > 0 ? std::clamp((bright + 2.3F) / 1.7F, 0.0F, 1.0F) : 0.5F;
        const float hiss = std::clamp((bright + 0.45F) / 0.5F, 0.0F, 1.0F);  // teeth nearly closed
        if (entries_.size() < config_.max_entries) {
            entries_.push_back({
                static_cast<uint8_t>(std::pow(level, 0.8F) * (1.0F - 0.65F * hiss) * 255.0F),
                static_cast<uint8_t>(shape * 255.0F),
            });
        }
        count_ = 0;
        energy_i_ = rise_i_ = 0;
    }

    Config config_;
    uint32_t samples_per_entry_;
    std::vector<Entry> entries_;
    uint64_t start_ms_ = 0;
    uint32_t count_ = 0;
    uint64_t energy_i_ = 0;
    uint64_t rise_i_ = 0;
    int32_t last_i_ = 0;
    float usual_ = 0;
    uint8_t half_ = 0;
    bool has_half_ = false;
};
