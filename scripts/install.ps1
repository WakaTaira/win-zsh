# ビルド済みの zsh を、普段使いのための場所へ写す。使用中の zsh.exe は名前を変えて退避し、次回の実行時に片付ける
param(
    [string]$Prefix = (Join-Path $HOME ".local\opt\win-zsh"),
    [string]$BuildDir = "build"
)

$ErrorActionPreference = "Stop"
# 絶対パスが渡された場合はそのまま使う
$source = [IO.Path]::GetFullPath([IO.Path]::Combine((Split-Path -Parent $PSScriptRoot), $BuildDir))
$builtExe = Join-Path $source "bin\zsh.exe"
$builtShare = Join-Path $source "share\zsh"
$bin = Join-Path $Prefix "bin"
$exe = Join-Path $bin "zsh.exe"
$staged = "$exe.new"
$retired = "$exe.old-$(Get-Date -Format yyyyMMddHHmmssfff)"

# 今の zsh.exe と新しいものを入れ替える。途中で失敗したら元に戻し、zsh.exe が無いままにしない
function Switch-Executable {
    $replacing = Test-Path -LiteralPath $exe
    if ($replacing) { Move-Item -LiteralPath $exe -Destination $retired }
    try {
        Move-Item -LiteralPath $staged -Destination $exe
    } catch {
        if ($replacing) { Move-Item -LiteralPath $retired -Destination $exe }
        throw
    }
}

# 前回までに退避したものを消す。まだ使われているものは残す
function Remove-Retired {
    $current = Split-Path -Leaf $retired
    foreach ($old in Get-ChildItem -LiteralPath $bin -Filter "zsh.exe.old-*" | Where-Object Name -NE $current) {
        try { Remove-Item -LiteralPath $old.FullName -ErrorAction Stop } catch { Write-Host "使用中のため残した: $($old.Name)" }
    }
}

# 設置先に触れる前に、写す元がそろっていることを確かめる
$shared = "functions", "scripts", "help"
foreach ($path in @($builtExe) + @($shared | ForEach-Object { Join-Path $builtShare $_ })) {
    if (-not (Test-Path -LiteralPath $path)) { throw "ビルドした zsh が無い: $path (先に scripts/build.ps1 を実行すること)" }
}
New-Item -ItemType Directory -Force $bin | Out-Null
# 時間のかかる写しを先に済ませる。zsh.exe が無い時間は、名前を変える間だけになる
Copy-Item -LiteralPath $builtExe -Destination $staged -Force
foreach ($name in $shared) {
    $folder = Join-Path $Prefix "share\zsh\$name"
    New-Item -ItemType Directory -Force $folder | Out-Null
    Get-ChildItem -LiteralPath (Join-Path $builtShare $name) | Copy-Item -Destination $folder -Recurse -Force
}
Switch-Executable
Remove-Retired

Write-Host "設置した: $exe"
if (($env:PATH -split ";").TrimEnd("\") -notcontains (Resolve-Path -LiteralPath $bin).ProviderPath) {
    Write-Host "zsh という名前で起動するには、このフォルダを PATH に加えること: $bin"
}
