if(IDF_TARGET STREQUAL "esp32s3")
    set(indicator_src "s3_indicators.c")
    set(indicator_deps esp_driver_rmt esp_driver_ledc)
endif()

idf_component_register(
    SRCS "probe.c" "local_ota.c" "vehicle_status.c" "usb_provision.c" "local_admin.c" "local_http.c" "vehicle_operation.c" "local_wifi.c" "vehicle_control.c"
         "ble_proximity.c" "ble_monitor.c" "ble_vehicle.c" "micro_diag.c" "event_log.c" "boot_button.c"
         "key_store.c" "byd_legacy_table.c" "byd_legacy_crypto.c" "byd_legacy_frames.c" "byd_legacy_ble.c"
         "byd_ble_dk.c" "byd_ble_dk_codec.c" ${indicator_src}
    PRIV_REQUIRES app_update bootloader_support bt esp_app_format esp_coex esp_driver_gpio esp_driver_uart
                  esp_driver_usb_serial_jtag esp_event esp_http_client esp_http_server
                  esp_netif esp_partition esp_timer esp_wifi json lwip mbedtls nvs_flash ${indicator_deps}
    EMBED_TXTFILES "admin.html" "micro_diag.html"
)
