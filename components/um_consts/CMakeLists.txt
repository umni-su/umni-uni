idf_component_register(
    SRCS "um_consts.c"
    INCLUDE_DIRS "include"
    REQUIRES um_events
    PRIV_REQUIRES um_storage
)
