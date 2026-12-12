idf_component_register(
    SRCS "um_webhooks.c"
    INCLUDE_DIRS "include"
    REQUIRES "esp_http_client mbedtls um_nvs"
)