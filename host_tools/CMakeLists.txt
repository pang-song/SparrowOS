# host_tools/CMakeLists.txt —— 构建链必需宿主工具（由根 CMakeLists 统一管辖）
#
# 这些工具虽然编译选项/运行环境是宿主侧，但都是 build_image.sh / 内核构建
# 的直接消费件（boot.cfg blob、initramfs 打包、ksym、src_loc、测试用 JSON 解析）。
# 约定：
#   · 全部 target 定义归本子目录管理，不再散落在根 CMakeLists；
#   · ksym_producer / ksym_inspect / src_loc_dumper 输出保持在
#     ${CMAKE_BINARY_DIR}（既有调用路径不变）；
#   · boot_cfg_blob_builder / initramfs-builder-v2 输出在
#     ${CMAKE_BINARY_DIR}/host_tools/<tool>/（与原先子目录构建布局一致）。

add_subdirectory(boot_cfg_blob_builder)
add_subdirectory(initramfs_builder)

# json_parser —— 宿主侧 JSON 内存映射解析库（测试用）
add_library(json_parser
    json_configs_parse.cpp
)
target_include_directories(json_parser PRIVATE
    "/usr/include"
)

# ── src_loc — 源码位置定位码解码表（纯宿主产物，不进映像）────────
# 遍历 src/，对每个源文件算 hash44(绝对路径)，产出排序的 srcloc.json。
# 供宿主侧 src_loc_decode.py 二分还原出错点 path:line。
# 独立于具体打包流程（迭代开发期手动构建 srcloc 目标即可）。
add_executable(src_loc_dumper
    src_loc_dumper.cpp
)
set_target_properties(src_loc_dumper PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)
target_compile_definitions(src_loc_dumper PRIVATE
    PJ_ROOT_PATH="${CMAKE_SOURCE_DIR}"
)
add_custom_target(srcloc
    COMMAND ${CMAKE_BINARY_DIR}/src_loc_dumper
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    DEPENDS ${CMAKE_BINARY_DIR}/src_loc_dumper
    COMMENT "Generating src_loc decode table (srcloc.json)"
)

# ── ksym — 内核符号表 v2 生产/检查工具 ────────────────────────────
# 生产者只接受显式 --input-file / --output-file，不设默认路径；
# 由根 CMakeLists 的 ksym_kernel 目标调用。
add_executable(ksym_producer
    ksym_producer.cpp
)
target_include_directories(ksym_producer PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)
set_target_properties(ksym_producer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

# 解析/自检工具：打印文件头与区间布局，可做地址/名字查询。
add_executable(ksym_inspect
    ksym_inspect.cpp
)
target_include_directories(ksym_inspect PRIVATE
    ${CMAKE_SOURCE_DIR}/src/include
)
set_target_properties(ksym_inspect PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)
