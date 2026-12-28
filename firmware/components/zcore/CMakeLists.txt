idf_component_register(
    SRCS "zc_core.c" "zc_wifi.c" "zc_web.c" "zc_mqtt.c" "zc_radio.c" "zc_improv.c" "zc_recent.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common esp_http_server
    PRIV_REQUIRES nvs_flash esp_wifi esp_netif esp_event esp_http_server esp_http_client esp-tls
                  mbedtls mqtt json app_update esp_timer esp_app_format mdns lwip esp_partition)

# The page is stored gzip-packed: a third of the size, in memory and over the air. Browsers unpack it.
set(page ${CMAKE_CURRENT_BINARY_DIR}/index.html.gz)
add_custom_command(OUTPUT ${page} DEPENDS ${COMPONENT_DIR}/www/index.html VERBATIM
    COMMAND python -c "import gzip,sys;open(sys.argv[2],'wb').write(gzip.compress(open(sys.argv[1],'rb').read(),9,mtime=0))" ${COMPONENT_DIR}/www/index.html ${page})
add_custom_target(zcore_page DEPENDS ${page})
add_dependencies(${COMPONENT_LIB} zcore_page)
target_add_binary_data(${COMPONENT_LIB} ${page} BINARY)
