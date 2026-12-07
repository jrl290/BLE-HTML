# blehtml_wifi.c and loader_files.c are only linked into an application that calls blehtml_wifi_start().
idf_component_register(SRCS "blehtml.c" "blehtml_wifi.c" "loader_files.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bt
                       PRIV_REQUIRES nvs_flash json mbedtls esp_timer esp_wifi esp_netif esp_event esp_http_server lwip)
