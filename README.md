# win-zsh

本家 `zsh`（基準版 5.9.3）を、`cygwin1.dll`・`msys-2.0.dll`・WSL を介さず、Win32 API と Windows NT ネイティブ API（`ntdll.dll`）だけで Windows 上で動作させるネイティブ移植です。Windows Terminal などの ConPTY 端末上で動作します。

Windows 対応の本体は `win32/` の互換層（shim）にあり、本家ソースへの変更は `patches/` のパッチ列として分離・管理しています。

## 主な機能

- **シェル構文とプロセス制御**: `ntdll.dll!RtlCloneUserProcess` による Copy-on-Write `fork()` と外部プロセス起動用の Spawn Broker により、サブシェル `(...)`、コマンド置換 `$(...)`、プロセス置換 `<(...)` `>(...)`、シェル関数を含む多段パイプラインを本家 C コードのまま実行できます。
- **ジョブ制御とシグナル**: `&`、`fg`、`bg`、`jobs`、`kill`、`trap`、`Ctrl-C`、`Ctrl-Z`（ネイティブプログラムおよび zsh サブシェル）、ウィンドウリサイズ時の `SIGWINCH` が動作します。
- **対話機能とプラグイン**: ZLE 行編集（UTF-8 / 絵文字などの補助面文字対応）、`RPROMPT`、`compinit` による補完、`zsh/zpty`、`zsh/regex`、`zsh/datetime`、`zsh/system`（`zsystem flock` を含む）などの内蔵モジュールが利用できます。`oh-my-zsh`、`zsh-autosuggestions`、`zsh-syntax-highlighting`、`zsh-async`、`pure` の動作を確認しています。
- **Windows パスとスクリプト実行**: `C:/...`、`/c/...`、`C:\...`、`//server/share`、`/tmp`、`/dev/null`、`/dev/zero`、`/dev/urandom` 等を扱えます。`.exe` / `.com` / `.cmd` / `.bat` の拡張子解決に加え、`#!/bin/bash` や `#!/usr/bin/env -S ...` などのシバン付きスクリプト、シバンのない `.ps1` の実行に対応しています。

## インストール（scoop）

