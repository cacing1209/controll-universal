idf_component_register(SRCS "eth_uplink.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_netif
                       PRIV_REQUIRES link_proto controller_log esp_eth esp_event esp_http_client esp_driver_gpio
                                     mbedtls esp_wifi esp_timer nvs_flash)
