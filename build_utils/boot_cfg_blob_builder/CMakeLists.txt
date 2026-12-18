# boot_cfg_blob_builder —— /boot.cfg → boot_cfg_blob 的独立宿主构建器。
#
# 故意不并入 initramfs_builder：
#   · 本工具只关心“文本 → blob”这一种转换；
#   · initramfs-builder 只负责把已生成好的文件装进镜像；
#   · 两者通过 CMake 的 DEPENDS 串联，而不是互相调用。
add_executable(boot_cfg_blob_builder
    main.cpp
    ${CMAKE_SOURCE_DIR}/src/boot_cfg_praser/text_cfg.cpp
)

target_include_directories(boot_cfg_blob_builder PRIVATE
    "${CMAKE_SOURCE_DIR}/src/include"
)

set_target_properties(boot_cfg_blob_builder PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
