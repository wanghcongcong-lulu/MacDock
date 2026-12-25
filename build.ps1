<#
  MacDock build script
  Usage:
    .\build.ps1                 # Release build -> dist\MacDock.exe
    .\build.ps1 -Config Debug   # Debug build
    .\build.ps1 -Clean -Run     # clean rebuild, then launch
#>
param(
    [ValidateSet('Release', 'Debug')]
    [string]$Config = 'Release',
    [switch]$Clean,
    [switch]$Run
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

# 1. Locate Visual Studio (Build Tools) with the x64 MSVC toolset
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) {
    throw 'vswhere.exe not found. Install Visual Studio 2022 Build Tools (see README.md).'
}
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    throw 'No Visual Studio installation with the MSVC x64 toolset was found.'
}
$vcvars = Join-Path $vsPath 'VC\Auxiliary\Build\vcvars64.bat'
Write-Host "Using MSVC from: $vsPath" -ForegroundColor Cyan

# 2. Import the vcvars64 environment into this PowerShell session
$envDump = cmd /s /c "`"$vcvars`" >nul 2>&1 && set"
foreach ($line in $envDump) {
    if ($line -match '^([^=]+)=(.*)$') {
        [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process')
    }
}
# Force English/ASCII compiler output so Ninja's msvc_deps_prefix matches /showIncludes under /utf-8
[Environment]::SetEnvironmentVariable('VSLANG', '1033', 'Process')
if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    throw 'cmake not found in the VS environment. Add the "C++ CMake tools for Windows" component.'
}

# 3. Configure + build (Ninja)
# VS 2022 CMake 3.31 在含非 ASCII 中文字符的工作目录中会触发 CRT fastfail (0xC0000409)，
# 若当前路径包含非 ASCII 字符，自动通过纯英文 Junction 映射源码并在纯英文缓存目录构建，产物无缝回写 dist\
$effectiveRoot = $root
$buildDir = Join-Path $root "build\$Config"
if ($root -match '[^\x00-\x7F]') {
    $driveRoot = [System.IO.Path]::GetPathRoot($root)
    $hash = [System.Security.Cryptography.SHA256]::Create()
    try {
        $key = [BitConverter]::ToString($hash.ComputeHash([Text.Encoding]::UTF8.GetBytes($root))).Replace('-','').Substring(0,16)
    } finally { $hash.Dispose() }
    $cacheBase = if ($env:MACDOCK_BUILD_CACHE) { $env:MACDOCK_BUILD_CACHE } else { Join-Path $env:TEMP "MacDock-431-$key" }
    New-Item -ItemType Directory -Force $cacheBase | Out-Null
    $juncSrc = Join-Path $cacheBase 'src_link'
    if (Test-Path -LiteralPath $juncSrc) {
        if ((Get-Item -LiteralPath $juncSrc -Force).Target -ne $root) {
            throw 'The build cache belongs to another checkout. Choose a fresh MACDOCK_BUILD_CACHE.'
        }
    } else {
        New-Item -ItemType Junction -Path $juncSrc -Target $root | Out-Null
    }
    $effectiveRoot = $juncSrc
    $buildDir = Join-Path $cacheBase "out_$Config"
}
if ($Clean -and (Test-Path $buildDir)) { Remove-Item -Recurse -Force $buildDir }

$pchSrc = Join-Path $effectiveRoot 'src\pch.h'
$pchSrcTime = (Get-Item $pchSrc).LastWriteTimeUtc
foreach ($pchTarget in @('MacDock.dir', 'LayoutTests.dir')) {
    $pchOut = Join-Path $buildDir "CMakeFiles\$pchTarget\cmake_pch.cxx.pch"
    if ((Test-Path $pchOut) -and ($pchSrcTime -gt (Get-Item $pchOut).LastWriteTimeUtc)) {
        Remove-Item (Join-Path $buildDir "CMakeFiles\$pchTarget\cmake_pch*") -Force -ErrorAction SilentlyContinue
    }
}

# 防止中文 MSVC "/showIncludes" 前缀 ("注意: 包含文件:") 导致头文件结构体变更时未重编依赖方 .obj (ABI 偏移不一致)
$outExe = Join-Path $buildDir 'MacDock.exe'
$testExe = Join-Path $buildDir 'LayoutTests.exe'
$islandOutExe = Join-Path $buildDir 'MacDockIsland.exe'
$newestHeader = Get-ChildItem -Path (Join-Path $effectiveRoot 'src') -Filter '*.h' -Recurse |
    Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
if ($newestHeader) {
    if ((Test-Path $outExe) -and ($newestHeader.LastWriteTimeUtc -gt (Get-Item $outExe).LastWriteTimeUtc)) {
        Get-ChildItem -Path (Join-Path $buildDir 'CMakeFiles\MacDock.dir\src') -Filter '*.obj' -Recurse -ErrorAction SilentlyContinue |
            Remove-Item -Force -ErrorAction SilentlyContinue
    }
    if ((Test-Path $testExe) -and ($newestHeader.LastWriteTimeUtc -gt (Get-Item $testExe).LastWriteTimeUtc)) {
        Get-ChildItem -Path (Join-Path $buildDir 'CMakeFiles\LayoutTests.dir') -Filter '*.obj' -Recurse -ErrorAction SilentlyContinue |
            Remove-Item -Force -ErrorAction SilentlyContinue
    }
    if ((Test-Path $islandOutExe) -and ($newestHeader.LastWriteTimeUtc -gt (Get-Item $islandOutExe).LastWriteTimeUtc)) {
        Get-ChildItem -Path (Join-Path $buildDir 'CMakeFiles\MacDockIsland.dir') -Filter '*.obj' -Recurse -ErrorAction SilentlyContinue |
            Remove-Item -Force -ErrorAction SilentlyContinue
    }
}

Push-Location $effectiveRoot
try {
    cmake -S $effectiveRoot -B $buildDir -G Ninja "-DCMAKE_BUILD_TYPE=$Config"
    if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed.' }

    cmake --build $buildDir
    if ($LASTEXITCODE -ne 0) { throw 'Build failed.' }

    ctest --test-dir $buildDir --output-on-failure
    if ($LASTEXITCODE -ne 0) { throw 'Unit tests failed.' }
} finally {
    Pop-Location
}

# 4. Copy output
$dist = Join-Path $root 'dist'
New-Item -ItemType Directory -Force $dist | Out-Null
$exe = Join-Path $buildDir 'MacDock.exe'
Copy-Item $exe $dist -Force
$size = [math]::Round((Get-Item (Join-Path $dist 'MacDock.exe')).Length / 1KB)
Write-Host "Done: $dist\MacDock.exe ($size KB)" -ForegroundColor Green

$islandExe = Join-Path $buildDir 'MacDockIsland.exe'
if (Test-Path $islandExe) {
    $islandDistDir = Join-Path $dist 'tools\DynamicIsland'
    New-Item -ItemType Directory -Force $islandDistDir | Out-Null
    Copy-Item $islandExe (Join-Path $islandDistDir 'MacDockIsland.exe') -Force
    $islSize = [math]::Round((Get-Item (Join-Path $islandDistDir 'MacDockIsland.exe')).Length / 1KB)
    Write-Host "Done: $islandDistDir\MacDockIsland.exe ($islSize KB)" -ForegroundColor Green
}

if ($Run) {
    Get-Process MacDock -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Process (Join-Path $dist 'MacDock.exe')
}
