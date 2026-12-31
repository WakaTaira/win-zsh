# 配布用の zip (bin/zsh.exe、share/zsh/ の付属関数と説明、ライセンス) を作る。版名はリリースのタグから v を除いたもの
param(
    [Parameter(Mandatory)][string]$Version,
    [string]$BuildDir = "build",
    [string]$ZshRoot = "upstream\zsh"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
# 絶対パスが渡された場合はそのまま使う
$source = [IO.Path]::GetFullPath([IO.Path]::Combine($root, $BuildDir))
$stage = Join-Path $source "package"
$zip = Join-Path $source "win-zsh-$Version-x64.zip"
# GPL の補完関数。本家の LICENCE が認めるとおり、配布物からは除く
$gplFunctions = "_darcs", "_osc", "_qdbus", "_zypper"

# フォルダの中の付属関数を「名前 中身のハッシュ」の一覧にする。写すときに改行を LF にそろえるため、CR は除いて比べる
function Get-FunctionList([string[]]$Folder) {
    $files = Get-ChildItem $Folder -File -Recurse -Exclude (@(".distfiles", ".cvsignore", ".gitignore", "Makefile.in", "*.zwc") + $gplFunctions)
    foreach ($file in $files) {
        $text = [IO.File]::ReadAllText($file.FullName, [Text.Encoding]::Latin1).Replace("`r`n", "`n")
        $hash = [Security.Cryptography.SHA256]::HashData([Text.Encoding]::Latin1.GetBytes($text))
        "$($file.Name) $([Convert]::ToHexString($hash))"
    }
}

$zsh = Join-Path $source "bin\zsh.exe"
$pcreLicense = Join-Path $source "licenses\LICENSE-pcre2"

# PCRE2 を外したビルドを、気付かずに配布しない。ライセンスは構成の時点で置かれ、
# その後にビルドしていなければ zsh.exe は古いままなので、実際に読み込んで確かめる
if (-not (Test-Path $pcreLicense)) { throw "PCRE2 を組み込んでいない構成である: $source" }
& $zsh -fc "zmodload zsh/pcre"
if ($LASTEXITCODE -ne 0) { throw "zsh/pcre を読み込めない。ビルドし直すこと: $zsh" }

if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
if (Test-Path $zip) { Remove-Item -Force $zip }
$bin = Join-Path $stage "bin"
$functions = Join-Path $stage "share\zsh\functions"
New-Item -ItemType Directory -Force $bin, $functions | Out-Null

Copy-Item $zsh $bin
Copy-Item (Join-Path $source "share\zsh\functions\*") $functions -Recurse -Exclude $gplFunctions
# 初回の起動で読む台本と、run-help の説明。無ければ止まる
Copy-Item (Join-Path $source "share\zsh\scripts"), (Join-Path $source "share\zsh\help") (Split-Path $functions) -Recurse
# 古いビルドの関数を配布しない。パッチを当てた今の作業ツリーと、過不足なく一致することを確かめる
$originals = "Functions", "Completion" | ForEach-Object { Join-Path $root $ZshRoot $_ }
$different = Compare-Object @(Get-FunctionList $originals) @(Get-FunctionList $functions)
if ($different) {
    $names = $different.InputObject | ForEach-Object { ($_ -split " ")[0] } | Sort-Object -Unique
    throw "付属関数が本家の作業ツリーと一致しない。ビルドし直すこと: $($names -join ', ')"
}
Copy-Item (Join-Path $root "LICENSE") $stage
Copy-Item ([IO.Path]::Combine($root, $ZshRoot, "LICENCE")) (Join-Path $stage "LICENSE-zsh")
# 組み込んだライブラリのライセンス。CMake の構成時に置かれる (cmake/pcre2.cmake)
Copy-Item $pcreLicense $stage
# 文字の幅と種類の表 (win32/src/unicode_table.h) の元になったデータのライセンス
Copy-Item ([IO.Path]::Combine($root, "win32", "src", "LICENSE-unicode")) $stage

# 除外し損ねた GPL のファイルがあれば、配布物を作らない
$left = Get-ChildItem $functions -File -Recurse | Select-String -Pattern "released under the GPL|GNU General Public License as" -List
if ($left) { throw "GPL のファイルが含まれている: $($left.Path -join ', ')" }

Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
# プロセスの複製などがマルウェアと似ているため、誤検知されるものを気付かずに配布しない
$defender = Join-Path $env:ProgramFiles "Windows Defender\MpCmdRun.exe"
$report = if (Test-Path $defender) { & $defender -Scan -ScanType 3 -File $zip -DisableRemediation }
if ($report -match "found no threats") {
    Write-Host "Microsoft Defender: 脅威なし"
} elseif ($LASTEXITCODE -eq 2 -and $report -match "Threat") {
    Remove-Item -Force $zip
    throw "Microsoft Defender が脅威を検出した:`n$($report -join "`n")"
} else {
    Write-Warning "Microsoft Defender で検査できなかった:`n$($report -join "`n")"
}

Write-Host "作成した: $zip"
Write-Host "SHA256: $((Get-FileHash $zip -Algorithm SHA256).Hash.ToLower())"
