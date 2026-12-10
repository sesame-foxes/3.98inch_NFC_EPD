cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# 【2026-12-11 07:1x】把 git 短哈希编进固件。
#
# 起因：现场连续两轮出现"我以为是新固件、其实是旧固件"的混淆 ——
# 07:14 用户烧的仍是 4816bc9，而最新已经是 bd56526（已删除 Stage 6 的二次 D4），
# 结果日志里又出现了一次"二次 D4"，把当轮结论的可信度污染了。
# 固件启动时直接打印 commit，一眼就能确认烧的是哪一版，不再靠猜。
# git 不可用时（例如源码包分发）退化为 "unknown"，绝不因此中断构建。
execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE FW_GIT_HASH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
execute_process(
    COMMAND git status --porcelain --untracked-files=no
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE FW_GIT_DIRTY
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
if(NOT FW_GIT_HASH)
    set(FW_GIT_HASH "unknown")
endif()
if(FW_GIT_DIRTY)
    string(APPEND FW_GIT_HASH "-dirty")
endif()
message(STATUS "Firmware build marked as ${FW_GIT_HASH}")

project(pn5180_epd_driver)

# 放在 project() 之后：确保 project.cmake 初始化完再挂全局宏
add_compile_definitions(FW_GIT_HASH="${FW_GIT_HASH}")
