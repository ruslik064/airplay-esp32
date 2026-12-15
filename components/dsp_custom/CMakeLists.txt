idf_component_register(
    SRCS "dsp_custom.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES dsp_bridge nvs_flash
)