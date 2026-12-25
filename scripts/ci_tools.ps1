# 自動検査で使うコンパイラと基本コマンドを取得する。版とハッシュを固定し、開発機と同じものを使う
param([Parameter(Mandatory)][string]$Destination)

$ErrorActionPreference = "Stop"
$tools = @{
    # GCC 15.2.0 (MSVCRT 版)。scoop の gcc と同じ取得元
    gcc       = @{
        Url    = "https://nuwen.net/files/mingw/components-20.0.7z"
        Sha256 = "561d873b7f95dbb39a34b7ab00050dc6028808310a847721a8aea5e5b0bff1c9"
    }
    coreutils = @{
        Url    = "https://github.com/uutils/coreutils/releases/download/0.13.0/coreutils-0.13.0-x86_64-pc-windows-msvc.zip"
        Sha256 = "a91c36e1abc911d47a835877f58bac9ac5ad00f01a1fb076d1012a2f39b4c8d0"
    }
}

# ハッシュの一致する取得物を返す。以前の分が残っていれば取得しない
function Get-Archive([string]$Name) {
    $tool = $tools[$Name]
    $file = Join-Path $Destination (Split-Path -Leaf $tool.Url)
    if (-not (Test-Path $file)) {
        Invoke-WebRequest -Uri $tool.Url -OutFile $file -MaximumRetryCount 3 -RetryIntervalSec 10
    }
    $actual = (Get-FileHash $file -Algorithm SHA256).Hash
    if ($actual -ne $tool.Sha256) {
        Remove-Item -Force $file
        throw "ハッシュが違う: $($tool.Url) ($actual)"
    }
    return $file
}

function Expand-With7z([string]$Archive, [string]$Into) {
    & 7z x -y "-o$Into" $Archive | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "展開できない: $Archive" }
}

# 配布物の中に、さらに部品ごとの書庫が入っている。必要な 2 つだけを 1 か所へ展開する
function Install-Gcc([string]$Into) {
    $parts = Join-Path $Destination "gcc-parts"
    Expand-With7z (Get-Archive "gcc") $parts
    foreach ($part in Get-ChildItem $parts -Recurse -Include "binutils-*.7z", "mingw-w64+gcc.7z") {
        Expand-With7z $part.FullName $Into
    }
    Remove-Item -Recurse -Force $parts
}

function Install-Coreutils([string]$Into) {
    $parts = Join-Path $Destination "coreutils-parts"
    Expand-With7z (Get-Archive "coreutils") $parts
    $source = (Get-ChildItem $parts -Recurse -Filter "coreutils.exe" | Select-Object -First 1).Directory.FullName
    Move-Item $source $Into
    Remove-Item -Recurse -Force $parts -ErrorAction SilentlyContinue
}

New-Item -ItemType Directory -Force $Destination | Out-Null
$Destination = (Resolve-Path $Destination).Path
$gcc = Join-Path $Destination "gcc"
$coreutils = Join-Path $Destination "coreutils"
if (-not (Test-Path $gcc)) { Install-Gcc $gcc }
if (-not (Test-Path $coreutils)) { Install-Coreutils $coreutils }

$paths = (Join-Path $gcc "bin"), $coreutils
if ($env:GITHUB_PATH) { $paths | Add-Content $env:GITHUB_PATH }
& (Join-Path $gcc "bin\gcc.exe") --version | Select-Object -First 1
& (Join-Path $coreutils "cat.exe") --version | Select-Object -First 1
