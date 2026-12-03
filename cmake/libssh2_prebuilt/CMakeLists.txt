cmake_minimum_required(VERSION 3.25)
project(SLinkLibssh2Prebuilt LANGUAGES C)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The SLink libssh2 dependency requires Windows x64")
endif()
if(NOT IS_DIRECTORY "${SLINK_LIBSSH2_SOURCE_DIR}" OR
   NOT EXISTS "${SLINK_PROJECT_ROOT}/src/ssh/libssh2_extensions.c")
    message(FATAL_ERROR "Specify the libssh2 checkout and SLink project root")
endif()
find_package(Git REQUIRED)
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${SLINK_LIBSSH2_SOURCE_DIR}"
    rev-parse HEAD OUTPUT_VARIABLE source_commit OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE git_result)
if(NOT git_result EQUAL 0 OR NOT source_commit STREQUAL
   "94a5a36b25c16ccb16b6ba7587f656e368752738")
    message(FATAL_ERROR "libssh2 checkout is not the audited Suw0p master snapshot")
endif()
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${SLINK_LIBSSH2_SOURCE_DIR}"
    status --porcelain OUTPUT_VARIABLE source_changes RESULT_VARIABLE git_result)
if(NOT git_result EQUAL 0 OR NOT source_changes STREQUAL "")
    message(FATAL_ERROR "libssh2 checkout has uncommitted changes")
endif()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)
set(BUILD_STATIC_LIBS ON)
set(BUILD_SHARED_LIBS OFF)
set(BUILD_EXAMPLES OFF)
set(BUILD_TESTING OFF)
set(LIBSSH2_DISABLE_INSTALL ON)
set(LIBSSH2_BUILD_DOCS OFF)
set(CRYPTO_BACKEND OpenSSL CACHE STRING "SLink libssh2 crypto backend" FORCE)
set(ENABLE_ZLIB_COMPRESSION ON)
set(OPENSSL_USE_STATIC_LIBS TRUE)
set(OPENSSL_INCLUDE_DIR "${SLINK_PROJECT_ROOT}/3rd/include" CACHE PATH "SLink OpenSSL headers" FORCE)
set(OPENSSL_CRYPTO_LIBRARY "${SLINK_PROJECT_ROOT}/3rd/lib/libcrypto.lib" CACHE FILEPATH "SLink OpenSSL library" FORCE)
set(OPENSSL_CRYPTO_LIBRARY_RELEASE "${OPENSSL_CRYPTO_LIBRARY}" CACHE FILEPATH "SLink OpenSSL release library" FORCE)
set(LIB_EAY_RELEASE "${OPENSSL_CRYPTO_LIBRARY}" CACHE FILEPATH "SLink OpenSSL legacy library" FORCE)
set(ZLIB_INCLUDE_DIR "${SLINK_PROJECT_ROOT}/3rd/include" CACHE PATH "SLink zlib headers" FORCE)
set(ZLIB_LIBRARY "${SLINK_PROJECT_ROOT}/3rd/lib/zs.lib" CACHE FILEPATH "SLink zlib library" FORCE)
set(ZLIB_LIBRARY_RELEASE "${ZLIB_LIBRARY}" CACHE FILEPATH "SLink zlib release library" FORCE)

add_subdirectory("${SLINK_LIBSSH2_SOURCE_DIR}" libssh2-build EXCLUDE_FROM_ALL)
target_sources(libssh2_static PRIVATE "${SLINK_PROJECT_ROOT}/src/ssh/libssh2_extensions.c")
target_include_directories(libssh2_static PRIVATE
    "${SLINK_LIBSSH2_SOURCE_DIR}/src" "${SLINK_PROJECT_ROOT}/include")
target_compile_definitions(libssh2_static PUBLIC LIBSSH2_STATIC
    PRIVATE SLINK_LIBSSH2_FORK_2310526)
if(MSVC)
    target_compile_options(libssh2_static PRIVATE /utf-8)
    set_source_files_properties("${SLINK_PROJECT_ROOT}/src/ssh/libssh2_extensions.c"
        TARGET_DIRECTORY libssh2_static PROPERTIES COMPILE_OPTIONS "/W4;/WX")
endif()
