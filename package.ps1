[CmdletBinding()]
param(
    [string]$CMakePath = "cmake.exe",
    [string]$BuildDirectory = (Join-Path $PSScriptRoot "out/build-package"),
    [string]$RuntimeDirectory = (Join-Path $PSScriptRoot "out/bin"),
    [string]$OutputDirectory = (Join-Path $PSScriptRoot "out/packages"),
    [switch]$SkipBuild,
    [switch]$Force
)

$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

function Get-SLinkVisualStudioInstance {
    param([Parameter(Mandatory)][string]$CMakeExecutable)
    # 只有VS捆绑目录才尝试这项兼容；独立CMake不依赖其安装目录层数。
    if ($CMakeExecutable -notmatch '^(?<root>.+)[\\/]Common7[\\/]IDE[\\/]CommonExtensions[\\/]Microsoft[\\/]CMake[\\/]CMake[\\/]bin[\\/]cmake\.exe$') {
        return $null
    }
    $installation = $Matches.root
    $devenv = Join-Path $installation 'Common7/IDE/devenv.exe'
    if (Test-Path -LiteralPath $devenv -PathType Leaf) {
        $vsVersion = (Get-Item -LiteralPath $devenv).VersionInfo.ProductVersion.Split(' ')[0]
        return "$($installation.Replace('\', '/')),version=$vsVersion"
    }
    return $null
}

$versionMatch = [regex]::Match((Get-Content -LiteralPath (Join-Path $PSScriptRoot "CMakeLists.txt") -Raw),
    'project\(SLink\s+VERSION\s+(\d+\.\d+\.\d+)')
if (-not $versionMatch.Success) { throw "Cannot read the CMake project version." }
$version = $versionMatch.Groups[1].Value
$required = @("SLink.exe", "Scintilla.dll", "Lexilla.dll")

if (-not $SkipBuild) {
    # 发布构建不继承旧缓存中的检测/诊断开关，且不运行任何交互窗口。
    if ([IO.Path]::GetFullPath($RuntimeDirectory) -ne [IO.Path]::GetFullPath((Join-Path $PSScriptRoot "out/bin"))) {
        throw "Custom RuntimeDirectory requires -SkipBuild."
    }
    $cmake = (Get-Command $CMakePath -ErrorAction Stop).Source
    $configure = @('-S', $PSScriptRoot, '-B', $BuildDirectory,
        '-G', 'Visual Studio 17 2022', '-A', 'x64',
        '-DSLINK_BUILD_TESTS=OFF', '-DSLINK_BUILD_LIVE_EDITOR_CHECK=OFF',
        '-DSLINK_ENABLE_ADDRESS_SANITIZER=OFF', '-DSLINK_ENABLE_PERF_TRACE=OFF')
    # 和build.ps1一样兼容迁移后未登记到Installer中的VS安装。
    $instanceArgument = Get-SLinkVisualStudioInstance $cmake
    if ($instanceArgument) { $configure += "-DCMAKE_GENERATOR_INSTANCE=$instanceArgument" }
    & $cmake @configure
    if ($LASTEXITCODE -ne 0) { throw "Release configuration failed." }
    & $cmake --build $BuildDirectory --config Release --target SLink --parallel
    if ($LASTEXITCODE -ne 0) { throw "Release build failed." }
    [xml]$manifest = Get-Content -LiteralPath (Join-Path $BuildDirectory 'generated/SLink.manifest') -Raw
    if ($manifest.assembly.assemblyIdentity.version -cne "$version.0") { throw 'Manifest version mismatch.' }
}

$files = @(Get-ChildItem -LiteralPath $RuntimeDirectory -File -Force)
if ($files.Count -ne 3 -or @($files | Where-Object { $_.Name -cnotin $required }).Count) {
    throw "Runtime directory must contain exactly SLink.exe, Scintilla.dll and Lexilla.dll."
}
$hashes = @{}
foreach ($name in $required) {
    $file = Get-Item -LiteralPath (Join-Path $RuntimeDirectory $name)
    if (($file.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "Refusing to package a reparse point: $name"
    }
    if ($file.Length -gt 128MB) { throw "Unexpectedly large runtime file: $name" }
    $bytes = [IO.File]::ReadAllBytes($file.FullName)
    if ($bytes.Length -lt 64 -or [BitConverter]::ToUInt16($bytes, 0) -ne 0x5A4D) {
        throw "Invalid PE file: $name"
    }
    $pe = [BitConverter]::ToInt32($bytes, 60)
    if ($pe -lt 64 -or $pe -gt $bytes.Length - 26 -or
        [BitConverter]::ToUInt32($bytes, $pe) -ne 0x4550 -or
        [BitConverter]::ToUInt16($bytes, $pe + 4) -ne 0x8664 -or
        [BitConverter]::ToUInt16($bytes, $pe + 24) -ne 0x20B) {
        throw "Expected a valid x64 PE32+ file: $name"
    }
    $binaryText = [Text.Encoding]::ASCII.GetString($bytes)
    if ($binaryText -match '(?i)clang_rt\.asan|asan_dynamic|__asan_init') {
        throw "AddressSanitizer binaries must not be released: $name"
    }
    if ($binaryText.Contains('SLinkPerf ')) { throw "Diagnostic binaries must not be released: $name" }
    $hashes[$name] = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash
}
$exe = Get-Item -LiteralPath (Join-Path $RuntimeDirectory "SLink.exe")
if ($exe.VersionInfo.IsDebug) { throw 'Debug binaries must not be released.' }
if ($exe.VersionInfo.FileVersion -cne $version -or $exe.VersionInfo.ProductVersion -cne $version) {
    throw "EXE file/product version does not match CMake $version."
}

New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$output = Join-Path ([IO.Path]::GetFullPath($OutputDirectory)) "SLink-v$version-windows-x64.zip"
if ((Test-Path -LiteralPath $output) -and -not $Force) {
    throw "Package already exists; use -Force to replace this exact package."
}
$temporary = Join-Path ([IO.Path]::GetDirectoryName($output)) ([Guid]::NewGuid().ToString('N') + '.tmp')
try {
    $archive = [IO.Compression.ZipFile]::Open($temporary, [IO.Compression.ZipArchiveMode]::Create)
    try {
        # 只显式添加三个文件；data/logs/草稿/数据库/密钥等子目录从不遍历或进入压缩包。
        foreach ($name in $required) {
            [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive,
                (Join-Path $RuntimeDirectory $name), $name, [IO.Compression.CompressionLevel]::Optimal) | Out-Null
        }
    } finally { $archive.Dispose() }
    $archive = [IO.Compression.ZipFile]::OpenRead($temporary)
    try {
        if ($archive.Entries.Count -ne 3) { throw "Unexpected archive entry count." }
        foreach ($entry in $archive.Entries) {
            if ($entry.FullName -cnotin $required) { throw "Unexpected archive entry." }
            $stream = $entry.Open()
            $hasher = [Security.Cryptography.SHA256]::Create()
            try {
                $hash = [BitConverter]::ToString($hasher.ComputeHash($stream)).Replace('-', '')
                if ($hash -cne $hashes[$entry.FullName]) { throw "Packaged bytes changed: $($entry.FullName)" }
            } finally { $hasher.Dispose(); $stream.Dispose() }
        }
    } finally { $archive.Dispose() }
    Move-Item -LiteralPath $temporary -Destination $output -Force:$Force
} finally {
    if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary -Force }
}
Write-Output $output
Get-FileHash -LiteralPath $output -Algorithm SHA256
