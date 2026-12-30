# win-zsh

[English](README.en.md)

本家 `zsh`（基準版 5.9.3）を、`cygwin1.dll`・`msys-2.0.dll`・WSL を介さず、Win32 API と Windows NT ネイティブ API（`ntdll.dll`）だけで Windows 上で動作させるネイティブ移植です。Windows Terminal などの ConPTY 端末上で動作します。

Windows 対応の本体は `win32/` の互換層（shim）にあり、本家ソースへの変更は `patches/` のパッチ列として分離・管理しています。

## 主な機能

- **シェル構文とプロセス制御**: `ntdll.dll!RtlCloneUserProcess` による Copy-on-Write `fork()` と外部プロセス起動用の Spawn Broker により、サブシェル `(...)`、コマンド置換 `$(...)`、プロセス置換 `<(...)` `>(...)`、シェル関数を含む多段パイプラインを本家 C コードのまま実行できます。
- **ジョブ制御とシグナル**: `&`、`fg`、`bg`、`jobs`、`kill`、`trap`、`Ctrl-C`、`Ctrl-Z`（ネイティブプログラムおよび zsh サブシェル）、ウィンドウリサイズ時の `SIGWINCH` が動作します。
- **対話機能とプラグイン**: ZLE 行編集（UTF-8 / 絵文字などの補助面文字対応）、`RPROMPT`、`compinit` による補完、`zsh/zpty`、`zsh/regex`、`zsh/datetime`、`zsh/system`（`zsystem flock` を含む）などの内蔵モジュールが利用できます。`oh-my-zsh`、`zsh-autosuggestions`、`zsh-syntax-highlighting`、`zsh-async`、`pure` の動作を確認しています。
- **Perl 互換の正規表現**: `zsh/pcre`（`pcre_compile`・`pcre_match`、`setopt rematch_pcre` での `=~`）が、PCRE2 の静的な組み込みにより UTF-8 で使えます。
- **ログオンの監視と拡張属性**: `zsh/watch`（`WATCH`、`log`）は Windows にログオン中の利用者を、`zsh/attr`（`zgetattr` など）は NTFS の代替データストリームを扱います。
- **ネットワーク**: `zsh/net/tcp`（`ztcp`）、`zsh/net/socket`（`zsocket`）、`zsh/zftp` が、サブシェルやパイプの中も含めて動作します。
- **クリップボード・ファイル監視・小道具**: `/dev/clipboard`、`zfswatch`、`tee`・`timeout`・`flock` などを内蔵しています（[Windows 向けの追加機能](#windows-向けの追加機能)）。
- **Windows パスとスクリプト実行**: `C:/...`、`/c/...`、`C:\...`、`//server/share`、`/tmp`、`/dev/null`、`/dev/zero`、`/dev/urandom` 等を扱えます。`.exe` / `.com` / `.cmd` / `.bat` の拡張子解決に加え、`#!/bin/bash` や `#!/usr/bin/env -S ...` などのシバン付きスクリプト、シバンのない `.ps1` の実行に対応しています。

## インストール

ビルドせずに使う場合は、[Releases](https://github.com/WakaTaira/win-zsh/releases) の zip を任意のフォルダ（`zsh.exe` までのパスが 260 文字未満の場所）に展開し、`bin\zsh.exe` を起動します。端末に登録するときも、この `zsh.exe` を直接指定してください。

## ビルドに必要なもの

- Windows 10 / 11（64bit / x86_64。手元での動作確認は Windows 11 Build 26300。Windows Server 2025 と 2022 では自動検査を行う。Windows 10 22H2 と Windows 11 Insider（Build 29728）は、仮想マシンで全検査を確認）
  - ARM64 の Windows では使えません。起動すると、理由を表示して終了します。代わりに WSL を使ってください。v5.9.3-windows.3 以前は終了せず、サブシェルや `$(...)` が空の結果になるため、ARM64 では使わないでください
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

最初のビルドでは、PCRE2 の公式リリースの書庫を `upstream/` へ取得し、SHA256 を確かめて組み込みます。60 秒以内に取得できないときは警告を出し、`zsh/pcre` だけを外してビルドを続けます。ネットワークに接続できない環境で組み込むには、警告に表示された書庫を `upstream/` に置いてください。最初から組み込まない場合は、CMake に `-DWINZSH_PCRE=OFF` を指定します。

クリーンビルドを行う場合は `pwsh scripts/build.ps1 -Clean` を実行します（`build/` 全体が削除されます）。

## 検査

公式テストスイート（`Test/*.ztst`）、Linux の `zsh` で記録した出力との突き合わせ（`tests/compat/`）、Windows 固有の振る舞いのテスト、ソケットのテスト、`docs/recipes.md` の例、1 分間の高負荷の検査、ConPTY 経由の対話テスト、`--headless` のテスト、文書の番号などの確認をまとめて実行します。テストの多くは、画面に表示されない別のウィンドウステーションの中で動きます。`--headless` とソケットのテストは通常のウィンドウステーションで動きますが、ウィンドウを作らない方法で起動します。そのため、ウィンドウは開かず、利用者のクリップボードにも触れません。ウィンドウを実際に開くテストは、`python tests/test_headless.py --visible` としたときだけ実行します。

```powershell
pwsh scripts/test.ps1
```

`tests/expected_failures.json` と `tests/compat/known_failures.json` に登録された既知の失敗以外が発生した場合、終了コード `1` を返します。

個別に実行する場合は以下のコマンドを使用します。

```powershell
# 公式テストで特定のスイートだけを実行する（前方一致）
python scripts/run_tests.py A04 D03

# Linux との突き合わせだけを実行する（-k で台本名絞り込み可）
python tests/test_compat.py build/bin/zsh.exe

# 対話テストだけを実行する（-k でテスト名絞り込み可）
python tests/test_interactive.py build/bin/zsh.exe

# --headless と、端末なしでの起動だけを実行する
python tests/test_headless.py build/bin/zsh.exe

# ソケットの検査だけを実行する（127.0.0.1 と ::1 だけを使う）
python tests/test_network.py build/bin/zsh.exe

# docs/recipes.md の例だけを実行する
python tests/test_recipes.py build/bin/zsh.exe

# 文書の番号や本数と、スクリプトが古い Python でも読めることを確かめる
python tests/test_repository.py

# fork・パイプ・シグナル・ソケットなどを繰り返し、ハンドルやメモリの漏れを調べる（24h なども指定できる）
python tests/soak.py build/bin/zsh.exe --time 10m

# 起動・glob・条件式などの所要時間を測る（複数の exe を渡すと交互に実行して比べる）
python tests/bench.py build/bin/zsh.exe
```

公式テストの実行には、ビルド時に生成される補助コマンド（`build/bin/ztst_helpers/`）のほか、`cat`・`sort`・`wc` 等の基本的な外部コマンドが `PATH`（または `~/scoop/apps/uutils-coreutils/current`）にあることを前提としています。突き合わせの台本では、Git for Windows 付属の `sed`・`awk` などを使います。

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

## Windows 向けの追加機能

### クリップボード（`/dev/clipboard`）

ファイルと同じように読み書きできます。外部プログラムの標準入出力や引数にも使えます。

```zsh
print hello > /dev/clipboard              # 書く（追記は >>）
text=$(</dev/clipboard)                   # 読む
cp shot.png /dev/clipboard/png            # 画像をコピーする
cat </dev/clipboard/png > shot.png        # 画像を保存する
print -l $PWD/*.pdf > /dev/clipboard/files   # ファイルをコピーした状態にする（1 行 1 パス）
cat </dev/clipboard/formats               # 今ある形式の一覧
```

- 形式は `/text`（既定）、`/png`、`/html`、`/files` です。スクリーンショットなど、他のアプリが置いた画像も PNG として読めます。
- テキストは UTF-8 で扱い、改行は読むときに LF、書くときに CRLF へ変換します。
- 指定した形式が無いときに読むと `no such file or directory` になります。UTF-8 でないテキストや PNG でないデータを書くと、元の内容を変えずにエラーになります。

### ファイル監視（`zfswatch`）

```zsh
zmodload zsh/win/watch

# 変更のたびに make を実行する（-r は下位のフォルダも含む、-p は対象、-i は除外）
zfswatch -r -p '*.(c|h)' -i '(.git|build)' -x 'make' src

# FD で受け取り、変更の内容を調べる
zfswatch -r -v fd src
while zfswatch -u $fd; do
  for kind file old in "${reply[@]}"; do print "$kind $file"; done
done
```

- 種別は `create`・`delete`・`modify`・`rename` のほか、変更が多すぎて個別に伝えられないときの `overflow`（フォルダを調べ直してください）と、監視を続けられなくなったときの `gone` です。
- 変更は 0.1 秒静かになるまでまとめて届きます（`-w 秒` で変更）。`-u` の終了状態は、変更ありが 0、`-t` の時間切れが 1、監視の終了とエラーが 2 です。
- FD は `zselect` や `zle -F` でも待てます。監視をやめるときは `zfswatch -c $fd` を実行します。
- 実行するコマンドが監視対象へ書き込むと、繰り返し実行されます。出力先は `-i` で除いてください。

### 内蔵の小道具

`tee`・`stty`・`flock`・`mkfifo`・`pgrep`・`pkill`・`pidof`・`timeout`・`setsid` は、外部コマンドが無くても使えます。最初に使ったときに自動で読み込まれます。

- `tee >(cmd)` のようなプロセス置換への書き込みや、サブシェルからの `stty` も動作します。
- 外部のコマンドを使うには、`command tee` や `tee.exe` と書くか、`disable tee` を実行します。対応していない指定は、同名の外部コマンドへ渡します。
- `timeout 5 cmd` は GNU と同じ動作です。`cmd` が zsh のスクリプトなら、その中で動いている外部プログラムも一緒に止めます（[例外](DESIGN.md#5-制約と代替)があります）。`timeout /t 5` のような Windows の書き方は、Windows 付属の `timeout.exe` へ渡します。
- `setsid zsh script.zsh` で起動すると、端末を閉じても動き続けます。Linux と同じく、プロンプトからはすぐに戻り、スクリプトの中では終わるまで待ちます（`setsid -f` ならすぐに戻ります）。端末への出力は捨てられるため、残すには `> log 2>&1` を付けてください。止めるには、スクリプトの中で `print $$ > pid` として番号を残し、別の端末から `kill $(<pid)` を実行します。

### 待ち受けるアドレスの指定

`ztcp -l` は、Linux と同じくすべてのアドレスで待ち受けます。環境変数 `WINZSH_LISTEN_ADDRESS` に `127.0.0.1` などを設定すると、そのアドレスだけで待ち受け、ファイアウォールの確認画面が出ません。

### 追跡ログ（`WINZSH_TRACE`）

環境変数 `WINZSH_TRACE` にファイル名を設定して起動すると、fork・exec・wait・kill・シグナルの配送・パイプ・ファイルを開く操作・端末の設定変更などを、1 件 1 行で追記します。動かない原因を調べるときや、不具合の報告に使えます。

```zsh
WINZSH_TRACE=trace.log zsh ./job.zsh
```

```
2026-12-25T01:23:45.678901Z 12345 exec path="C:/Windows/System32/cmd.exe" argc=3
2026-12-25T01:23:45.679512Z 12345 exec-start win32_pid=23456
```

- 時刻は UTC、次の数字は zsh から見た PID です。fork した子や入れ子の zsh も同じファイルへ書き、行は混ざりません。
- `read-head` は、実行できるファイルかどうかを調べるために先頭を読んだことを表します。
- **開いたファイルや実行したプログラムのパスは記録されます。** 他人に渡す前に中身を確かめてください。
- コマンドの引数には秘密が含まれることがあるため、既定では個数だけを記録します。`WINZSH_TRACE_ARGS=1` も設定すると中身を記録します。環境変数の値と、読み書きした内容は記録しません。
- ソケットの操作は記録しません。ファイルは自動では消えず、大きくなり続けます。

## 全利用者向けの設定ファイル

Linux の `/etc/zshenv`・`/etc/zshrc` などに当たるファイルは、`zsh.exe` の一つ上のフォルダにある `etc` から読み込みます。たとえば `bin\zsh.exe` に対しては `etc\zshenv` です。scoop で更新すると新しい版のフォルダに切り替わり、このフォルダは引き継がれません。個人の設定には `~/.zshenv` や `~/.zshrc` を使ってください。

## 主な制約

Windows および NTFS の仕組みに起因する主な制約は以下のとおりです。理由と代替手段の全一覧は [DESIGN.md](DESIGN.md) の 5 章を参照してください。

- **ログオフとシャットダウン**: 端末を閉じると `HUP`、ログオフとシャットダウンでも `HUP` の `trap` が動き、後始末に使えるのは約 4 秒です。対話シェルの履歴も保存します。シャットダウンでは、`HUP` の直後に `TERM` も届くことがあります。`--headless` と `setsid` のスクリプトに届くのは `TERM` です。ただし、端末の中から起動した `--headless` には、端末と同じものが届きます。スクリプトでは `HUP` と `TERM` の両方に `trap` を設定してください。ログオフとシャットダウンの間は、Windows の制限により、端末で動いている zsh から外部コマンドを起動できません。ファイルへの書き込みなど、zsh の中だけで済む後始末にしてください。従来のコンソールの画面では、端末への出力も止まり、`trap` がそこから進まなくなります。`--headless` と `setsid` では外部コマンドも使えます。
- **FIFO**: `mkfifo` で作った FIFO は zsh だけが開けます。`cat` や `sort` など読むだけの主なコマンドには引数で渡せますが、それ以外は `cmd < p` や `cmd > p` と書いてください。Git Bash や WSL の FIFO とはつながりません。
- **ファイルの権限**: `chmod +x` だけでの実行権付与、`chmod` による読み取り禁止や setuid / setgid / sticky ビットには対応していません。
- **MSYS 製プログラムへの FD 3 以降の引き継ぎ**: Git for Windows の `sh` などには、FD 0〜2 だけが渡ります（ネイティブ製プログラムには 3 以降も渡ります）。
- **外部プログラムへの `kill`**: `kill -INT` では Python や Node.js などの後始末が動きます。`kill -TERM` で後始末ができるのは、Windows のシャットダウンの通知を受け取る Go などのプログラムと Git Bash 製だけで、ほかはその場で終わります。
- **資源制限**: `ulimit` は `-t`（CPU 時間）と `-v`・`-d`（メモリ）が有効です。`-c` も受け付けますが、Windows では core ファイルを作らないため効果はありません。`-f`・`-n`・`-u`・`-m`・`-l`・`-s` を有限の値に変えようとするとエラーになります。
- **`BG_NICE`**: 既定で無効です。Windows では、優先度を下げたジョブは CPU が埋まっている間まったく進まないためです。`setopt bgnice` で有効にできます。
- **`read` の行編集**: 上矢印や `F7` による、コンソール標準の履歴呼び出しは使えません。
- **使用中ディレクトリの操作**: カレントディレクトリとして使用中のフォルダは Windows がハンドルで保護するため、改名・削除できません。
- **MSYS 製プログラムへの `Ctrl-Z`**: MSYS ランタイムとの端末制御の競合を避けるため、MSYS 製プログラムを `Ctrl-Z` で一時停止することはできません（`Ctrl-C` による中断や、最初から `&` を付けたバックグラウンド実行は可能です）。
- **`zsh/zpty` 内の外部プログラム**: `zpty` 用の擬似端末はパイプと自前の行規律で実装しているため、zsh 同士では端末として振る舞いますが、外部プログラムからはパイプに見えます。
- **Windows で使えない文字を含むファイル名**: `log-12:30.txt` のような名前（`:` `?` `*` `|` `<` `>` `"` と制御文字）は、使えない文字を特別な文字に置き換えて保存します。zsh・Git Bash・WSL では元の名前で扱えますが、次の点に注意してください。
  - エクスプローラーなど、ほかのアプリでは、置き換えた文字が `□` などの記号で表示されます。
  - zsh から Windows 製のプログラムへ名前を渡しても、そのファイルは開けません（`notepad log-12:30.txt` など）。`:` を含む名前では、エラーにならずに `log-12` の代替データストリームを読み書きすることもあります。出力先や削除の対象には渡さないでください。
  - `ファイル名:ストリーム名` の形では、代替データストリーム（`Zone.Identifier` など）を読み書きできません。`\\?\` で始まる絶対パスか `zsh/attr` を使ってください。
  - `c:memo` のように「英字 1 文字と `:`」で始まる名前は、ドライブの指定とみなします。
  - 置き換えに使う文字は、一部のアイコンフォントの絵文字と同じです。その絵文字を名前に含む既存のファイルは、`|` などの記号に見え、一覧の結果を Windows 製のプログラムへ渡しても開けません。
  - 末尾のピリオドと空白は、これまでどおり Windows が取り除きます。
- **260 文字以上のパス**: Windows の「長いパス」の設定（レジストリの `LongPathsEnabled`）が有効なら、読み書き・検索・削除・`cd` ができます。無効の場合は、これまでどおり約 260 文字までです。有効でも、次の制約があります。
  - 258 文字を超えるフォルダの中では、Windows 製のプログラム（`git`、`python`、`eza` など）を起動できません。Windows の制限で、Git Bash でも同じです。Git Bash 製のプログラム（`ls` や `cat` など）と、同じ zsh で動くスクリプトは動きます。`ls` などを別のプログラムのエイリアスにしている場合は、`command ls` と書いてください。
  - 同じ場所で Git Bash 製の `bash`・`xargs`・`find -exec` などから、zsh や Windows 製のプログラムを起動することもできません。
  - 渡された長いパスを開けるかどうかは、プログラムによります（`git` は `core.longpaths=true` の設定が必要です）。
- **未対応モジュール**: 外部 C ライブラリに依存する一部のモジュール（`zsh/curses`、`zsh/db/gdbm`）は除外しています。

## ウイルス対策ソフトに止められたとき

win-zsh は、`fork()` のために自分のプロセスを複製し、`kill -INT` などのために相手のプロセスの中でスレッドを動かします。どちらもマルウェアが使う手口と似ており、`zsh.exe` にはコード署名も無いため、ウイルス対策ソフトや Windows のスマート アプリ コントロールに止められることがあります。リリースする zip は、作るときに Microsoft Defender で検査しています。

1. zip の SHA256 が、[Releases](https://github.com/WakaTaira/win-zsh/releases) に表示されている値と同じか確かめてください。違う場合は使わずに削除してください。

   ```powershell
   Get-FileHash .\win-zsh-5.9.3-windows.4-x64.zip -Algorithm SHA256
   ```

2. 同じなら、検出名とウイルス対策ソフトの名前を [Issues](https://github.com/WakaTaira/win-zsh/issues) で知らせてください。Defender の場合は、[Microsoft の窓口](https://www.microsoft.com/en-us/wdsi/filesubmission)へ誤検知として送ることもできます。
3. 除外を設定する場合は、`zsh.exe` 1 つだけを指定してください。フォルダやドライブ全体を除外すると、そこに置かれた別のファイルも検査されなくなります。

配布版を使わずに、ソースからビルドすることもできます。

## 配布物の作成

検査に合格したビルドから、リリースに添付する zip を作ります。版名は `<本家の版>-windows.<番号>`、タグはその先頭に `v` を付けたものです。

```powershell
pwsh scripts/package.ps1 -Version 5.9.3-windows.4
```

zip には、本家 `zsh` と PCRE2 のライセンス（`LICENSE-zsh`、`LICENSE-pcre2`）も入ります。作る前に `zsh.exe` で `zsh/pcre` を読み込めることを確かめ、読み込めなければ中止します。できた zip は Microsoft Defender で検査し、脅威が見つかれば削除して中止します。

## 詳しい文書

- [docs/recipes.md](docs/recipes.md): 常駐・並列実行・coproc・TCP サーバー・フォルダの監視・クリップボード・起動の高速化などの実用例
- [DESIGN.md](DESIGN.md): アーキテクチャ設計（`RtlCloneUserProcess` と Spawn Broker の仕組み、プロセス表、コンソール・擬似端末・FIFO の設計）、制約と代替手段、Linux との対応一覧
- [UPSTREAM.md](UPSTREAM.md): 本家 `zsh` の新しい版への追従手順、パッチ一覧、動作確認とテスト結果の記録、取得物の出所

## ライセンス

このリポジトリのコードは [MIT License](LICENSE) です。ただし、本家 `zsh` に由来する部分（`patches/` の内容と、ビルドした `zsh.exe`・付属関数）には、本家のライセンス（[LICENCE](https://github.com/zsh-users/zsh/blob/master/LICENCE)）が適用されます。

`zsh.exe` に組み込む [PCRE2](https://github.com/PCRE2Project/pcre2) には、[BSD ライセンス](https://github.com/PCRE2Project/pcre2/blob/main/LICENCE.md)が適用されます。

本家の付属関数のうち、GPL の補完関数（`_darcs`、`_osc`、`_qdbus`、`_zypper`）は配布版の zip に含めていません。自分でビルドした場合は含まれます。
