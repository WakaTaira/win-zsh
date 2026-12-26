# 公式テストスイート・Linux との突き合わせ・Windows 固有の検査・文書の例・高負荷の検査・対話テストをまとめて実行する。既知の失敗 (tests/expected_failures.json と tests/compat/known_failures.json) 以外があれば 1 を返す
param(
    [string]$BuildDir = "build",
    [string]$ZshRoot = "upstream\zsh",
    [int]$Jobs = 4,
    [switch]$SkipInteractive
)

$ErrorActionPreference = "Stop"
$ProjectRoot = Split-Path -Parent $PSScriptRoot
$FullBuildDir = [IO.Path]::GetFullPath([IO.Path]::Combine($ProjectRoot, $BuildDir))
$FullZshRoot = [IO.Path]::GetFullPath([IO.Path]::Combine($ProjectRoot, $ZshRoot))
$env:PYTHONUTF8 = "1"
$failed = 0

& python (Join-Path $PSScriptRoot "run_tests.py") -j $Jobs --build $FullBuildDir --zsh-root $FullZshRoot `
    --check (Join-Path $ProjectRoot "tests\expected_failures.json")
if ($LASTEXITCODE -ne 0) { $failed = 1 }

foreach ($name in "test_repository.py", "test_compat.py", "test_windows.py", "test_network.py", "test_recipes.py", "soak.py") {
    & python (Join-Path $ProjectRoot "tests\$name") (Join-Path $FullBuildDir "bin\zsh.exe")
    if ($LASTEXITCODE -ne 0) { $failed = 1 }
}

if (-not $SkipInteractive) {
    & python (Join-Path $ProjectRoot "tests\test_interactive.py") (Join-Path $FullBuildDir "bin\zsh.exe")
    if ($LASTEXITCODE -ne 0) { $failed = 1 }
    & python (Join-Path $ProjectRoot "tests\test_headless.py") (Join-Path $FullBuildDir "bin\zsh.exe")
    if ($LASTEXITCODE -ne 0) { $failed = 1 }
}
exit $failed
