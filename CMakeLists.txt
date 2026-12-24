idf_component_register(SRCS "bridge.c" "relay.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_event esp_netif esp_timer esp_wifi nvs_flash lwip)
