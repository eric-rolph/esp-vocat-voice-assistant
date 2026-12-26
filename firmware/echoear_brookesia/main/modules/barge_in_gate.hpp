// Prevents residual speaker echo and short room/handling noises from interrupting the assistant
// while keeping normal listening open and preserving the first syllable when a person barges in.
//
// Pure C++ without hardware dependencies so it is unit-tested on the host under ASan/UBSan.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace esp_brookesia::agent {

class BargeInGate {
public:
    struct Config {
        uint32_t sample_rate_hz = 24000;
        // 1st-order high-pass coefficient (~118 Hz at 24 kHz): strips DC, desk thumps & chassis bumps.
        float hpf_alpha = 0.97F;
        // How long after the last speaker audio we still treat residual echo as possible (DMA + room tail).
        uint64_t playback_tail_ms = 360;
        // Initial AEC convergence window when playback starts from silence.
        uint64_t playback_start_hold_ms = 700;
        // Hard Stage-1 suppression window right after playback starts (0 keeps legacy behavior).
        uint64_t hard_start_hold_ms = 0;
        // Extra threshold multiplier during playback_start_hold_ms.
        float start_hold_mult = 1.65F;
        // Minimum HPF RMS (on 16-bit 24 kHz post-VoiceInput audio) to consider barge-in during playback.
        float min_barge_in_rms = 650.0F;
        // Adaptive residual-echo floor bounds and multiplier.
        float initial_echo_floor = 180.0F;
        float echo_floor_min = 100.0F;
        float echo_floor_max = 450.0F;
        float echo_floor_mult = 2.4F;
        // Floor proportional to 600 ms peak-held speaker RMS (covers decoder + I2S DMA + room reverb delay).
        float speaker_echo_ratio = 0.24F;
        // Consecutive speech frames (60 ms each) required to confirm barge-in during playback.
        int confirm_frames_vad = 2;     // 120 ms after AFE VAD
        int confirm_frames_no_vad = 4;  // 240 ms when local AFE VAD explicitly reports silence
        // Optional dual-regime confirmation (0 disables to preserve legacy Config{} defaults).
        int confirm_frames_loud = 0;       // require extra frames when speaker is loud (3 = 180 ms kills plosive bursts)
        float loud_speaker_rms = 0.0F;     // peak speaker RMS separating loud active speech from pauses
        float quiet_barge_in_rms = 0.0F;   // gentler floor used during pauses/quiet speaker intervals
        float min_lf_energy_ratio = 0.0F;  // minimum core-voice (120 Hz-1.1 kHz) energy fraction of HPF output
        // Stage 2: sustained post-duck frames (60 ms each) required before firing response.cancel.
        int cancel_confirm_frames = 3;  // 180 ms default (live_v2 uses 2 = 120 ms)
        float cancel_min_zcr = 0.030F;  // live_v2 lowers to 0.020F for warm/deep human voices
        int post_duck_max_misses = 0;   // live_v2 uses 1-frame syllable dip grace
        uint64_t post_duck_settle_ms = 0;  // live_v2 waits for I2S DMA to drain pre-duck audio before Stage-2 check
        uint64_t post_unduck_hold_ms = 0;  // cooldown after a false-echo un-duck while speaker ramps back to unity
        bool hold_audio_until_cancel = false;  // live_v2 keeps mic held in pre-roll until Stage 2 verifies speech

        // Optional ambient room-noise adaptation (0 disables to preserve legacy Config{} defaults).
        float room_noise_mult = 0.0F;
        float room_noise_max = 0.0F;
        float initial_room_noise = 120.0F;

        enum class Mode : int { Normal = 0, Sensitive = 1, Strict = 2, Off = 3 };

        static Config live_v2() {
            Config c;
            c.playback_tail_ms = 480;
            c.playback_start_hold_ms = 900;
            c.hard_start_hold_ms = 650;
            c.start_hold_mult = 1.90F;
            c.min_barge_in_rms = 600.0F;
            c.quiet_barge_in_rms = 480.0F;
            c.loud_speaker_rms = 1200.0F;
            c.speaker_echo_ratio = 0.32F;
            c.confirm_frames_vad = 2;
            c.confirm_frames_loud = 3;
            c.min_lf_energy_ratio = 0.20F;
            c.cancel_confirm_frames = 2;
            c.cancel_min_zcr = 0.020F;
            c.post_duck_max_misses = 1;
            c.post_duck_settle_ms = 260;
            c.post_unduck_hold_ms = 550;
            c.hold_audio_until_cancel = true;
            c.max_pre_roll_frames = 12;
            c.room_noise_mult = 1.8F;
            c.room_noise_max = 500.0F;
            c.initial_room_noise = 120.0F;
            return c;
        }

