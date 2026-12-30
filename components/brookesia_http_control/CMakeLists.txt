set(PROJ_SRC ${CMAKE_CURRENT_LIST_DIR})

# 显式列源文件（别 GLOB）：新增组件目录或源文件不会自动触发 CMake 配置，必须先 reconfigure。
idf_component_register(
    SRCS  ${PROJ_SRC}/brookesia_http_control.cpp
    INCLUDE_DIRS "include"
    # brookesia_core       ：esp_lib_utils 的日志宏（ESP_UTILS_LOG_*）
    # brookesia_hub_commands：命令执行器（HTTP 控制只是它的第二个传输入口）
    # brookesia_hub_service ：chat::Command 这个传输层裸结构（头文件里要用）
    # esp_http_server      ：HTTP 服务器
    # cjson                ：请求/回执 JSON
    # nvs_flash            ：共享 token（namespace httpctl）
    # esp_timer            ：去重 TTL 用的单调时钟
    REQUIRES brookesia_core brookesia_hub_commands brookesia_hub_service esp_http_server cjson nvs_flash esp_timer
)

set_source_files_properties(
    ${PROJ_SRC}/brookesia_http_control.cpp
    PROPERTIES
        COMPILE_FLAGS "-Wno-missing-field-initializers"
)
