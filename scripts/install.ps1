# ビルド済みの zsh を、普段使いのための場所へ写す。使用中の zsh.exe は名前を変えて退避し、次回の実行時に片付ける
param(
    [string]$Prefix = (Join-Path $HOME ".local\opt\win-zsh"),
    [string]$BuildDir = "build"
)

$ErrorActionPreference = "Stop"
$source = Join-Path (Split-Path -Parent $PSScriptRoot) $BuildDir
$bin = Join-Path $Prefix "bin"
$functions = Join-Path $Prefix "share\zsh\functions"
$exe = Join-Path $bin "zsh.exe"
New-Item -ItemType Directory -Force $bin, $functions | Out-Null

Get-ChildItem $bin -Filter "zsh.exe.old-*" | ForEach-Object {
    try { Remove-Item -LiteralPath $_.FullName -ErrorAction Stop } catch { Write-Host "使用中のため残した: $($_.Name)" }
}
if (Test-Path $exe) { Rename-Item $exe "zsh.exe.old-$(Get-Date -Format yyyyMMddHHmmss)" }
Copy-Item (Join-Path $source "bin\zsh.exe") $exe
Copy-Item (Join-Path $source "share\zsh\functions\*") $functions -Recurse -Force
Write-Host "設置した: $exe"
