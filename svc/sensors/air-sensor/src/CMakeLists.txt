idf_component_register(SRCS "main.c" "pairing.c" "mqtt_pub.c"
                       PRIV_REQUIRES bt esp_driver_gpio esp_driver_i2c esp_driver_usb_serial_jtag esp_event esp_hw_support esp_netif esp_pm esp_wifi nvs_flash)
