idf_component_register(
    SRCS "um_dashboard.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES um_consts um_storage um_opentherm
)
