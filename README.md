<h1 align="center">SLink</h1>

<p align="center">Windows 原生 SSH / SFTP 客户端<br>终端、文件传输、远程编辑与端口转发，一个工作区完成。</p>

<p align="center">
  <img src="https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-0078D4?style=flat-square" alt="Windows 10 / 11 x64">
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square" alt="C++20">
  <img src="https://img.shields.io/badge/Portable-No%20installer-555555?style=flat-square" alt="便携运行，无需安装">
</p>

<p align="center">
  <a href="https://github.com/Suw0p/SLink/releases/latest">下载最新版</a> ·
  <a href="#界面预览">界面预览</a> ·
  <a href="#主要功能">主要功能</a> ·
  <a href="#快速开始">快速开始</a> ·
  <a href="#从源码构建">从源码构建</a> ·
  <a href="docs/USAGE.md">使用说明</a> ·
  <a href="https://github.com/Suw0p/SLink/issues">反馈问题</a>
</p>

SLink 面向 Windows 10/11 x64，使用 C++20、Win32、Direct2D 与 DirectWrite 开发，
不依赖 Qt、Electron 或 WebView。程序以便携目录运行，连接配置、凭据、编辑缓存和日志随目录保存。

## 界面预览

![SLink 终端工作区：共享服务器侧栏、多标签与左右分屏](docs/images/terminal.png)

<details>
<summary>查看文件传输与远程编辑</summary>

**文件传输**

![SLink 文件传输：远程文件浏览与传输队列](docs/images/transfer.png)

**远程编辑**

![SLink 远程编辑：文件列表、多文件标签与查找替换](docs/images/editor.png)

</details>

截图使用演示数据，不包含真实服务器或账户凭据。

## 主要功能

| 模块 | 可以做什么 |
| --- | --- |
| **SSH 终端** | 多标签、左右分屏、标签拖出为独立窗口；历史搜索、中文输入、UTF-8 / GB18030 会话编码切换。 |
| **文件传输** | 本地 ↔ 远程、远程 ↔ 远程传输；多文件并行、目录递归、暂停与断点续传；多选拖到 Windows 桌面。 |
| **远程编辑** | 多文件标签、语法高亮、查找替换、可选自动换行；UTF-8 / GB2312 保存、改动对比与本地草稿恢复。 |
| **端口转发** | 配置本地监听与远端目标、按规则启停；按需通过管理员辅助进程管理防火墙规则。 |
| **服务器管理** | 单层分组、名称搜索、可折叠共享侧栏；终端、传输和编辑共用连接列表。 |
| **使用体验** | 深浅主题、可调分隔线、本机 CMD 与本地文件操作；终端标签不设应用级数量上限。 |

### 不打扰远端的命令建议

在可识别的 Linux / Unix 提示符中，根据本机保存的命令历史、内置候选和已浏览目录给出灰字建议。

- 行尾按 **→** 接受，**Esc** 隐藏，**Alt + ↓** 展开候选；**Tab** 仍交给远端 Shell。
- 不使用 AI，不上传插件、不注入脚本、不修改远端配置，也不会自动执行建议。
- 路径候选会通过独立只读 SFTP 连接检查；无法可靠识别当前目录或交互状态时保守隐藏。

Windows SSH 和本机 CMD 暂不启用此补全。目录判断、校验时效与采集规则见[使用说明](docs/USAGE.md#ssh-终端)。

## 快速开始

1. **准备程序目录**
   从[最新版](https://github.com/Suw0p/SLink/releases/latest)下载程序包，解压到可写目录，保持 `SLink.exe`、`Scintilla.dll` 和 `Lexilla.dll` 在同一目录。
2. **添加服务器**
   在服务器管理中填写主机、端口、用户名和认证方式。支持密码、私钥、Windows OpenSSH Agent 与 Keyboard-interactive；首次连接时核对主机指纹。
3. **双击打开**
   在终端、传输或编辑页双击侧栏服务器，打开当前模块的连接。单击仅选择服务器，切换模块不会自动连接。

> **请保护整个便携目录。** `data/vault.key` 与 `data/vault.db` 一起保存；能完整读取该目录的人，也具备解密已保存凭据的条件。不要将 `data`、`cache` 或 `logs` 上传到公开仓库。

## 常用操作

| 场景 | 操作 |
| --- | --- |
| 终端历史内容搜索 | `Ctrl + Shift + F` |
| 终端灰字建议 | `→` 接受，`Esc` 隐藏，`Alt + ↓` 展开候选 |
| 编辑器查找 / 替换 | `Ctrl + F`，点击查找条左侧箭头展开替换 |
| 编辑器保存 | `Ctrl + S` |
| 标签排序、分屏与合并 | 在标签栏拖动排序；拖到内容区左 / 右侧分屏；拖回目标标签栏合并 |
| 独立终端 | 将终端标签拖出主窗口；拖动独立窗口标题栏到主窗口终端标签栏可合回 |

完整操作和边界说明见 [docs/USAGE.md](docs/USAGE.md)。

## 从源码构建

需要 **Windows 10/11 x64**、安装了“使用 C++ 的桌面开发”的 **Visual Studio 2022**，以及 **CMake 3.25+**。
可直接使用 Visual Studio 自带的 CMake；无需另外安装 Qt、vcpkg、Ninja、OpenSSL 或其他第三方 SDK。

在项目根目录运行：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Configuration Release
```

构建完成后：

```text
out/
├─ build/          # CMake 缓存及调试符号
└─ bin/            # 可运行的便携程序
   ├─ SLink.exe
   ├─ Scintilla.dll
   └─ Lexilla.dll
```

`-Clean` 只清理 `out/build`，不会删除 `out/bin` 中已经生成的便携数据和凭据。
版本统一来自 CMake，Windows 文件属性与设置页保持一致。

生成发布包：`.\package.ps1 -CMakePath <cmake.exe路径>`；已有 Release 构建使用
`.\package.ps1 -SkipBuild`。脚本校验版本与 x64 格式，仅打包程序和两个 DLL，
排除运行数据、日志和草稿；输出在 `out/packages`，不会自动上传。

## 使用前了解

- **断线重连是普通 Shell 重连。** 终端断开后输入可触发重连，但不会恢复原来的远端进程、工作目录或运行状态。
- **命令历史可能含敏感参数。** 普通命令中的 password / token 等参数不做内容过滤，会随命令加密保存；不希望保存的命令请加前导空格，或在设置中暂停采集。
- **保存检查不等于协作锁。** 编辑器会检查外部修改并提供冲突处理，但标准 SFTP 检查不能替代服务端版本控制或协作锁。
- **编辑缓存与日志也应保护。** 程序运行后按需创建 `data`、`cache`、`logs`；详细位置、草稿处理和密码查看保护见[使用说明](docs/USAGE.md#便携数据与隔离)。

## 反馈与参与

欢迎通过 [Issues](https://github.com/Suw0p/SLink/issues) 提交问题或建议。复现报告请附上版本、Windows 版本、DPI / 显示缩放比例、
操作步骤及必要的错误文字；截图和日志应先脱敏，勿包含密码、私钥或未脱敏的命令历史。

## 第三方组件

SSH 与传输使用 libssh2 等组件，编辑器使用 Scintilla / Lexilla；依赖随项目提供，libvterm 由随附源码构建。
libssh2 预编译库的来源、校验和独立重建方法见 [构建说明](cmake/libssh2_prebuilt/README.md)。

第三方许可证汇总见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)，完整文本位于 `3rd/include/LICENSES`。
