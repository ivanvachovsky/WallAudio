idf_component_register(
    SRCS "main.c" "resampler.c"
    INCLUDE_DIRS "."
    REQUIRES bt nvs_flash esp_driver_uart esp_driver_i2s esp_timer app_update zlink)
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