        static Config for_mode(Mode mode) {
            Config c = live_v2();
            if (mode == Mode::Sensitive) {
                c.min_barge_in_rms = 450.0F;
                c.quiet_barge_in_rms = 360.0F;
                c.speaker_echo_ratio = 0.26F;
                c.confirm_frames_loud = 2;
                c.hard_start_hold_ms = 450;
                c.playback_start_hold_ms = 700;
                c.room_noise_mult = 1.6F;
            } else if (mode == Mode::Strict) {
                c.min_barge_in_rms = 850.0F;
                c.quiet_barge_in_rms = 700.0F;
                c.speaker_echo_ratio = 0.40F;
                c.confirm_frames_loud = 4;
                c.confirm_frames_vad = 3;
                c.cancel_confirm_frames = 3;
                c.hard_start_hold_ms = 900;
                c.playback_start_hold_ms = 1200;
                c.room_noise_mult = 2.0F;
            }
            return c;
        }
        // Extra RMS multiplier required to override a negative local AFE VAD.
        float no_vad_rms_mult = 1.25F;
        // Hangover to keep streaming after barge-in opens so speech pauses don't clip the user's turn.
        uint64_t hangover_ms = 600;
        // Max pre-roll frames kept so the start of an interrupting word is not clipped when confirmed.
        size_t max_pre_roll_frames = 5;
        // Spectral/temporal sanity bounds for human speech (at 24 kHz).
        float min_zcr = 0.008F;   // ~96 Hz
        float max_zcr = 0.34F;    // ~4.1 kHz
        // Minimum fraction of frame energy above the 120 Hz HPF (rejects 40-50 Hz thumps while passing deep voices).
        float min_hpf_energy_ratio = 0.35F;
        // Minimum number of 15 ms sub-frames (out of 4) with speech-level energy (rejects 15 ms clicks).
        int min_active_subframes = 2;
    };

    enum class Decision {
        PassThrough = 0,   // Listening at rest, or barge-in already open
        Suppressed,        // During playback: residual echo or unconfirmed noise replaced with silence
        BargeInTriggered,  // During playback: sustained human speech confirmed, pre-roll flushed
    };

    struct FrameStats {
        float rms = 0.0F;
        float threshold = 0.0F;
        float peak_speaker_rms = 0.0F;
        float zcr = 0.0F;
        float hpf_ratio = 1.0F;
        float lf_ratio = 1.0F;
        int active_subframes = 0;
        int confirm_frames = 0;
        bool in_playback = false;
        bool should_cancel_response = false;
        Decision decision = Decision::PassThrough;
    };

    BargeInGate() : BargeInGate(Config{}) {}
    explicit BargeInGate(const Config &config)
        : config_(config),
          echo_floor_(config.initial_echo_floor),
          room_noise_floor_(config.initial_room_noise) {}

    void set_config(const Config &config) {
        config_ = config;
        echo_floor_ = std::clamp(echo_floor_, config_.echo_floor_min, config_.echo_floor_max);
        if (config_.room_noise_max > 0.0F) {
            room_noise_floor_ = std::clamp(room_noise_floor_, 80.0F, config_.room_noise_max);
        } else {
            room_noise_floor_ = config_.initial_room_noise;
        }
    }

    void reset() {
        hpf_prev_in_ = 0.0F;
        hpf_prev_out_ = 0.0F;
        lpf_prev_out_ = 0.0F;
        was_speaking_ = false;
        last_speaking_ms_ = 0;
        playback_start_ms_ = 0;
        unduck_hold_until_ms_ = 0;
        barge_in_open_ = false;
        last_barge_in_ms_ = 0;
        confirm_frames_ = 0;
        post_duck_frames_ = 0;
        post_duck_misses_ = 0;
        cancel_fired_ = false;
        echo_floor_ = config_.initial_echo_floor;
        room_noise_floor_ = config_.initial_room_noise;
        speaker_hist_.fill(0.0F);
        speaker_hist_pos_ = 0;
        clear_pre_roll();
    }

