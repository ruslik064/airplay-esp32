idf_component_register(
    SRCS "adau1467.c" "sigma_tcp.c" "dsp_selfboot.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_driver_spi esp_driver_gpio lwip
)