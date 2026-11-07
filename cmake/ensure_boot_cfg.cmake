# ensure_boot_cfg.cmake —— 构建前补齐 var/boot.cfg
#
# 由 CMakeLists.txt 的 boot_cfg_local 目标在每次 initramfs 构建前调用。
# 语义只有一条：**缺失才复制，存在就绝对不覆盖**。
#   · configs/boot.cfg.default 是 tracked 的保守默认值；
#   · var/boot.cfg 是本地/实机数据（.gitignore 的 /var/），实机测试会改；
#   · 复制是“首次 clone / 手动删掉 var”时的兜底，不是同步。
#
# 用法：cmake -DSRC=<源码根> -P cmake/ensure_boot_cfg.cmake

if(NOT DEFINED SRC)
    message(FATAL_ERROR "ensure_boot_cfg.cmake: SRC is required")
endif()

if(NOT EXISTS "${SRC}/var/boot.cfg")
    file(MAKE_DIRECTORY "${SRC}/var")
    configure_file("${SRC}/configs/boot.cfg.default"
                   "${SRC}/var/boot.cfg" COPYONLY)
    message(STATUS "boot.cfg: created var/boot.cfg from configs/boot.cfg.default")
endif()
