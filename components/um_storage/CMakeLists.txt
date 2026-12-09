idf_component_register(
    SRCS "um_storage.c"
    INCLUDE_DIRS "include"
    REQUIRES "spiffs" "esp_partition"
    PRIV_REQUIRES "cjson"
)
