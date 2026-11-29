idf_component_register(
    SRCS "um_rf433_config.c" "um_rf433.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_event esp_timer um_capabilities
)