idf_component_register(SRCS "wu_link.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_wifi esp_event esp_netif nvs_flash mbedtls)

if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/wu_key.h")
    message(FATAL_ERROR "wu_key.h missing: run tools/build_*.sh (it generates the shared key once)")
endif()