    // Call when playback is explicitly cancelled (e.g. server VAD confirmed speech_started).
    void on_playback_stopped() {
        was_speaking_ = false;
        last_speaking_ms_ = 0;
        unduck_hold_until_ms_ = 0;
        barge_in_open_ = false;
        confirm_frames_ = 0;
        post_duck_frames_ = 0;
        post_duck_misses_ = 0;
        cancel_fired_ = false;
        speaker_hist_.fill(0.0F);
        speaker_hist_pos_ = 0;
        clear_pre_roll();
    }

    // Processes one 16-bit little-endian PCM frame and writes the output PCM bytes to `out` (clears `out` first).
    // When BargeInTriggered, `out` contains the buffered pre-roll frames followed by the current frame.
    // When Suppressed, `out` contains `size` zero bytes (silence) so server VAD stays cleanly silent.
    FrameStats process(
        const uint8_t *pcm,
        size_t size,
        bool is_speaking,
        bool afe_vad_known,
        bool afe_vad_speech,
        float speaker_rms,
        uint64_t now_ms,
        std::vector<uint8_t> &out
    ) {
        out.clear();
        FrameStats stats{};
        const size_t samples = size / 2;
        if (!pcm || samples == 0) {
            return stats;
        }

        // 1. Apply gentle 120 Hz HPF and gather frame energy/ZCR/subframe stats in one pass.
        cleaned_.resize(samples * 2);
        float raw_energy = 0.0F;
        float hpf_energy = 0.0F;
        float lf_energy = 0.0F;
        float sub_energy[4] = {0.0F, 0.0F, 0.0F, 0.0F};
        size_t sub_count[4] = {0, 0, 0, 0};
        uint32_t crossings = 0;
        const float alpha = config_.hpf_alpha;
        float prev_in = hpf_prev_in_;
        float prev_out = hpf_prev_out_;
        float lpf_prev = lpf_prev_out_;
        float prev_y = prev_out;
        uint8_t *dst = cleaned_.data();

        // Split into 4 exact contiguous sub-frames to eliminate (i * 4) / samples division per sample.
        for (size_t sub = 0; sub < 4; ++sub) {
            const size_t s_begin = (sub * samples + 3) / 4;
            const size_t s_end = ((sub + 1) * samples + 3) / 4;
            float se = 0.0F;
            for (size_t i = s_begin; i < s_end; ++i) {
                const float x = static_cast<float>(static_cast<int16_t>(
                    static_cast<uint16_t>(pcm[2 * i]) | (static_cast<uint16_t>(pcm[2 * i + 1]) << 8)
                ));
                const float y = alpha * (prev_out + x - prev_in);
                prev_in = x;
                prev_out = y;

                const float clamped = y < -32768.0F ? -32768.0F : (y > 32767.0F ? 32767.0F : y);
                const auto s16 = static_cast<int16_t>(clamped);
                dst[2 * i] = static_cast<uint8_t>(s16 & 0xFF);
                dst[2 * i + 1] = static_cast<uint8_t>((s16 >> 8) & 0xFF);

                raw_energy += x * x;
                const float y2 = clamped * clamped;
                se += y2;
                lpf_prev += 0.25F * (clamped - lpf_prev);
                lf_energy += lpf_prev * lpf_prev;

                if (i > 0 && ((prev_y >= 0.0F) != (clamped >= 0.0F))) {
                    crossings++;
                }
                prev_y = clamped;
            }
            sub_energy[sub] = se;
            sub_count[sub] = s_end - s_begin;
            hpf_energy += se;
        }
        hpf_prev_in_ = prev_in;
        hpf_prev_out_ = prev_out;
        lpf_prev_out_ = lpf_prev;

        const float rms = std::sqrt(hpf_energy / static_cast<float>(samples));
        const float zcr = samples > 1 ? static_cast<float>(crossings) / static_cast<float>(samples - 1) : 0.0F;
        const float hpf_ratio = raw_energy > 1.0F ? std::clamp(hpf_energy / raw_energy, 0.0F, 1.0F) : 1.0F;
        const float lf_ratio = hpf_energy > 1.0F ? std::clamp(lf_energy / hpf_energy, 0.0F, 1.0F) : 1.0F;
        stats.rms = rms;
        stats.zcr = zcr;
        stats.hpf_ratio = hpf_ratio;
        stats.lf_ratio = lf_ratio;

        // 2. Track playback state + acoustic tail + 360 ms delayed peak speaker envelope.
        speaker_hist_[speaker_hist_pos_] = is_speaking ? speaker_rms : 0.0F;
        speaker_hist_pos_ = (speaker_hist_pos_ + 1) % SPEAKER_HIST_FRAMES;
        float peak_speaker_rms = 0.0F;
        for (float v : speaker_hist_) {
            peak_speaker_rms = std::max(peak_speaker_rms, v);
        }
        stats.peak_speaker_rms = peak_speaker_rms;

        if (is_speaking) {
            if (!was_speaking_) {
                playback_start_ms_ = now_ms;
                unduck_hold_until_ms_ = 0;
                barge_in_open_ = false;
                confirm_frames_ = 0;
                post_duck_frames_ = 0;
                post_duck_misses_ = 0;
                cancel_fired_ = false;
                clear_pre_roll();
            }
            last_speaking_ms_ = now_ms;
        }
        was_speaking_ = is_speaking;

        const bool in_playback = is_speaking ||
            (last_speaking_ms_ != 0 && now_ms < last_speaking_ms_ + config_.playback_tail_ms);
        stats.in_playback = in_playback;

        // 3. Listening mode (not talking): pass HPF-cleaned audio straight through with zero delay.
        if (!in_playback) {
            if (config_.room_noise_mult > 0.0F && config_.room_noise_max > 0.0F &&
                (!afe_vad_known || !afe_vad_speech) && rms <= 900.0F) {
                const float alpha = rms > room_noise_floor_ ? 0.04F : 0.08F;
                room_noise_floor_ = std::clamp(
                    room_noise_floor_ + alpha * (rms - room_noise_floor_),
                    80.0F,
                    config_.room_noise_max
                );
            }
            barge_in_open_ = false;
            confirm_frames_ = 0;
            clear_pre_roll();
            out.assign(cleaned_.begin(), cleaned_.end());
            stats.decision = Decision::PassThrough;
            return stats;
        }

        // 4. Playback mode: compute dynamic threshold above residual echo & delayed peak speaker level.
        const bool speaker_loud = (config_.loud_speaker_rms > 0.0F) && (peak_speaker_rms > config_.loud_speaker_rms);
        const float base_rms_floor = (!speaker_loud && config_.quiet_barge_in_rms > 0.0F)
            ? config_.quiet_barge_in_rms
            : config_.min_barge_in_rms;
        const float room_thresh = config_.room_noise_mult > 0.0F
            ? (room_noise_floor_ * config_.room_noise_mult)
            : 0.0F;
        float thresh = std::max({
            base_rms_floor,
            room_thresh,
            echo_floor_ * config_.echo_floor_mult,
            peak_speaker_rms * config_.speaker_echo_ratio
        });
        if (now_ms < playback_start_ms_ + config_.playback_start_hold_ms ||
            now_ms < unduck_hold_until_ms_) {
            thresh *= config_.start_hold_mult;
        }
        stats.threshold = thresh;

        const float post_duck_thresh = std::max({
            config_.min_barge_in_rms * 0.55F,
            room_thresh * 0.70F,
            echo_floor_ * 1.45F,
            speaker_rms * config_.speaker_echo_ratio
        });
        const float active_thresh = barge_in_open_ ? post_duck_thresh : thresh;

        int active_subs = 0;
        const float sub_thresh = active_thresh * 0.55F;
        for (int k = 0; k < 4; ++k) {
            if (sub_count[k] > 0) {
                const float s_rms = std::sqrt(sub_energy[k] / static_cast<float>(sub_count[k]));
                if (s_rms >= sub_thresh) {
                    active_subs++;
                }
            }
        }
        stats.active_subframes = active_subs;

        // If barge-in already opened, run Verify-Before-Send (when hold_audio_until_cancel is enabled)
        // so zero residual echo ever reaches OpenAI's server VAD before Stage 2 confirms real speech.
        if (barge_in_open_) {
            if (config_.hold_audio_until_cancel && !cancel_fired_) {
                push_pre_roll(cleaned_);
                if (now_ms < barge_in_open_ms_ + config_.post_duck_settle_ms) {
                    last_barge_in_ms_ = now_ms;
                    out.assign(samples * 2, 0);
                    stats.decision = Decision::Suppressed;
                    return stats;
                }
                const bool vad_ok = !afe_vad_known || afe_vad_speech;
                if (rms >= post_duck_thresh && vad_ok && zcr >= config_.cancel_min_zcr &&
                    active_subs >= config_.min_active_subframes && hpf_ratio >= config_.min_hpf_energy_ratio &&
                    lf_ratio >= config_.min_lf_energy_ratio) {
                    post_duck_misses_ = 0;
                    post_duck_frames_++;
                    last_barge_in_ms_ = now_ms;
                    if (post_duck_frames_ >= config_.cancel_confirm_frames) {
                        cancel_fired_ = true;
                        stats.should_cancel_response = true;
                        flush_pre_roll(out);
                        stats.decision = Decision::PassThrough;
                        return stats;
                    }
                    out.assign(samples * 2, 0);
                    stats.decision = Decision::Suppressed;
                    return stats;
                }
                post_duck_misses_++;
                if (post_duck_misses_ > config_.post_duck_max_misses) {
                    post_duck_frames_ = 0;
                }
                if (post_duck_misses_ >= 3) {
                    // False echo confirmed (silence once speaker ducked): un-duck cleanly with zero bytes leaked.
                    barge_in_open_ = false;
                    unduck_hold_until_ms_ = now_ms + config_.post_unduck_hold_ms;
                    confirm_frames_ = 0;
                    post_duck_frames_ = 0;
                    post_duck_misses_ = 0;
                    clear_pre_roll();
                }
                out.assign(samples * 2, 0);
                stats.decision = Decision::Suppressed;
                return stats;
            }
            if (rms >= post_duck_thresh || (afe_vad_known && afe_vad_speech)) {
                last_barge_in_ms_ = now_ms;
            }
            if (!cancel_fired_ && now_ms >= barge_in_open_ms_ + config_.post_duck_settle_ms) {
                const bool vad_ok = !afe_vad_known || afe_vad_speech;
                if (rms >= post_duck_thresh && vad_ok && zcr >= config_.cancel_min_zcr &&
                    active_subs >= config_.min_active_subframes && hpf_ratio >= config_.min_hpf_energy_ratio &&
                    lf_ratio >= config_.min_lf_energy_ratio) {
                    post_duck_misses_ = 0;
                    post_duck_frames_++;
                    if (post_duck_frames_ >= config_.cancel_confirm_frames) {
                        cancel_fired_ = true;
                        stats.should_cancel_response = true;
                    }
                } else if (++post_duck_misses_ > config_.post_duck_max_misses) {
                    post_duck_frames_ = 0;
                    post_duck_misses_ = 0;
                }
            }
            out.assign(cleaned_.begin(), cleaned_.end());
            if (now_ms >= last_barge_in_ms_ + config_.hangover_ms) {
                barge_in_open_ = false;
                confirm_frames_ = 0;
                post_duck_frames_ = 0;
                post_duck_misses_ = 0;
                cancel_fired_ = false;
            }
            stats.decision = Decision::PassThrough;
            return stats;
        }

        const bool vad_agrees = !afe_vad_known || afe_vad_speech;
        const float req_rms = vad_agrees ? thresh : (thresh * config_.no_vad_rms_mult);
        const int vad_need = (speaker_loud && config_.confirm_frames_loud > 0)
            ? config_.confirm_frames_loud
            : config_.confirm_frames_vad;
        const int need_frames = vad_agrees ? vad_need : config_.confirm_frames_no_vad;

        const bool is_candidate =
            (now_ms >= playback_start_ms_ + config_.hard_start_hold_ms) &&
            (rms >= req_rms) &&
            (active_subs >= config_.min_active_subframes) &&
            (zcr >= config_.min_zcr && zcr <= config_.max_zcr) &&
            (hpf_ratio >= config_.min_hpf_energy_ratio) &&
            (lf_ratio >= config_.min_lf_energy_ratio);

        if (is_candidate) {
            confirm_frames_++;
            stats.confirm_frames = confirm_frames_;
            push_pre_roll(cleaned_);
            if (confirm_frames_ >= need_frames) {
                barge_in_open_ = true;
                barge_in_open_ms_ = now_ms;
                last_barge_in_ms_ = now_ms;
                post_duck_frames_ = 0;
                post_duck_misses_ = 0;
                cancel_fired_ = false;
                if (config_.hold_audio_until_cancel) {
                    out.assign(samples * 2, 0);
                } else {
                    flush_pre_roll(out);
                }
                stats.decision = Decision::BargeInTriggered;
                return stats;
            }
            out.assign(samples * 2, 0);
            stats.decision = Decision::Suppressed;
            return stats;
        }

        // Not a barge-in candidate: reset confirmation, update spike-safe echo floor, keep 1 lead-in frame.
        confirm_frames_ = 0;
        stats.confirm_frames = 0;
        if (is_speaking) {
            const float sample_rms = std::min(rms, thresh);
            const float alpha = sample_rms > echo_floor_ ? 0.08F : 0.03F;
            echo_floor_ = std::clamp(
                echo_floor_ + alpha * (sample_rms - echo_floor_),
                config_.echo_floor_min,
                config_.echo_floor_max
            );
        }
        clear_pre_roll();
        push_pre_roll(cleaned_);
        out.assign(samples * 2, 0);
        stats.decision = Decision::Suppressed;
        return stats;
    }

