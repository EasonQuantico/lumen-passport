# components/link/CMakeLists.txt
# link 组件:帧协议编解码 + 三条传输(Wi-Fi/WS、USB Serial/JTAG、BLE 控制面)。
#
# 内嵌网页是"可选资源":www/index.html 还没落地时不能让 CMake 配置阶段就报错
# —— idf_component_register 的 EMBED_FILES 指向不存在的文件会直接 CMake Error。
# 所以先探测、再决定是否附加;同时用 LINK_HAS_EMBEDDED_HTML 告诉 link_ws.c 要不要
# 编译 "/" 路由(没有内嵌资源时 "/" 返回 503 短文本,而不是链接期找不到符号)。

set(link_embed_files "")
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/www/index.html")
    set(link_embed_files "www/index.html")
endif()

# SoftAP 自签名证书不提交(私钥不能进仓库),首次配置时本地生成。
# 生成脚本只依赖 ESP-IDF Python 环境里的 cryptography,不需要系统 openssl。
set(link_cert_dir "${CMAKE_CURRENT_LIST_DIR}/certs")
set(link_cert_file "${link_cert_dir}/server.crt")
set(link_key_file "${link_cert_dir}/server.key")
if(NOT EXISTS "${link_cert_file}" OR NOT EXISTS "${link_key_file}")
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/../../tools/backscreen/gen_https_cert.py"
                --out-dir "${link_cert_dir}"
        RESULT_VARIABLE link_cert_result
        OUTPUT_VARIABLE link_cert_output
        ERROR_VARIABLE link_cert_error
    )
    if(NOT link_cert_result EQUAL 0)
        message(FATAL_ERROR "link: 生成 HTTPS 证书失败: ${link_cert_error}")
    endif()
    message(STATUS "link: 已生成本地 HTTPS 证书 ${link_cert_output}")
endif()

idf_component_register(
    SRCS "src/link.c" "src/link_proto.c" "src/link_ws.c" "src/link_https.c" "src/link_usb.c" "src/link_ble.c"
    INCLUDE_DIRS "include"
    REQUIRES bsp plog render esp_wifi esp_http_server esp_https_server esp_timer nvs_flash lwip
    # esp_netif: link_ws.c 直接调 esp_netif_create_default_wifi_ap / esp_netif_destroy
    # esp_driver_usb_serial_jtag: IDF 5.x 把 driver/usb_serial_jtag.h 拆成了独立组件
    # bt: 仅为 NimBLE 头文件(host/ble_*.h);BT 关闭时该组件是空壳,依赖无害
    PRIV_REQUIRES esp_netif esp_driver_usb_serial_jtag bt
    EMBED_FILES ${link_embed_files}
    # 自签名 ECDSA 证书;TLS 1.2 + P-256 的握手缓冲比 RSA 小,适合无 PSRAM 的 C3。
    EMBED_TXTFILES "certs/server.crt" "certs/server.key"
)

# 把"内嵌资源是否存在"变成编译期宏。idf_component_register 之后 COMPONENT_LIB 一定
# 存在;万一某个 IDF 版本没给,再走属性查询兜底。
if(link_embed_files)
    if(NOT COMPONENT_LIB)
        idf_component_get_property(COMPONENT_LIB ${COMPONENT_NAME} COMPONENT_LIB)
    endif()
    if(COMPONENT_LIB)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE LINK_HAS_EMBEDDED_HTML=1)
        message(STATUS "link: 已内嵌 www/index.html")
    else()
        message(WARNING "link: 找不到组件库目标,内嵌网页路由不会被编译(/ 返回 503)")
    endif()
else()
    message(STATUS "link: 没有 www/index.html,/ 路由将返回 503")
endif()
