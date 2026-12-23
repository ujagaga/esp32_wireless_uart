idf_component_register(SRCS "main.c" "wifi_cfg.c"
                       PRIV_REQUIRES wu_link usb esp_wifi esp_netif esp_event esp_http_server json
                       EMBED_TXTFILES "wifi_cfg.html")