    // Scales playback PCM (-5.2 dB default for legacy callers; live PlaySpeech uses limit_duck_and_rms at 0.55F).
    static void limit_playback_for_aec(
        uint8_t *pcm,
        size_t size,
        float scale = 0.55F,
        float knee = 12000.0F,
        float ceiling = 16000.0F
    ) {
        if (!pcm || size < 2) {
            return;
        }
        const float room = std::max(1.0F, ceiling - knee);
        const size_t samples = size / 2;
        for (size_t i = 0; i < samples; ++i) {
            const float x = static_cast<float>(static_cast<int16_t>(
                static_cast<uint16_t>(pcm[2 * i]) | (static_cast<uint16_t>(pcm[2 * i + 1]) << 8)
            ));
            float v = x * scale;
            if (v > knee) {
                const float over = v - knee;
                v = knee + room * over / (room + over);
            } else if (v < -knee) {
                const float over = -v - knee;
                v = -(knee + room * over / (room + over));
            }
            const auto s16 = static_cast<int16_t>(v < -32768.0F ? -32768.0F : (v > 32767.0F ? 32767.0F : v));
            pcm[2 * i] = static_cast<uint8_t>(s16 & 0xFF);
            pcm[2 * i + 1] = static_cast<uint8_t>((s16 >> 8) & 0xFF);
        }
    }

