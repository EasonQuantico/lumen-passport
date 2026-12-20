idf_component_register(
    SRCS "src/power_guard.c" "src/power_batt.c"
    INCLUDE_DIRS "include"
    REQUIRES bsp plog esp_timer
)
