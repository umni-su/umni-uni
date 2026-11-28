idf_component_register(
    SRCS "um_cron.c"
    INCLUDE_DIRS "include"
    REQUIRES "cjson um_helpers um_storage um_capabilities um_dio um_opentherm um_opencollectors"
)
