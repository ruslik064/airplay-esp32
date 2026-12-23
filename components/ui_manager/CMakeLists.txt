idf_component_register(
    SRCS "ui_manager.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES display ir_remote dsp_control reflex_uart settings
)