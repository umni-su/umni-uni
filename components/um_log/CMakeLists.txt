idf_component_register(
    SRCS "um_log.c"
    INCLUDE_DIRS "include"
    REQUIRES "log esp_timer"
    PRIV_REQUIRES "um_storage"
)
