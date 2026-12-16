# Spotify Connect: cspot + bell (maintained copy from squeezelite-esp32, see SOURCE.txt),
# with the Zumungo bridge zspot.cpp. Personal use (see the licence notes in cspot/).
set(CMAKE_CXX_STANDARD 20)
idf_component_register(
    SRCS "zspot.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
    PRIV_REQUIRES zcore zresample mbedtls mdns nvs_flash esp_http_server esp_timer esp_hw_support json
    LDFRAGMENTS "linker.lf")
set(BELL_DISABLE_CODECS ON)
set(BELL_DISABLE_SINKS ON)
set(BELL_DISABLE_FMT ON)
set(BELL_DISABLE_REGEX ON)
set(BELL_ONLY_CJSON ON)
set(BELL_DISABLE_MQTT ON)
set(BELL_DISABLE_WEBSERVER ON)
set(CSPOT_TARGET_ESP32 ON)
set(BELL_EXTERNAL_CJSON "idf::json" CACHE STRING "provide own CJSON")
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/cspot ${CMAKE_CURRENT_BINARY_DIR}/cspot)
target_link_libraries(${COMPONENT_LIB} PRIVATE cspot)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-unused-variable)
# a few bell/cspot files rely on <cstring> arriving through other headers
target_compile_options(bell PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-include;cstring>")
target_compile_options(cspot PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-include;cstring>")