    // Fused single-pass playback stage: verified linear AEC soft limiter (scale=0.55F, knee=12000, ceiling=16000)
    // keeps the 3 W speaker below the enclosure/ES7210 vibration cliff while Verify-Before-Send blocks any stray echo.
    static float limit_duck_and_rms(
        uint8_t *pcm,
        size_t size,
        float current_gain,
        float target_gain,
        float &rms_out,
        float scale = 0.55F,
        float knee = 12000.0F,
        float ceiling = 16000.0F
    ) {
        if (!pcm || size < 2) {
            rms_out = 0.0F;
            return target_gain;
        }
        const float room = std::max(1.0F, ceiling - knee);
        const size_t samples = size / 2;
        const bool flat_unity = std::fabs(target_gain - current_gain) < 1e-4F && std::fabs(target_gain - 1.0F) < 1e-4F;
        const float step_g = flat_unity ? 0.0F : (target_gain - current_gain) / static_cast<float>(samples);
        float g = flat_unity ? 1.0F : current_gain;
        float energy = 0.0F;
        size_t energy_count = 0;

        for (size_t i = 0; i < samples; ++i) {
            const float x = static_cast<float>(static_cast<int16_t>(
                static_cast<uint16_t>(pcm[2 * i]) | (static_cast<uint16_t>(pcm[2 * i + 1]) << 8)
            ));
            float v = x * scale;
            if (v > knee) {
                const float over = v - knee;
                v = knee + room * over / (room + over);
            } else if (v < -knee) {
                const float over = -v - knee;
                v = -(knee + room * over / (room + over));
            }
            if (!flat_unity) {
                g += step_g;
                v *= g;
            }
            const float clamped = v < -32768.0F ? -32768.0F : (v > 32767.0F ? 32767.0F : v);
            const auto s16 = static_cast<int16_t>(clamped);
            pcm[2 * i] = static_cast<uint8_t>(s16 & 0xFF);
            pcm[2 * i + 1] = static_cast<uint8_t>((s16 >> 8) & 0xFF);
            if ((i & 3U) == 0U) {
                const float fs = static_cast<float>(s16);
                energy += fs * fs;
                energy_count++;
            }
        }
        rms_out = energy_count > 0 ? std::sqrt(energy / static_cast<float>(energy_count)) : 0.0F;
        return target_gain;
    }

