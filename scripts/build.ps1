# zsh.exe をビルドする。必要なもの: gcc (MinGW-w64)、cmake、ninja、Python 3.10 以降
# 下に無い指定 (-DWINZSH_PCRE=OFF など) は、cmake へ渡す
# 引用符で囲んだ '-D名前=値' が BuildDir に入らないよう、名前の無い値は受け取らない
[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$BuildDir = "build",
    [string]$ZshRoot = "upstream\zsh",
    [switch]$Clean,
    [Parameter(ValueFromRemainingArguments)][string[]]$CMakeOptions
)

$ErrorActionPreference = "Stop"
$ProjectRoot = Split-Path -Parent $PSScriptRoot
# 絶対パスが渡された場合はそのまま使う
$FullBuildDir = [IO.Path]::GetFullPath([IO.Path]::Combine($ProjectRoot, $BuildDir))
$FullZshRoot = [IO.Path]::GetFullPath([IO.Path]::Combine($ProjectRoot, $ZshRoot))

if (-not (Test-Path (Join-Path $FullZshRoot "Src\zsh.h"))) {
    throw "本家ソースがありません: $FullZshRoot (取得方法は UPSTREAM.md)"
}

# git pull などで patches/ だけが新しくなっていれば、警告を表示して続ける。try が使う別のソースは対象にしない
if ($FullZshRoot -eq (Join-Path $ProjectRoot "upstream\zsh") -and (Test-Path (Join-Path $FullZshRoot ".git"))) {
    & python (Join-Path $PSScriptRoot "sync_upstream.py") status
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

# PowerShell が 2 つに分けた '-D名前=値' を、元の 1 つに戻す
# 分かれるのは、最初のコロン (pwsh -File ではコロンも消える) と、PowerShell の中で打ったときの小数点である
function Join-CMakeOption([string[]]$Parts) {
    $joined = @()
    foreach ($part in $Parts) {
        if ($part.StartsWith("-")) { $joined += $part; continue }
        if (-not $joined -or $joined[-1] -cnotmatch '^-D.') { throw "分からない指定: $part" }
        $colon = if ($joined[-1].EndsWith(":") -or $part.StartsWith(".")) { "" } else { ":" }
        $joined[-1] += $colon + $part
    }
    $joined
}

$CMakeArgs = @(
    "-G", "Ninja",
    "-S", $ProjectRoot,
    "-B", $FullBuildDir,
    "-DCMAKE_MAKE_PROGRAM=$(Find-Ninja)",
    "-DCMAKE_C_COMPILER=$((Get-Command gcc -ErrorAction Stop).Source)",
    "-DCMAKE_BUILD_TYPE=Release",
    "-DZSH_UPSTREAM_DIR=$($FullZshRoot -replace '\\', '/')"
) + @(Join-CMakeOption $CMakeOptions)
& cmake @CMakeArgs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& cmake --build $FullBuildDir --parallel
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Build succeeded: $(Join-Path $FullBuildDir 'bin\zsh.exe')"
