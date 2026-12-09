idf_component_register(
    SRCS "um_backup.c"
    INCLUDE_DIRS "include"
    REQUIRES "esp_http_server"
    PRIV_REQUIRES "um_webserver" "um_storage"
)
