idf_component_register(
    SRCS "src/render.c" "src/render_panel.c" "src/font_cjk_data.c"
    INCLUDE_DIRS "include"
    REQUIRES bsp plog esp_lcd esp_timer
)
