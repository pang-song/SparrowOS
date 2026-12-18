# initramfs-builder-v2 —— initramfs 镜像格式 v2 生产端打包器
add_executable(initramfs-builder-v2
    main.cpp
    builder.cpp
)
target_include_directories(initramfs-builder-v2 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
set_target_properties(initramfs-builder-v2 PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)
target_compile_options(initramfs-builder-v2 PRIVATE
    -Wall -Wextra -Werror
)
