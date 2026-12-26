// Lets the assistant hear you while it talks, without mistaking its own voice or room noise for speech.
//
// The audio component starts Espressif's audio front end for speech recognition. Its echo canceller leaves so much
// of the assistant's own voice behind that the assistant took it for a person and interrupted itself. It also leaves
// AGC on, which pumps up residual echo and background noise right before VoiceInput boosts the signal. Linker wrappers
// (--wrap in CMakeLists.txt) switch to the full duplex front end and fix the final AFE settings before creation.
// Local WebRTC noise suppression is kept off: running it inside afe_feed pushes Core 1 past 100% real-time load, and
// OpenAI's Realtime API already applies far-field noise reduction server-side.
#include <cstring>

#include "esp_afe_config.h"
#include "esp_log.h"

extern "C" afe_config_t *__real_afe_config_init(
    const char *input_format, srmodel_list_t *models, afe_type_t type, afe_mode_t mode
);

extern "C" void __real_afe_config_print(const afe_config_t *afe_config);

extern "C" afe_config_t *__wrap_afe_config_init(
    const char *input_format, srmodel_list_t *models, afe_type_t type, afe_mode_t mode
)
{
    const bool has_reference = input_format && strchr(input_format, 'R');
    if (type != AFE_TYPE_SR || !has_reference) {
        return __real_afe_config_init(input_format, models, type, mode);
    }
    afe_config_t *config = __real_afe_config_init(input_format, models, AFE_TYPE_FD, mode);
    if (!config) {
        return __real_afe_config_init(input_format, models, type, mode);
    }
    // The low cost one needs about 10 KB more internal memory, which the connection to OpenAI can't spare.
    // AGGR NLP removes nonlinear 3W-speaker cavity harmonics so post-duck echo drops to near-zero (0 false commits),
    // while vad_min_speech_ms=64 plus Verify-Before-Send keeps barge-in fast and quiet-speech friendly.
    config->aec_mode = AEC_MODE_FD_HIGH_PERF;
    config->aec_nlp_level = AEC_NLP_LEVEL_AGGR;
    ESP_LOGI("EchoCanceller", "Full duplex, channels %s, filter length %d, NLP AGGR", input_format, config->aec_filter_length);
    return config;
}

extern "C" void __wrap_afe_config_print(const afe_config_t *afe_config)
{
    if (afe_config && afe_config->afe_type == AFE_TYPE_FD && afe_config->pcm_config.ref_num > 0) {
        // av_processor allocates afe_cfg on the heap and mutates se_init/agc_init/vad_* right after
        // afe_config_init(), then prints it immediately before create_from_config().
        auto *cfg = const_cast<afe_config_t *>(afe_config);
        if (cfg->pcm_config.mic_num <= 1) {
            cfg->se_init = false;  // 2-mic BSS does not apply to a single active microphone
        }
        cfg->ns_init = false;      // avoid Core 1 starvation; server-side far_field NR handles background noise
        // Disable AFE AGC so quiet pauses and residual echo are not amplified before VoiceInput's fixed gain.
        cfg->agc_init = false;
        cfg->vad_mode = VAD_MODE_2;  // responsive on real speech over playback while BargeInGate rejects echo
        cfg->vad_min_speech_ms = 64;  // fast trigger on natural barge-in while Verify-Before-Send checks post-duck speech
    }
    __real_afe_config_print(afe_config);
}
