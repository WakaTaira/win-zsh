# zsh.exe をビルドする。必要なもの: gcc (MinGW-w64)、cmake、ninja、Python 3.10 以降
param(
    [string]$BuildDir = "build",
    [string]$ZshRoot = "upstream\zsh",
    [switch]$Clean
)

$ErrorActionPreference = "Stop"
$ProjectRoot = Split-Path -Parent $PSScriptRoot
# 絶対パスが渡された場合はそのまま使う
$FullBuildDir = [IO.Path]::GetFullPath([IO.Path]::Combine($ProjectRoot, $BuildDir))
$FullZshRoot = [IO.Path]::GetFullPath([IO.Path]::Combine($ProjectRoot, $ZshRoot))

if (-not (Test-Path (Join-Path $FullZshRoot "Src\zsh.h"))) {
    throw "本家ソースがありません: $FullZshRoot (取得方法は UPSTREAM.md)"
}

# このスクリプトの成果物であることを確かめてから消す
if ($Clean -and (Test-Path (Join-Path $FullBuildDir "CMakeCache.txt"))) {
    Remove-Item -Recurse -Force $FullBuildDir
}

function Find-Ninja {
    $cmd = Get-Command ninja -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    foreach ($c in "$env:USERPROFILE\scoop\shims\ninja.exe", "$env:USERPROFILE\scoop\apps\perl\current\c\bin\ninja.exe") {
        if (Test-Path $c) { return $c }
    }
    throw "ninja が見つかりません (例: scoop install ninja)"
}

$CMakeArgs = @(
    "-G", "Ninja",
    "-S", $ProjectRoot,
    "-B", $FullBuildDir,
    "-DCMAKE_MAKE_PROGRAM=$(Find-Ninja)",
    "-DCMAKE_C_COMPILER=$((Get-Command gcc -ErrorAction Stop).Source)",
    "-DCMAKE_BUILD_TYPE=Release",
    "-DZSH_UPSTREAM_DIR=$($FullZshRoot -replace '\\', '/')"
)
& cmake @CMakeArgs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& cmake --build $FullBuildDir --parallel
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Build succeeded: $(Join-Path $FullBuildDir 'bin\zsh.exe')"
