idf_component_register(
    SRCS "um_sockets.c"
    INCLUDE_DIRS "include"
    REQUIRES "esp_timer esp_netif mbedtls"
    PRIV_REQUIRES "um_nvs nvs_flash"
)