    // Smoothly ramps playback gain sample-by-sample from current_gain to target_gain across one PCM chunk
    // so soft barge-in ducking (-15 dB) has zero clicks or pops.
    static float duck_playback_smooth(
        uint8_t *pcm,
        size_t size,
        float current_gain,
        float target_gain
    ) {
        if (!pcm || size < 2) {
            return target_gain;
        }
        if (std::fabs(target_gain - current_gain) < 1e-4F && std::fabs(target_gain - 1.0F) < 1e-4F) {
            return target_gain;
        }
        const size_t samples = size / 2;
        const float inv = 1.0F / static_cast<float>(samples);
        const float delta = target_gain - current_gain;
        for (size_t i = 0; i < samples; ++i) {
            const float g = current_gain + delta * (static_cast<float>(i + 1) * inv);
            const float x = static_cast<float>(static_cast<int16_t>(
                static_cast<uint16_t>(pcm[2 * i]) | (static_cast<uint16_t>(pcm[2 * i + 1]) << 8)
            ));
            const auto s16 = static_cast<int16_t>(std::clamp(x * g, -32768.0F, 32767.0F));
            pcm[2 * i] = static_cast<uint8_t>(s16 & 0xFF);
            pcm[2 * i + 1] = static_cast<uint8_t>((s16 >> 8) & 0xFF);
        }
        return target_gain;
    }

