# components/plog/CMakeLists.txt
# plog 是一个"零依赖"日志门面:只有 include/plog.h 与 src/plog.c,不 require 任何
# ESP-IDF 组件,所以 host 测试可以直接编译 src/plog.c。
idf_component_register(
    SRCS "src/plog.c"
    INCLUDE_DIRS "include"
)
