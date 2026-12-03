# SLink 使用已审计 fork 快照构建的静态库；发布构建不需要 libssh2 源码。
set(SWB_LIBSSH2_FILE "${SWB_3RD_LIB}/libssh2.lib")
set(SLINK_PROJECT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
include("${CMAKE_CURRENT_LIST_DIR}/VerifyPrebuiltLibssh2.cmake")

# ALL 目标每次构建都重新核对库及公开头文件，防止配置后被替换。
add_custom_target(swb_verify_libssh2 ALL
    COMMAND "${CMAKE_COMMAND}" -DSLINK_PROJECT_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -P "${CMAKE_CURRENT_LIST_DIR}/VerifyPrebuiltLibssh2.cmake"
    VERBATIM)

add_library(swb_libssh2 STATIC IMPORTED GLOBAL)
set_target_properties(swb_libssh2 PROPERTIES
    IMPORTED_LOCATION "${SWB_LIBSSH2_FILE}"
    INTERFACE_INCLUDE_DIRECTORIES "${SWB_3RD_INCLUDE}"
    INTERFACE_COMPILE_DEFINITIONS LIBSSH2_STATIC)
set(SWB_LIBSSH2 swb_libssh2)
set(SLINK_LIBSSH2_INCLUDE_DIR "${SWB_3RD_INCLUDE}")
