# AirPlay 2 receiver core from rbouteiller/airplay-esp32 (GPL-3.0-or-later with the Espressif
# binary-component exception, non-commercial; see LICENSE, LICENSE-EXCEPTION, SOURCE.txt).
# Only the protocol, pairing, timing and decoding are used; audio goes to the box's own mixer
# through src/zamp_glue.c.
file(GLOB_RECURSE AP_SRCS "${CMAKE_CURRENT_LIST_DIR}/src/*.c")
idf_component_register(
    SRCS ${AP_SRCS}
    INCLUDE_DIRS "include"
    LDFRAGMENTS "linker.lf"
    REQUIRES esp_common esp_timer freertos
    PRIV_REQUIRES zresample libsodium mbedtls mdns esp_audio_codec nvs_flash esp_http_client esp_app_format
                  lwip esp_netif esp_wifi esp_hw_support log)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    CONFIG_OUTPUT_SAMPLE_RATE_HZ=44100 CONFIG_RESAMPLER_TAPS=28 CONFIG_ENABLE_AIRPLAY_ARTWORK=1)
target_compile_options(${COMPONENT_LIB} PRIVATE "-include${CMAKE_CURRENT_LIST_DIR}/include/ap_task.h" -Wno-unused-function -Wno-unused-variable -Wno-format-truncation)