ビルドせずに使う場合は、[scoop](https://scoop.sh/) で配布版を入れます。

```powershell
scoop bucket add wakataira https://github.com/WakaTaira/scoop-bucket
scoop install win-zsh
```

`zsh` で起動します。端末に登録するときは、`$HOME\scoop\apps\win-zsh\current\bin\zsh.exe` を直接指定してください。[Releases](https://github.com/WakaTaira/win-zsh/releases) の zip を任意のフォルダに展開しても動作します。

## ビルドに必要なもの

- Windows 10 / 11（64bit / x86_64。動作確認は Windows 11 Build 26300）
- MinGW-w64 GCC（`x86_64-w64-mingw32-gcc`。動作確認は GCC 15.2.0）
- CMake 3.20 以降
- Ninja
- Python 3.10 以降（コード生成および検査スクリプト用。標準ライブラリのみ使用）
- Git
- PowerShell 7（`pwsh`）

管理者権限や、`autoconf`・`awk`・`sh` などの POSIX ビルド環境は不要です。

## ビルド

1. 本家 `zsh` のリポジトリを `upstream/zsh` に取得し、パッチを適用します（改行コード変換を防ぐため `core.autocrlf=false` を指定します）。

```powershell
git clone --config core.autocrlf=false https://github.com/zsh-users/zsh.git upstream/zsh
python scripts/sync_upstream.py apply
```

2. ビルドスクリプトを実行します。

```powershell
pwsh scripts/build.ps1
```

成功すると、以下の成果物が生成されます。

- `build/bin/zsh.exe`: シェル本体（有効なモジュールを静的リンク済み）
- `build/share/zsh/functions/`: `compinit` 等の付属シェル関数一式

クリーンビルドを行う場合は `pwsh scripts/build.ps1 -Clean` を実行します（`build/` 全体が削除されます）。

## 検査

公式テストスイート（`Test/*.ztst`）、ConPTY 経由の対話テスト、`--headless` のテストをまとめて実行します。最後のテストでは、最小化されたウィンドウが数秒開きます。

```powershell
pwsh scripts/test.ps1
```

`tests/expected_failures.json` に登録された既知の失敗以外が発生した場合、終了コード `1` を返します。

個別に実行する場合は以下のコマンドを使用します。

```powershell
# 公式テストで特定のスイートだけを実行する（前方一致）
python scripts/run_tests.py A04 D03

# 対話テストだけを実行する（-k でテスト名絞り込み可）
python tests/test_interactive.py build/bin/zsh.exe

# --headless と、端末なしでの起動だけを実行する
python tests/test_headless.py build/bin/zsh.exe
```

公式テストの実行には、ビルド時に生成される補助コマンド（`build/bin/ztst_helpers/`）のほか、`cat`・`sort`・`wc` 等の基本的な外部コマンドが `PATH`（または `~/scoop/apps/uutils-coreutils/current`）にあることを前提としています。

## 設置と起動

### 設置

ビルド済みの `zsh.exe` と付属関数を普段使いのディレクトリへ配置するには、`scripts/install.ps1` を実行します。

```powershell
# 既定の設置先: $HOME\.local\opt\win-zsh
pwsh scripts/install.ps1

# 設置先を指定する場合
pwsh scripts/install.ps1 -Prefix C:\Tools\win-zsh
```

設置先に稼働中の `zsh.exe` がある場合でも、`zsh.exe.old-<日時>` に退避してから新しいバイナリを配置するため、使用中のシェルを閉じずに更新できます（退避ファイルは次回以降の実行時に削除されます）。`bin/zsh.exe` と `share/zsh/functions/` の相対位置を保てば、任意のフォルダへ移動しても動作します。

### 起動

設置先の `zsh.exe` を直接実行するか、Windows Terminal のプロファイルにコマンドラインとして登録して起動します。

```powershell
& "$HOME\.local\opt\win-zsh\bin\zsh.exe"
```

起動時に `HOME` が未設定の場合は `USERPROFILE` が使われ、`PATH` は Windows の `;` 区切りから zsh 内部の `:` 区切り（スラッシュ表記）へ自動変換されます。外部プログラムを起動する際は Windows 形式の `PATH` に戻して渡されます。

### ウィンドウを出さずに実行する（`--headless`）

タスクスケジューラなどからスクリプトを動かすときは、先頭の引数に `--headless` を付けます（Windows 11 24H2 以降）。

```powershell
zsh.exe --headless C:\path\to\script.zsh
```

- コンソールウィンドウは一度も作られません。スクリプトから起動したコマンドも、見えないコンソールを共有します。
- 終了コードはそのまま起動元に返ります。
- `zsh.exe` が強制終了されると（タスクの「停止」を含む）、起動した子孫も終了します。通常の終了では、`&` で残したジョブは動き続けます。
- 画面への出力は見えません。必要な出力はファイルへリダイレクトしてください。標準入力は、指定がなければ空（EOF）になります。
- 端末の中で実行した場合は、その端末をそのまま使います。
- scoop の `shims\zsh.exe` は別のコンソールプログラムのため、経由するとウィンドウが出ます。`scoop\apps\win-zsh\current\bin\zsh.exe` を指定してください。

24H2 より前の Windows では、`--headless` を付けてもウィンドウが表示されます。

## 主な制約

Windows および NTFS の仕組みに起因する主な制約は以下のとおりです。理由と代替手段の全一覧は [DESIGN.md](DESIGN.md) の 5 章を参照してください。

- **ファイルシステム上の FIFO と権限**: `mkfifo` コマンドによる永続的な FIFO 作成、`chmod +x` だけでの実行権付与、`chmod` による読み取り禁止や setuid / setgid / sticky ビットには対応していません（プロセス置換 `<(...)` `>(...)` は名前付きパイプで動作します）。
- **`tee >(...)` の制限**: Windows の名前付きパイプは切り詰めオープン（`TRUNCATE_EXISTING` 等）を拒否するため、MSYS 製や Rust 製の `tee` に `>(...)` を渡すと失敗します。zsh の複数リダイレクト（`cmd1 > >(cmd2) > file`）で代替できます。
- **使用中ディレクトリの操作**: カレントディレクトリとして使用中のフォルダは Windows がハンドルで保護するため、改名・削除できません。
- **MSYS 製プログラムへの `Ctrl-Z`**: MSYS ランタイムとの端末制御の競合を避けるため、MSYS 製プログラムを `Ctrl-Z` で一時停止することはできません（`Ctrl-C` による中断や、最初から `&` を付けたバックグラウンド実行は可能です）。
- **`zsh/zpty` 内の外部プログラム**: `zpty` 用の擬似端末はパイプと自前の行規律で実装しているため、zsh 同士では端末として振る舞いますが、外部プログラムからはパイプに見えます。
- **パスの長さ制限と未対応モジュール**: 互換層のパス処理は従来の `MAX_PATH`（約 260 文字）を基準としたバッファ長に従っています。また、UNIX ドメインソケット（`zsh/net/socket`）や外部 C ライブラリに依存する一部のモジュール（`zsh/curses`、`zsh/pcre`、`zsh/db/gdbm` 等）は除外しています（POSIX 拡張正規表現は `zsh/regex` で利用できます）。

## 配布物の作成

検査に合格したビルドから、リリースに添付する zip を作ります。版名は `<本家の版>-windows.<番号>`、タグはその先頭に `v` を付けたものです。

```powershell
pwsh scripts/package.ps1 -Version 5.9.3-windows.2
```

## 詳しい文書

- [DESIGN.md](DESIGN.md): アーキテクチャ設計（`RtlCloneUserProcess` と Spawn Broker の仕組み、プロセス表、コンソール・擬似端末・FIFO の設計）、制約と代替手段、Linux との対応一覧
- [UPSTREAM.md](UPSTREAM.md): 本家 `zsh` の新しい版への追従手順、パッチ一覧、動作確認とテスト結果の記録、取得物の出所

## ライセンス

このリポジトリのコードは [MIT License](LICENSE) です。ただし、本家 `zsh` に由来する部分（`patches/` の内容と、ビルドした `zsh.exe`・付属関数）には、本家のライセンス（[LICENCE](https://github.com/zsh-users/zsh/blob/master/LICENCE)）が適用されます。

本家の付属関数のうち、GPL の補完関数（`_darcs`、`_osc`、`_qdbus`、`_zypper`）は配布版の zip に含めていません。自分でビルドした場合は含まれます。
