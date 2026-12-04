# esp_wifi_remote 1.6.5

`espressif/esp_wifi_remote` 1.6.5 (Apache-2.0, commit ad549729), the version Tasmota pins.
Only needed with ESP-IDF 5.5: IDF 6.1 carries the same layer in `esp_wifi/remote`, and this
component then registers empty. Only the `idf_v5.5` sources and Kconfig are kept.

Newmota change: `CMakeLists.txt` does not require `esp-tls`. The sources do not use it, and it
brings the SDK's mbedTLS into the build.
