cmake_minimum_required(VERSION 3.25)

project(SLink
    VERSION 1.2.10
    DESCRIPTION "SLink"
    LANGUAGES C CXX RC)

if(NOT WIN32)
    message(FATAL_ERROR "SLink targets Windows 10/11 only.")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "SLink supports x64 builds only.")
endif()

option(SLINK_BUILD_TESTS "Build and register unit tests" OFF)
option(SLINK_BUILD_LIVE_EDITOR_CHECK
    "Build the opt-in live remote editor save check" OFF)
option(SLINK_ENABLE_ADDRESS_SANITIZER
    "Instrument SLink with MSVC AddressSanitizer" OFF)
option(SLINK_ENABLE_PERF_TRACE
    "Emit development-only p50/p95 timing summaries to the debugger" OFF)

# The public source package intentionally omits the private test sources.
if(SLINK_BUILD_TESTS OR SLINK_BUILD_LIVE_EDITOR_CHECK)
    message(FATAL_ERROR
        "This source package does not include tests; disable test options.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Windows 属性、manifest 与设置页共用 project(VERSION)，发布时只改上面的版本号。
set(SLINK_WINDOWS_VERSION
    "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}.0")
set(SLINK_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(SLINK_MANIFEST_PATH "${SLINK_GENERATED_DIR}/SLink.manifest")
set(SLINK_ICON_PATH "${CMAKE_CURRENT_SOURCE_DIR}/resources/SLink.ico")
set(SLINK_RC_PATH "${SLINK_GENERATED_DIR}/SLink.rc")
file(MAKE_DIRECTORY "${SLINK_GENERATED_DIR}")
configure_file(resources/SLink.manifest.in "${SLINK_MANIFEST_PATH}" @ONLY)
configure_file(resources/SLink.rc.in "${SLINK_RC_PATH}" @ONLY)
configure_file(resources/slink_version.hpp.in
    "${SLINK_GENERATED_DIR}/slink_version.hpp" @ONLY)
set_source_files_properties("${SLINK_RC_PATH}" PROPERTIES
    OBJECT_DEPENDS "${SLINK_MANIFEST_PATH}")

set(SWB_3RD_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/3rd/include")
set(SWB_3RD_LIB "${CMAKE_CURRENT_SOURCE_DIR}/3rd/lib")

set(SWB_LIBCRYPTO "${SWB_3RD_LIB}/libcrypto.lib")
set(SWB_LIBSODIUM "${SWB_3RD_LIB}/libsodium.lib")
set(SWB_LIBSQLITE "${SWB_3RD_LIB}/sqlite3.lib")
set(SWB_LIBZ "${SWB_3RD_LIB}/zs.lib")
set(SWB_SCINTILLA_DLL "${SWB_3RD_LIB}/Scintilla.dll")
set(SWB_LEXILLA_DLL "${SWB_3RD_LIB}/Lexilla.dll")

set(SWB_REQUIRED_3RD_FILES
    "${SWB_3RD_INCLUDE}/sqlite3.h"
    "${SWB_3RD_INCLUDE}/sodium.h"
    "${SWB_3RD_INCLUDE}/openssl/evp.h"
    "${SWB_3RD_INCLUDE}/vterm.h"
    "${SWB_LIBCRYPTO}"
    "${SWB_LIBSODIUM}"
    "${SWB_LIBSQLITE}"
    "${SWB_LIBZ}"
    "${SWB_SCINTILLA_DLL}"
    "${SWB_LEXILLA_DLL}")
foreach(required_file IN LISTS SWB_REQUIRED_3RD_FILES)
    if(NOT EXISTS "${required_file}")
        message(FATAL_ERROR "Required bundled dependency is missing: ${required_file}")
    endif()
endforeach()

add_library(swb_options INTERFACE)
target_compile_features(swb_options INTERFACE cxx_std_20)
target_compile_definitions(swb_options INTERFACE
    UNICODE
    _UNICODE
    $<$<BOOL:${SLINK_ENABLE_PERF_TRACE}>:SLINK_ENABLE_PERF_TRACE=1>
    WIN32_LEAN_AND_MEAN
    NOMINMAX)
if(MSVC)
    target_compile_options(swb_options INTERFACE
        /W4 /permissive- /Zc:__cplusplus /utf-8 /EHsc
        $<$<CONFIG:Release>:/O2 /GL /Zi>)
    target_link_options(swb_options INTERFACE
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>)
endif()
if(SLINK_ENABLE_ADDRESS_SANITIZER)
    if(NOT MSVC)
        message(FATAL_ERROR "SLINK_ENABLE_ADDRESS_SANITIZER currently supports MSVC only.")
    endif()
    target_compile_options(swb_options INTERFACE /fsanitize=address)
    # 检测构建保留符号，便于定位异常；普通 Release 的三文件交付不受影响。
    target_link_options(swb_options INTERFACE /INFERASANLIBS /INCREMENTAL:NO /DEBUG)
endif()

# libssh2 由独立源码仓库构建，SLink 只链接经摘要校验的静态库。
include(cmake/PrebuiltLibssh2.cmake)

# Build libvterm from the bundled, auditable source instead of linking an
# opaque prebuilt archive. SLink carries a bounds fix in screen.c and keeps
# terminal reflow disabled until that path has passed sustained resize tests.
add_library(swb_libvterm STATIC
    3rd/libvterm/src/encoding.c
    3rd/libvterm/src/keyboard.c
    3rd/libvterm/src/mouse.c
    3rd/libvterm/src/parser.c
    3rd/libvterm/src/pen.c
    3rd/libvterm/src/screen.c
    3rd/libvterm/src/state.c
    3rd/libvterm/src/unicode.c
    3rd/libvterm/src/vterm.c)
target_include_directories(swb_libvterm
    PUBLIC "${SWB_3RD_INCLUDE}"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/3rd/libvterm/src")
if(MSVC)
    target_compile_options(swb_libvterm PRIVATE
        /W3
        $<$<CONFIG:Release>:/O2 /GL /Zi>)
endif()
if(SLINK_ENABLE_ADDRESS_SANITIZER)
    target_compile_options(swb_libvterm PRIVATE /fsanitize=address)
endif()

add_library(swb_logging STATIC src/core/logging.cpp)
target_include_directories(swb_logging PUBLIC include)
target_link_libraries(swb_logging PRIVATE swb_options)

add_library(swb_storage STATIC
    src/storage/application_repository.cpp
    src/storage/app_paths.cpp
    src/storage/crash_reporter.cpp
    src/storage/rotating_log.cpp
    src/storage/secure_buffer.cpp
    src/storage/state_store.cpp
    src/storage/vault.cpp
    src/terminal/command_history.cpp
    src/terminal/completion_ranking.cpp
    src/terminal/cached_path_completion.cpp
    src/terminal/command_catalog.cpp)
target_include_directories(swb_storage
    PUBLIC include
    PRIVATE "${SWB_3RD_INCLUDE}")
target_compile_definitions(swb_storage PRIVATE
    SLINK_USE_SQLITE=1
    SLINK_USE_LIBSODIUM=1)
target_link_libraries(swb_storage
    PUBLIC swb_options swb_logging
    PRIVATE
        "${SWB_LIBSQLITE}"
        "${SWB_LIBSODIUM}"
        dbghelp bcrypt)
if(MSVC)
    set_source_files_properties(src/storage/crash_reporter.cpp
        PROPERTIES COMPILE_OPTIONS /WX)
endif()

add_library(swb_transfer STATIC
    src/transfer/file_uri.cpp
    src/transfer/local_endpoint.cpp
    src/transfer/pane_model.cpp
    src/transfer/sftp_endpoint.cpp
    src/transfer/parallel_transfer.cpp)
target_include_directories(swb_transfer
    PUBLIC include
    PRIVATE "${SWB_3RD_INCLUDE}")
target_compile_definitions(swb_transfer PRIVATE
    SLINK_USE_OPENSSL=1)
target_link_libraries(swb_transfer
    PUBLIC swb_options swb_logging
    PRIVATE "${SWB_LIBCRYPTO}" crypt32 advapi32)

add_library(swb_terminal STATIC
    src/terminal/client_command_tracker.cpp
    src/terminal/working_directory.cpp
    src/terminal/terminal_buffer.cpp
    src/terminal/terminal_input.cpp
    src/terminal/terminal_input_queue.cpp
    src/terminal/terminal_output_queue.cpp
    src/terminal/terminal_session_codec.cpp
    src/terminal/libvterm_adapter.cpp)
target_include_directories(swb_terminal
    PUBLIC include
    PRIVATE "${SWB_3RD_INCLUDE}")
target_compile_definitions(swb_terminal PUBLIC
    SLINK_USE_LIBVTERM=1)
target_link_libraries(swb_terminal
    PUBLIC swb_options swb_logging
    PRIVATE swb_libvterm)

add_library(swb_ui STATIC
    src/ui/retained_ui.cpp
    src/ui/file_icon_provider.cpp
    src/ui/local_shortcut.cpp
    src/ui/table_control.cpp
    src/ui/sidebar_control.cpp
    src/ui/selector_control.cpp
    src/ui/main_window.cpp
    src/ui/terminal_control.cpp
    src/ui/terminal_page.cpp
    src/ui/terminal_workspace.cpp
    src/ui/transfer_conflict_dialog.cpp
    src/ui/file_operation_dialogs.cpp
    src/ui/transfer_page.cpp
    src/ui/shell_file_drag.cpp
    src/ui/transfer_file_rows.cpp
    src/ui/transfer_pane_history.cpp
    src/ui/transfer_page_surface.cpp
    src/ui/transfer_queue_model.cpp
    src/ui/editor_page.cpp
    src/ui/port_forward_page.cpp)
target_include_directories(swb_ui
    PUBLIC include
    PRIVATE resources "${SLINK_GENERATED_DIR}")
target_link_libraries(swb_ui
    PUBLIC swb_options swb_terminal swb_transfer
    PRIVATE swb_storage comctl32 d2d1 dwrite dwmapi uxtheme shlwapi imm32 shell32 ole32)

add_library(swb_ssh STATIC
    src/ssh/async_dns.cpp
    src/app/completion_validation_service.cpp
    src/app/completion_metadata_connection.cpp
    src/ssh/network_reactor.cpp
    src/ssh/reactor_endpoint.cpp
    src/ssh/session.cpp)
# 普通 PTY 与通用辅助操作共享短操作调度，不在页面/UI 线程操作 Session。
target_sources(swb_ssh PRIVATE src/ssh/terminal_io_coordinator.cpp)
# 实际 SSH 操作与终端运行时边界。
target_sources(swb_ssh PRIVATE src/ssh/terminal_ssh_backend.cpp)
target_include_directories(swb_ssh
    PUBLIC include
    PRIVATE "${SLINK_LIBSSH2_INCLUDE_DIR}" "${SWB_3RD_INCLUDE}")
target_compile_definitions(swb_ssh PRIVATE
    SLINK_USE_LIBSSH2=1)
add_dependencies(swb_ssh swb_verify_libssh2)
target_link_libraries(swb_ssh
    PUBLIC swb_options swb_transfer swb_terminal
    PRIVATE
        "${SWB_LIBSSH2}"
        "${SWB_LIBCRYPTO}"
        "${SWB_LIBZ}"
        crypt32
        ws2_32)

add_library(swb_editor STATIC
    src/editor/remote_document.cpp)
target_include_directories(swb_editor PUBLIC include)
target_link_libraries(swb_editor
    PUBLIC swb_options swb_storage swb_transfer
    PRIVATE bcrypt)

add_executable(SLink WIN32
    src/app/main.cpp
    src/app/application.cpp
    src/app/account_passwords.cpp
    src/app/command_history_dialog.cpp
    src/app/remote_initial_directory.cpp
    src/app/editor_controller.cpp
    src/app/editor_work_scheduler.cpp
    src/app/file_session_controller.cpp
    src/app/transfer_persistence_coordinator.cpp
    src/app/transfer_session_pool.cpp
    src/app/firewall_helper.cpp
    src/app/server_manager_dialog.cpp
    src/app/port_forward_controller.cpp
    src/app/local_terminal_session.cpp
    src/app/terminal_session_controller.cpp
    "${SLINK_RC_PATH}")
target_include_directories(SLink PRIVATE include resources)
target_link_libraries(SLink PRIVATE
    swb_options
    swb_storage
    swb_transfer
    swb_ui
    swb_ssh
    swb_editor
    shell32
    ole32
    oleaut32)
if(MSVC)
    set(SWB_SYMBOL_DIR "${CMAKE_CURRENT_BINARY_DIR}/symbols")
    file(MAKE_DIRECTORY "${SWB_SYMBOL_DIR}")
    target_link_options(SLink PRIVATE
        /MANIFEST:NO
        $<$<CONFIG:Release>:/DEBUG:FULL>
        $<$<CONFIG:Release>:/MAP:${SWB_SYMBOL_DIR}/SLink.map>
        $<$<CONFIG:Release>:/MAPINFO:EXPORTS>)
endif()

if(SLINK_ENABLE_ADDRESS_SANITIZER)
    # 检测版不得覆盖可交付的Release程序；版本资源测试也跟随本构建自己的目标路径。
    set(SWB_RUNTIME_DIR "${CMAKE_CURRENT_BINARY_DIR}/sanitized-bin")
else()
    set(SWB_RUNTIME_DIR "${CMAKE_CURRENT_SOURCE_DIR}/out/bin")
endif()
set_target_properties(SLink PROPERTIES
    OUTPUT_NAME "SLink"
    PDB_NAME "SLink"
    PDB_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/symbols"
    RUNTIME_OUTPUT_DIRECTORY "${SWB_RUNTIME_DIR}")
foreach(config Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER "${config}" config_upper)
    set_target_properties(SLink PROPERTIES
        "PDB_OUTPUT_DIRECTORY_${config_upper}" "${CMAKE_CURRENT_BINARY_DIR}/symbols"
        "RUNTIME_OUTPUT_DIRECTORY_${config_upper}" "${SWB_RUNTIME_DIR}")
endforeach()

add_custom_command(TARGET SLink POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${SWB_SCINTILLA_DLL}"
        "$<TARGET_FILE_DIR:SLink>/Scintilla.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${SWB_LEXILLA_DLL}"
        "$<TARGET_FILE_DIR:SLink>/Lexilla.dll"
    COMMENT "Preparing the portable runtime directory")

# Localized MSVC /showIncludes output can be missed by Ninja. Project headers
# are also explicit dependencies so public ABI changes always rebuild callers.
if(MSVC AND CMAKE_GENERATOR MATCHES "Ninja")
    file(GLOB_RECURSE SWB_LOCAL_HEADERS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/*.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/*.inl")
    file(GLOB_RECURSE SWB_LOCAL_CPP CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
    foreach(source_file IN LISTS SWB_LOCAL_CPP)
        set_property(SOURCE "${source_file}" APPEND PROPERTY OBJECT_DEPENDS
            ${SWB_LOCAL_HEADERS})
    endforeach()
endif()
