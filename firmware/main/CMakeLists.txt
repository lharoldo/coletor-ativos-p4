idf_component_register(SRCS "coletor_main.c"
                       PRIV_REQUIRES esp_netif esp_eth esp_event esp_timer lwip nvs_flash esp_http_server app_update esp_app_format bootloader_support esp_partition
                       INCLUDE_DIRS ".")