    float echo_floor() const { return echo_floor_; }
    float room_noise_floor() const { return room_noise_floor_; }
    bool is_barge_in_open() const { return barge_in_open_; }

private:
    static constexpr size_t MAX_SLOTS = 14;
    static constexpr size_t SPEAKER_HIST_FRAMES = 10;  // 600 ms sliding peak covering playback FIFO + room tail

    void clear_pre_roll() {
        pre_head_ = 0;
        pre_count_ = 0;
    }

    void push_pre_roll(const std::vector<uint8_t> &frame) {
        const size_t cap = std::min(config_.max_pre_roll_frames, MAX_SLOTS);
        if (cap == 0) {
            return;
        }
        size_t idx = (pre_head_ + pre_count_) % cap;
        if (pre_count_ == cap) {
            idx = pre_head_;
            pre_head_ = (pre_head_ + 1) % cap;
        } else {
            pre_count_++;
        }
        pre_slots_[idx].assign(frame.begin(), frame.end());
    }

    void flush_pre_roll(std::vector<uint8_t> &out) {
        const size_t cap = std::min(config_.max_pre_roll_frames, MAX_SLOTS);
        if (cap == 0 || pre_count_ == 0) {
            return;
        }
        size_t total = 0;
        for (size_t i = 0; i < pre_count_; ++i) {
            total += pre_slots_[(pre_head_ + i) % cap].size();
        }
        out.reserve(total);
        for (size_t i = 0; i < pre_count_; ++i) {
            const auto &f = pre_slots_[(pre_head_ + i) % cap];
            out.insert(out.end(), f.begin(), f.end());
        }
        clear_pre_roll();
    }

    Config config_{};
    float hpf_prev_in_ = 0.0F;
    float hpf_prev_out_ = 0.0F;
    float lpf_prev_out_ = 0.0F;
    bool was_speaking_ = false;
    uint64_t last_speaking_ms_ = 0;
    uint64_t playback_start_ms_ = 0;
    uint64_t unduck_hold_until_ms_ = 0;
    bool barge_in_open_ = false;
    uint64_t barge_in_open_ms_ = 0;
    uint64_t last_barge_in_ms_ = 0;
    int confirm_frames_ = 0;
    int post_duck_frames_ = 0;
    int post_duck_misses_ = 0;
    bool cancel_fired_ = false;
    float echo_floor_ = 180.0F;
    float room_noise_floor_ = 120.0F;
    std::array<float, SPEAKER_HIST_FRAMES> speaker_hist_{};
    size_t speaker_hist_pos_ = 0;
    std::vector<uint8_t> cleaned_;
    std::array<std::vector<uint8_t>, MAX_SLOTS> pre_slots_;
    size_t pre_head_ = 0;
    size_t pre_count_ = 0;
};

} // namespace esp_brookesia::agent
