idf_component_register(
    SRCS "reflex_uart.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_driver_uart
)