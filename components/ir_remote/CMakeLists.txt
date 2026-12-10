idf_component_register(
    SRCS "ir_remote.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_driver_rmt esp_timer
)