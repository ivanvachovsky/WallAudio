idf_component_register(
    SRCS "main.c" "power.c" "amp.c" "audio.c" "leds.c" "keys.c" "sensors.c" "mic.c" "btlink.c" "net.c" "slim.c" "radioplay.c" "spin.cpp"
    INCLUDE_DIRS "."
    REQUIRES esp_driver_i2s esp_driver_gpio esp_driver_rmt esp_driver_i2c esp_driver_uart esp_adc
             esp_timer console esp_driver_usb_serial_jtag nvs_flash app_update esp-serial-flasher zlink zcore zresample esp_audio_codec sendspin-cpp mdns esp_wifi
    EMBED_FILES "btfw/bt_boot.bin" "btfw/bt_ptab.bin" "btfw/bt_app.bin")
