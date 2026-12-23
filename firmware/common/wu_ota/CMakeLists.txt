idf_component_register(SRCS "wu_ota.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES wu_link esp_http_client esp_https_ota mbedtls app_update esp_system)
