file(GLOB_RECURSE SRCS "${CMAKE_CURRENT_LIST_DIR}/*.cpp" "${CMAKE_CURRENT_LIST_DIR}/*.c")
set(EMBEDDED_FILES "")

if (CONFIG_EXAMPLE_AGENTS_COZE_PRIVATE_KEY_FILE_PATH)
    if (NOT EXISTS ${CMAKE_CURRENT_LIST_DIR}/${CONFIG_EXAMPLE_AGENTS_COZE_PRIVATE_KEY_FILE_PATH})
        message(FATAL_ERROR "Coze Private Key file not found: ${CONFIG_EXAMPLE_AGENTS_COZE_PRIVATE_KEY_FILE_PATH}")
    endif()
    list(APPEND EMBEDDED_FILES ${CONFIG_EXAMPLE_AGENTS_COZE_PRIVATE_KEY_FILE_PATH})
    message(STATUS "Coze Private Key Path: ${CONFIG_EXAMPLE_AGENTS_COZE_PRIVATE_KEY_FILE_PATH}")
endif()

idf_component_register(
    SRCS ${SRCS}
    INCLUDE_DIRS "."
    EMBED_TXTFILES ${EMBEDDED_FILES}
    REQUIRES esp_websocket_client mbedtls
    PRIV_REQUIRES espressif__esp_board_manager espressif__esp-sr nvs_flash esp_wifi fatfs esp_http_client
)

# modules/echo_canceller.cpp chooses the full duplex echo canceller, disables AGC pumping, and tightens AFE VAD.
target_link_options(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=afe_config_init" "SHELL:-u __wrap_afe_config_init"
    "-Wl,--wrap=afe_config_print" "SHELL:-u __wrap_afe_config_print"
)

# The face is drawn pixel by pixel, so it is always built for speed.
set_source_files_properties("${CMAKE_CURRENT_LIST_DIR}/modules/face/face.c" PROPERTIES
    COMPILE_OPTIONS "-O3;-ffast-math"
    COMPILE_DEFINITIONS "FACE_SWAP_BYTES=1"
)

spiffs_create_partition_image(spiffs_data ../spiffs FLASH_IN_PROJECT)

set(ASSETS_PARTITION_NAME "anim_icon")
set(ASSETS_BIN_NAME ${ASSETS_PARTITION_NAME})
set(SUPPORTED_RESOLUTIONS "320_240" "360_360" "1024_600")
set(DEFAULT_RESOLUTION "320_240")
set(RESOLUTION "${CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_H_RES}_${CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_V_RES}")
# Use an exact asset resolution when available. Otherwise, choose the largest supported
# resolution that does not exceed the configured panel size, then fall back to the default.
if (NOT RESOLUTION IN_LIST SUPPORTED_RESOLUTIONS)
    set(SELECTED_RESOLUTION "")
    set(SELECTED_RESOLUTION_SCORE "")
    foreach(candidate_resolution IN LISTS SUPPORTED_RESOLUTIONS)
        string(REPLACE "_" ";" candidate_resolution_parts "${candidate_resolution}")
        list(GET candidate_resolution_parts 0 candidate_h_res)
        list(GET candidate_resolution_parts 1 candidate_v_res)

        if (
            (candidate_h_res LESS_EQUAL CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_H_RES) AND
            (candidate_v_res LESS_EQUAL CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_V_RES)
        )
            math(EXPR candidate_h_delta
                "${CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_H_RES} - ${candidate_h_res}"
            )
            math(EXPR candidate_v_delta
                "${CONFIG_BROOKESIA_HAL_ADAPTOR_DISPLAY_LCD_PANEL_V_RES} - ${candidate_v_res}"
            )
            math(EXPR candidate_score "${candidate_h_delta} + ${candidate_v_delta}")

            if (SELECTED_RESOLUTION STREQUAL "")
                set(SELECTED_RESOLUTION "${candidate_resolution}")
                set(SELECTED_RESOLUTION_SCORE "${candidate_score}")
            elseif (candidate_score LESS SELECTED_RESOLUTION_SCORE)
                set(SELECTED_RESOLUTION "${candidate_resolution}")
                set(SELECTED_RESOLUTION_SCORE "${candidate_score}")
            endif()
        endif()
    endforeach()

    if (SELECTED_RESOLUTION STREQUAL "")
        message(
            WARNING
            "Unsupported asset resolution '${RESOLUTION}', using default '${DEFAULT_RESOLUTION}' "
            "(supported: ${SUPPORTED_RESOLUTIONS})"
        )
        set(RESOLUTION "${DEFAULT_RESOLUTION}")
    else()
        message(
            WARNING
            "Unsupported asset resolution '${RESOLUTION}', using nearest '${SELECTED_RESOLUTION}' "
            "(supported: ${SUPPORTED_RESOLUTIONS})"
        )
        set(RESOLUTION "${SELECTED_RESOLUTION}")
    endif()
endif()
message(STATUS "Asset Resolution: ${RESOLUTION}")
set(ASSETS_FILE "${CMAKE_BINARY_DIR}/${ASSETS_BIN_NAME}.bin")

# Use this project's emote.json, which adds "listening" and "speaking", with the layout from
# esp_emote_assets. The component supplies everything else (animations, icons, font, wake word model).
get_component_path("esp_emote_assets" EMOTE_ASSETS_PATH)
set(EMOTE_OVERLAY_PATH "${CMAKE_BINARY_DIR}/emote_assets")
set(EMOTE_OVERLAY_JSON "${EMOTE_OVERLAY_PATH}/${RESOLUTION}/emote.json")
configure_file("${CMAKE_CURRENT_LIST_DIR}/../emote_assets/emote.json" "${EMOTE_OVERLAY_JSON}" COPYONLY)
configure_file("${EMOTE_ASSETS_PATH}/${RESOLUTION}/layout.json"
    "${EMOTE_OVERLAY_PATH}/${RESOLUTION}/layout.json" COPYONLY)
build_speaker_assets_bin(${ASSETS_BIN_NAME} ${RESOLUTION} ${ASSETS_FILE} ${CONFIG_MMAP_FILE_NAME_LENGTH}
    ${EMOTE_OVERLAY_PATH})
add_custom_command(OUTPUT ${ASSETS_FILE} APPEND DEPENDS ${EMOTE_OVERLAY_JSON})
message(STATUS "Generated emote assets: ${ASSETS_FILE} -> ${ASSETS_PARTITION_NAME} partition")
esptool_py_flash_to_partition(flash ${ASSETS_PARTITION_NAME} "${ASSETS_FILE}")

target_compile_definitions(${COMPONENT_LIB} PRIVATE
    ASSETS_PARTITION_NAME="${ASSETS_PARTITION_NAME}"
)

#
# The following WiFi credentials are used for CI test. Please ignore them if you are not running CI test.
#
if(DEFINED ENV{CI_TEST_WIFI_2_4G_AP1_SSID})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        CI_TEST_WIFI_2_4G_AP1_SSID="$ENV{CI_TEST_WIFI_2_4G_AP1_SSID}"
    )
endif()
if(DEFINED ENV{CI_TEST_WIFI_2_4G_AP1_PSW})
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        CI_TEST_WIFI_2_4G_AP1_PSW="$ENV{CI_TEST_WIFI_2_4G_AP1_PSW}"
    )
endif()
