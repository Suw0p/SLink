# SLink 使用的 libssh2 静态库

SLink 的 `3rd/lib/libssh2.lib` 来自 `Suw0p/libssh2` 的 `master` 提交
`94a5a36b25c16ccb16b6ba7587f656e368752738`，源码自报 `1.11.2_DEV`。
这不是 libssh2 官方的 1.11.2 稳定版。该提交的历史包含以下上游修复：

该提交已推送到 `Suw0p/libssh2` 的 `master`。SLink 的离线构建只使用已校验
的随附静态库，不依赖在线拉取该提交。

| 问题 | 上游提交 |
| --- | --- |
| CVE-2026-66032 | `5e4776146552d898b9c0e1b313cd093fa8dc92d0` |
| CVE-2026-66033 | `a2ed82d40964bbc0d64cd717aa0a5a892117d2e6` |
| CVE-2026-66034 | `a13bb6c773f0d55ad1628cede57e99803cd898d9` |
| CVE-2026-66035 | `42e33d81577ed4b95d4b4f6f845e5ee8efe5eeb4` |

该 fork 提交还修复了原始主机密钥经过 base64 编码后仍按原始长度比较、
造成可信 `known_hosts` 被误判为不匹配的问题，并增加回归测试。
仅固定上述快照及这些修复，不宣称包含此后所有安全更新。公开头文件、
静态库与同库编译的扩展源码摘要由 `cmake/VerifyPrebuiltLibssh2.cmake` 维护，
SLink 配置和每次构建都执行校验。私有扩展依赖该快照的内部结构，未来升级必须重新编译并
运行 `libssh2_extensions_tests`，不可只替换 `.lib` 文件。

独立重建（Windows x64、VS 2022、静态 OpenSSL/zlib）：

```powershell
$libssh2Checkout = Join-Path (Get-Location) 'out/libssh2-src'
git clone https://github.com/Suw0p/libssh2.git $libssh2Checkout
git -C $libssh2Checkout checkout 94a5a36b25c16ccb16b6ba7587f656e368752738
cmake -S cmake/libssh2_prebuilt -B out/libssh2-prebuilt-master `
  -G "Visual Studio 17 2022" -A x64 `
  -DSLINK_PROJECT_ROOT="$(Get-Location)" `
  "-DSLINK_LIBSSH2_SOURCE_DIR=$libssh2Checkout"
cmake --build out/libssh2-prebuilt-master --config Release --target libssh2_static
```

将构建出的 `libssh2.lib` 与该源码提交 `include/` 内的 `libssh2.h`、
`libssh2_sftp.h`、`libssh2_publickey.h` 一同放入 SLink `3rd` 对应目录，
将三个头文件统一为 LF 后再更新校验摘要。`.lib` 仍按原始字节校验。
源码须为该提交且工作树干净。
某些 VS/CMake 组合无法通过顶层 `--target libssh2_static` 找到被排除的嵌套
目标，可直接构建 `out/libssh2-prebuilt-master/libssh2-build/src/libssh2_static.vcxproj`。

上游 libssh2 许可证保存在 `3rd/include/LICENSES/libssh2.txt`。
