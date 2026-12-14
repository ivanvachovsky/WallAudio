# WallAudio — Zumungo Streamer-Amp

In-wall Wi-Fi / Bluetooth streamer-amplifier.

- **Install firmware from the browser:** https://ivanvachovsky.github.io/WallAudio/ (Chrome or Edge, board on USB)
- `firmware/` — source (ESP-IDF 5.5)
  - `s3-main/` — main firmware for the ESP32-S3 (embeds the Bluetooth chip's firmware and flashes it)
  - `bt-receiver/` — Bluetooth receiver for the ESP32 on the back board
  - `components/zcore/` — network side shared by all builds: Wi-Fi setup, settings page, MQTT / Home Assistant, internet radio
  - `components/zlink/` — UART protocol between the two chips
  - `wifi-test/` — the network side on a plain ESP32 dev board, with simulated hardware
- `docs/` — the web installer (GitHub Pages)

Build: `. $IDF_PATH/export.sh && cd firmware/<project> && idf.py build`
