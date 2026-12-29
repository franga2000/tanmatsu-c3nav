set(srcs main.c map.c api.c http.c locate.c net.c search.c)
if(CONFIG_C3NAV_WIFI_RTT)
    list(APPEND srcs ftm.c)
endif()
idf_component_register(
    SRCS ${srcs}
    PRIV_REQUIRES badge-bsp cjson esp-hosted-tanmatsu libwebp esp_http_client esp-tls mbedtls esp_timer esp_wifi esp_netif nvs_flash
    INCLUDE_DIRS "."
    EMBED_FILES ../metadata/metadata.json ../metadata/icon16.png ../metadata/icon32.png ../metadata/icon64.png)
