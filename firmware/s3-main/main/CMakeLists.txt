idf_component_register(
    SRCS "main.c" "power.c" "amp.c" "audio.c" "eq.c" "level_core.c" "level.c" "netwatch.c" "crashlog.c" "leds.c" "lightshow.c" "keys.c" "sensors.c" "radar.c" "radar_core.c" "mic.c" "btlink.c" "net.c" "slim.c" "radioplay.c" "dlna.c" "diag.c" "voice.c" "voice_core.c" "micdsp.c" "wake.c" "ww_core.cpp" "spin.cpp"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_i2s esp_driver_gpio esp_driver_rmt esp_driver_i2c esp_driver_uart esp_adc
             esp_timer console esp_driver_usb_serial_jtag nvs_flash app_update esp-serial-flasher zlink zcore zresample esp_audio_codec sendspin-cpp airplay spotify json nvs_flash esp_http_server mdns esp_wifi esp_partition esp-tls mbedtls esp-tflite-micro esp-micro-speech-features)

# crashes are written into the log that survives the restart (crashlog.c)
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
