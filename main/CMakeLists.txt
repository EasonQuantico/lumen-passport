# main/CMakeLists.txt
# 主组件:入口 + 状态机 + 页面。页面只依赖 render/render_panel 的接口,不链 LVGL。
idf_component_register(
    SRCS "main.c" "app_backscreen.c" "app_screen.c" "app_lut_store.c" "app_shutter_sound.c"
    INCLUDE_DIRS "."
    # esp_timer:1 s 刷新定时器与 esp_timer_get_time();driver:按键/电量/显示的底层,
    # efuse:app_backscreen.c 的 esp_efuse_mac_get_default() 用来生成设备 ID。
    REQUIRES bsp link render power plog qr esp_timer driver efuse json nvs_flash
)
