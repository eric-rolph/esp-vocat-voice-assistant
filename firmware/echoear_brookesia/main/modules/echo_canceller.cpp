// Lets the assistant hear you while it talks.
//
// The audio component starts Espressif's audio front end for speech recognition. Its echo canceller leaves so much
// of the assistant's own voice behind that the assistant took it for a person and interrupted itself. The full
// duplex one is made for talking and listening at the same time, but the component has no setting for it, so the
// linker sends the component's call here (see --wrap in CMakeLists.txt).
#include <cstring>

#include "esp_afe_config.h"
#include "esp_log.h"

extern "C" afe_config_t *__real_afe_config_init(
    const char *input_format, srmodel_list_t *models, afe_type_t type, afe_mode_t mode
);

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
    config->aec_mode = AEC_MODE_FD_HIGH_PERF;
    config->aec_nlp_level = AEC_NLP_LEVEL_AGGR;
    ESP_LOGI("EchoCanceller", "Full duplex, channels %s, filter length %d", input_format, config->aec_filter_length);
    return config;
}
