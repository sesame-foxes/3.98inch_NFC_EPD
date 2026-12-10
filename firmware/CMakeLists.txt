cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# 【2026-12-11 07:1x】把 git 短哈希编进固件。
#
# 起因：现场连续两轮出现"我以为是新固件、其实是旧固件"的混淆 ——
# 07:14 用户烧的仍是 4816bc9，而最新已经是 bd56526（已删除 Stage 6 的二次 D4），
# 结果日志里又出现了一次"二次 D4"，把当轮结论的可信度污染了。
# 固件启动时直接打印 commit，一眼就能确认烧的是哪一版，不再靠猜。
# git 不可用时（例如源码包分发）退化为 "unknown"，绝不因此中断构建。
#
# 【2026-12-11 07:3x 修正：CI 里打印的是 unknown】
# GitHub Actions 的容器内 git 会因目录所有权不同而报 "dubious ownership"，
# execute_process 的 ERROR_QUIET 把它吞掉后哈希就是空的 —— 于是旧固件与
# 新固件在日志里长得一样，版本标识形同虚设。三条来源依次兜底：
#   1) git（显式 safe.directory，绕过 dubious ownership）
#   2) GITHUB_SHA（Actions 一定注入，取前 7 位）
#   3) unknown
execute_process(
    COMMAND git -c safe.directory=* rev-parse --short=7 HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE FW_GIT_HASH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
if(NOT FW_GIT_HASH AND DEFINED ENV{GITHUB_SHA} AND NOT "$ENV{GITHUB_SHA}" STREQUAL "")
    string(SUBSTRING "$ENV{GITHUB_SHA}" 0 7 FW_GIT_HASH)
endif()
execute_process(
    COMMAND git -c safe.directory=* status --porcelain --untracked-files=no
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
