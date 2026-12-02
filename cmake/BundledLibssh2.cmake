# 只使用随源码发布、固定摘要的官方包；配置和构建均不访问网络。
# 扩展与上游同目标编译，避免应用侧使用不匹配的私有结构 ABI。
function(slink_configure_bundled_libssh2)
    set(archive "${CMAKE_CURRENT_SOURCE_DIR}/3rd/sources/libssh2-1.11.1.tar.gz")
    set(expected_sha256 "d9ec76cbe34db98eec3539fe2c899d26b0c837cb3eb466a56b0f109cabf658f7")
    if(NOT EXISTS "${archive}")
        message(FATAL_ERROR "Required offline libssh2 1.11.1 source archive is missing: ${archive}")
    endif()
    file(SHA256 "${archive}" actual_sha256)
    if(NOT actual_sha256 STREQUAL expected_sha256)
        message(FATAL_ERROR "Bundled libssh2 1.11.1 archive SHA256 mismatch; refusing to extract.")
    endif()

    set(dependency_root "${CMAKE_CURRENT_BINARY_DIR}/_deps/slink-libssh2")
    set(source_dir "${dependency_root}/libssh2-1.11.1")
    set(build_dir "${dependency_root}/build")
    file(MAKE_DIRECTORY "${dependency_root}")
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${dependency_root}")

    # 限定选项在本函数/子目录作用域，不改主工程或用户缓存中的通用开关。
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0102 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)
    set(BUILD_STATIC_LIBS ON)
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_EXAMPLES OFF)
    set(BUILD_TESTING OFF)
    # 上游 export(PACKAGE) 只服务系统级包发现；内嵌依赖不得写用户注册表。
    set(CMAKE_EXPORT_PACKAGE_REGISTRY OFF)
    set(CMAKE_EXPORT_NO_PACKAGE_REGISTRY ON)
    set(CRYPTO_BACKEND OpenSSL)
    set(ENABLE_ZLIB_COMPRESSION ON)
    set(OPENSSL_USE_STATIC_LIBS TRUE)
    # 依赖路径必须固定到本工程随附静态库；FindZLIB 会在两个子目录重复执行，
    # 因而保存为明确缓存路径，避免旧策略的 mark_as_advanced 创建空缓存覆盖。
    set(OPENSSL_INCLUDE_DIR "${SWB_3RD_INCLUDE}" CACHE PATH "Bundled OpenSSL headers" FORCE)
    set(OPENSSL_CRYPTO_LIBRARY "${SWB_LIBCRYPTO}" CACHE FILEPATH "Bundled OpenSSL static library" FORCE)
    set(LIB_EAY_RELEASE "${SWB_LIBCRYPTO}" CACHE FILEPATH "Bundled OpenSSL release library" FORCE)
    set(LIB_EAY_DEBUG "${SWB_LIBCRYPTO}" CACHE FILEPATH "Bundled OpenSSL debug library" FORCE)
    set(ZLIB_INCLUDE_DIR "${SWB_3RD_INCLUDE}" CACHE PATH "Bundled zlib headers" FORCE)
    set(ZLIB_LIBRARY "${SWB_LIBZ}" CACHE FILEPATH "Bundled zlib static library" FORCE)
    set(ZLIB_LIBRARY_RELEASE "${SWB_LIBZ}" CACHE FILEPATH "Bundled zlib release library" FORCE)
    set(ZLIB_LIBRARY_DEBUG "${SWB_LIBZ}" CACHE FILEPATH "Bundled zlib debug library" FORCE)
    add_subdirectory("${source_dir}" "${build_dir}" EXCLUDE_FROM_ALL)

    target_sources(libssh2_static PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ssh/libssh2_extensions.c")
    target_include_directories(libssh2_static PRIVATE
        "${source_dir}/src" "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_definitions(libssh2_static PUBLIC LIBSSH2_STATIC)
    set_target_properties(libssh2_static PROPERTIES
        MSVC_RUNTIME_LIBRARY "${CMAKE_MSVC_RUNTIME_LIBRARY}")
    if(MSVC)
        target_compile_options(libssh2_static PRIVATE /utf-8
            $<$<CONFIG:Release>:/O2 /Zi>
            $<$<AND:$<CONFIG:Release>,$<NOT:$<BOOL:${SLINK_ENABLE_ADDRESS_SANITIZER}>>>:/GL>)
        set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/src/ssh/libssh2_extensions.c"
            TARGET_DIRECTORY libssh2_static PROPERTIES COMPILE_OPTIONS "/W4;/WX")
    endif()
    if(SLINK_ENABLE_ADDRESS_SANITIZER)
        target_compile_options(libssh2_static PRIVATE /fsanitize=address)
    endif()

    add_library(swb_libssh2 ALIAS libssh2_static)
    set(SWB_LIBSSH2 swb_libssh2 PARENT_SCOPE)
    set(SLINK_LIBSSH2_INCLUDE_DIR "${source_dir}/include" PARENT_SCOPE)
endfunction()

slink_configure_bundled_libssh2()
