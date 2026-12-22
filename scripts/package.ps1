# 配布用の zip (bin/zsh.exe、share/zsh/functions/、ライセンス) を作る。版名はリリースのタグから v を除いたもの
param(
    [Parameter(Mandatory)][string]$Version,
    [string]$BuildDir = "build",
    [string]$ZshRoot = "upstream\zsh"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$source = Join-Path $root $BuildDir
$stage = Join-Path $source "package"
$zip = Join-Path $source "win-zsh-$Version-x64.zip"
# GPL の補完関数。本家の LICENCE が認めるとおり、配布物からは除く
$gplFunctions = "_darcs", "_osc", "_qdbus", "_zypper"

if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
if (Test-Path $zip) { Remove-Item -Force $zip }
$bin = Join-Path $stage "bin"
$functions = Join-Path $stage "share\zsh\functions"
New-Item -ItemType Directory -Force $bin, $functions | Out-Null

Copy-Item (Join-Path $source "bin\zsh.exe") $bin
Copy-Item (Join-Path $source "share\zsh\functions\*") $functions -Recurse -Exclude ($gplFunctions + ".staged_stamp")
Copy-Item (Join-Path $root "LICENSE") $stage
Copy-Item (Join-Path $root $ZshRoot "LICENCE") (Join-Path $stage "LICENSE-zsh")

# 除外し損ねた GPL のファイルがあれば、配布物を作らない
$left = Get-ChildItem $functions -File -Recurse | Select-String -Pattern "released under the GPL|GNU General Public License as" -List
if ($left) { throw "GPL のファイルが含まれている: $($left.Path -join ', ')" }

Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
Write-Host "作成した: $zip"
Write-Host "SHA256: $((Get-FileHash $zip -Algorithm SHA256).Hash.ToLower())"
