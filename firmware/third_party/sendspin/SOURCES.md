Sendspin client and its libraries, copied from GitHub (the Espressif component registry is not reachable from the build machine).
- sendspin-cpp            github.com/Sendspin/sendspin-cpp            tag v0.8.0 (9331ace) - last release before the Sendspin 1.0.0-rc1 protocol, matching Music Assistant 2.10
- esphome__micro-flac     github.com/esphome-libs/micro-flac           tag v0.2.0
- esphome__micro-opus     github.com/esphome-libs/micro-opus           tag v0.4.1 (opus v1.6.1, micro-ogg-demuxer v1.2.0)
- bblanchon__arduinojson  github.com/bblanchon/ArduinoJson             tag v7.4.2
- espressif__esp_websocket_client github.com/espressif/esp-protocols  master (component version 1.8.0)
Folder names follow the registry's names because sendspin-cpp requires them by those names.

Local change: sendspin-cpp/CMakeLists.txt lists the two decoders in REQUIRES unconditionally (needed without the component manager).
