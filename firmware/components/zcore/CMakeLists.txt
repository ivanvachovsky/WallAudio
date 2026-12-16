idf_component_register(
    SRCS "zc_core.c" "zc_wifi.c" "zc_web.c" "zc_mqtt.c" "zc_radio.c" "zc_improv.c" "zc_recent.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common esp_http_server
    PRIV_REQUIRES nvs_flash esp_wifi esp_netif esp_event esp_http_server esp_http_client esp-tls
                  mbedtls mqtt json app_update esp_timer esp_app_format mdns lwip esp_partition
    EMBED_TXTFILES "www/index.html")
