# win-zsh

[English](README.en.md)

本家 `zsh`（基準版 5.9.3）を、`cygwin1.dll`・`msys-2.0.dll`・WSL を介さず、Win32 API と Windows NT ネイティブ API（`ntdll.dll`）だけで Windows 上で動作させるネイティブ移植です。Windows Terminal などの ConPTY 端末上で動作します。

Windows 対応の本体は `win32/` の互換層（shim）にあり、本家ソースへの変更は `patches/` のパッチ列として分離・管理しています。

## 主な機能

- **シェル構文とプロセス制御**: `ntdll.dll!RtlCloneUserProcess` による Copy-on-Write `fork()` と外部プロセス起動用の Spawn Broker により、サブシェル `(...)`、コマンド置換 `$(...)`、プロセス置換 `<(...)` `>(...)`、シェル関数を含む多段パイプラインを本家 C コードのまま実行できます。
- **ジョブ制御とシグナル**: `&`、`fg`、`bg`、`jobs`、`kill`、`trap`、`Ctrl-C`、`Ctrl-\`、`Ctrl-Z`（ネイティブプログラムおよび zsh サブシェル。例外は[主な制約](#主な制約)を参照）、ウィンドウリサイズ時の `SIGWINCH` が動作します。
- **対話機能とプラグイン**: ZLE 行編集（UTF-8 / 絵文字などの補助面文字対応）、`RPROMPT`、`compinit` による補完、`zsh/zpty`、`zsh/regex`、`zsh/datetime`、`zsh/system`（`zsystem flock` を含む）などの内蔵モジュールが利用できます。`oh-my-zsh`、`zsh-autosuggestions`、`zsh-syntax-highlighting`、`zsh-async`、`pure` の動作を確認しています。
- **正規表現**: `[[ 文字列 =~ 式 ]]`（`zsh/regex`）は、Linux（glibc）と同じ規則で動きます。Linux では使えない `\d`・`\D`・`\n`・`\r`・`\t` も使えます。`[ぁ-ん]` のような日本語の範囲は、文字番号の順で判定します。
- **Perl 互換の正規表現**: `zsh/pcre`（`pcre_compile`・`pcre_match`、`setopt rematch_pcre` での `=~`）が、PCRE2 の静的な組み込みにより UTF-8 で使えます。
- **ログオンの監視と拡張属性**: `zsh/watch`（`WATCH`、`log`）は Windows にログオン中の利用者を、`zsh/attr`（`zgetattr` など）は NTFS の代替データストリームを扱います。
- **ネットワーク**: `zsh/net/tcp`（`ztcp`）、`zsh/net/socket`（`zsocket`）、`zsh/zftp` が、サブシェルやパイプの中も含めて動作します。
- **クリップボード・ファイル監視・小道具**: `/dev/clipboard`、`zfswatch`、`tee`・`timeout`・`flock` などを内蔵しています（[Windows 向けの追加機能](#windows-向けの追加機能)）。
- **Windows パスとスクリプト実行**: `C:/...`、`/c/...`、`C:\...`、`//server/share`、`/tmp`、`/dev/null`、`/dev/zero`、`/dev/urandom` 等を扱えます。`.exe` / `.com` / `.cmd` / `.bat` の拡張子解決に加え、`#!/bin/bash` や `#!/usr/bin/env -S ...` などのシバン付きスクリプト、シバンのない `.ps1` の実行に対応しています。

## インストール

ビルドせずに使う場合は、[Releases](https://github.com/WakaTaira/win-zsh/releases) の zip を任意のフォルダ（`zsh.exe` までのパスが 260 文字未満の場所）に展開し、`bin\zsh.exe` を起動します。端末に登録するときも、この `zsh.exe` を直接指定してください。

- 「長いパス」の設定（レジストリの `LongPathsEnabled`）が無効な Windows では、もっと短い場所に置いてください。付属の関数のファイルも、260 文字未満に収める必要があります。
- 複数の人が使う PC では、`C:\` の直下ではなく、自分のホームの下に展開してください。`C:\` の直下に作ったフォルダは、既定ではほかの利用者も書き換えられます。

### 最初の起動

設定ファイル（`.zshenv`・`.zprofile`・`.zshrc`・`.zlogin`）が 1 つも無いと、履歴・補完・キー操作を選ぶ案内が始まります。`q` で抜けられます。`0` を選ぶと空の `.zshrc` ができ、次からは出ません。

後からやり直すには、次のように実行します。前に案内で保存した部分だけが置き換わり、保存する前の内容は `.zshrc.zni` に残ります。

```zsh
autoload -Uz zsh-newuser-install
zsh-newuser-install -f
```

### `PATH` に加える

普段の起動だけなら要りません。`zsh script.zsh` のように名前で起動するときと、`#!/usr/bin/env zsh` で始まるスクリプトを実行するときは、`zsh.exe` のある `bin` フォルダを `PATH` に加えます。この README と[レシピ集](docs/recipes.md)の例も、`PATH` に加えてあることを前提にしています。

- zsh の中だけで使う場合は、`~/.zshrc` に次の行を加えます。フォルダは、展開した場所に合わせてください。

  ```zsh
  path=(C:/Tools/win-zsh/bin $path)
  ```

- PowerShell やタスクスケジューラからも使う場合は、Windows の設定の「環境変数を編集」で、ユーザー環境変数の `Path` に `bin` フォルダを加え、端末を開き直します。

### `ls` や `grep` などを使えるようにする

zsh には `ls`・`cat`・`mkdir`・`grep`・`sed` などのコマンドが含まれません。Linux では OS が用意しますが、Windows には無いため、そのままでは `command not found` になります。Git for Windows を入れてあれば、`~/.zshrc` に次の行を加えると使えます。1 行目は、`git` を入れた場所に合わせてください（scoop では、引用符を付けずに `gitbin=~/scoop/apps/git/current/usr/bin`）。

```zsh
gitbin='C:/Program Files/Git/usr/bin'
path+=($gitbin)
alias find=${(q)gitbin}/find sort=${(q)gitbin}/sort
```

- `find` と `sort` は、Windows にも同じ名前の別のコマンドがあり、`PATH` の末尾に加えただけではそちらが動きます。3 行目は、打ち込んだ `find` と `sort` だけを Git for Windows のものに切り替えます。スクリプトの中では効きません。
- `path=($gitbin $path)` と先頭に加えると、スクリプトの中でも切り替わります。ただし、`whoami` や `tar`、`ssh` など、ほかの同名のコマンドも置き換わります。
- [uutils-coreutils](https://github.com/uutils/coreutils) も使えます（`grep`・`sed`・`find` は含まれません）。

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
- `build/share/zsh/scripts/`・`build/share/zsh/help/`: 最初の起動で読む台本と、`run-help` の説明

最初のビルドでは、PCRE2 の公式リリースの書庫を `upstream/` へ取得し、SHA256 を確かめて組み込みます。60 秒以内に取得できないときは警告を出し、`zsh/pcre` だけを外してビルドを続けます。ネットワークに接続できない環境で組み込むには、警告に表示された書庫を `upstream/` に置いてください。最初から組み込まない場合は、次のように実行します。

```powershell
pwsh scripts/build.ps1 -DWINZSH_PCRE=OFF
```

`-D名前=値` の形の指定は CMake へ渡り、`build/` に残ります。組み込む設定に戻すには、`-DWINZSH_PCRE=ON` を付けてビルドします。

`git pull` で `patches/` が新しくなったときは、パッチを当て直してからビルドします。当て直していないときと、当て直したかどうかの記録が無いときは、ビルドの最初に警告が出ます。`upstream/zsh` を直接編集していた場合、その内容は消えます。

```powershell
python scripts/sync_upstream.py apply --force
pwsh scripts/build.ps1
```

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

設置先に稼働中の `zsh.exe` がある場合でも、`zsh.exe.old-<日時>` に退避してから新しいバイナリを配置するため、使用中のシェルを閉じずに更新できます（退避ファイルは次回以降の実行時に削除されます）。途中で失敗したときは、元の `zsh.exe` がそのまま残ります。`bin/zsh.exe` と `share/zsh/` の相対位置を保てば、任意のフォルダへ移動しても動作します。

### 起動

設置先の `zsh.exe` を直接実行するか、Windows Terminal のプロファイルにコマンドラインとして登録して起動します。

```powershell
& "$HOME\.local\opt\win-zsh\bin\zsh.exe"
```

Windows Terminal でタブを複製したときに同じフォルダを開くには、`.zshrc` に設定が要ります（[レシピ集](docs/recipes.md#windows-terminal)）。

起動時に `HOME` が未設定の場合は `USERPROFILE`（それも無ければ、Windows に登録されたプロファイルの場所）が使われます。`PATH` は Windows の `;` 区切りから zsh 内部の `:` 区切り（スラッシュ表記）へ自動変換され、このとき空の要素と、要素を囲む引用符や空白は除かれます。名前に `;` を含むフォルダは、引用符で囲んでも使えません。外部プログラムを起動する際は Windows 形式の `PATH` に戻して渡されます。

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
- 変更は 0.1 秒静かになるまでまとめて届きます（`-w 秒` で変更）。書き込みが続いているファイルは、途切れるまで待ちます（最長で `-w` の 10 倍）。ログのように開いたまま追記されるファイルの変更は、閉じられるまで届かないことがあります。`-u` の終了状態は、変更ありが 0、`-t` の時間切れが 1、監視の終了とエラーが 2 です。
- FD は `zselect` や `zle -F` でも待てます。監視をやめるときは `zfswatch -c $fd` を実行します。
- 実行するコマンドが監視対象へ書き込むと、繰り返し実行されます。出力先は `-i` で除いてください。

### 内蔵の小道具

`tee`・`stty`・`flock`・`mkfifo`・`pgrep`・`pkill`・`pidof`・`timeout`・`setsid` は、外部コマンドが無くても使えます。最初に使ったときに自動で読み込まれます。

- `tee >(cmd)` のようなプロセス置換への書き込みや、サブシェルからの `stty` も動作します。
- 外部のコマンドを使うには、`command tee` や `tee.exe` と書くか、`disable tee` を実行します。対応していない指定は、同名の外部コマンドへ渡します。
- `timeout 5 cmd` は GNU と同じ動作です。`cmd` が zsh や Git Bash のスクリプトなら、その中で動いている外部プログラムも一緒に止めます（[例外](DESIGN.md#5-制約と代替)があります）。`timeout /t 5` のような Windows の書き方は、Windows 付属の `timeout.exe` へ渡します。
- `setsid zsh script.zsh` で起動すると、端末を閉じても動き続けます。Linux と同じく、プロンプトからはすぐに戻り、スクリプトの中では終わるまで待ちます（`setsid -f` ならすぐに戻ります）。端末への出力は捨てられるため、残すには `> log 2>&1` を付けてください。止めるには、スクリプトの中で `print $$ > pid` として番号を残し、別の端末から `kill $(<pid)` を実行します。

### ファイルの表示（`< file`）

コマンドを書かずに `< file` と打つと、ファイルの中身を表示します。端末では `less`、それ以外では `cat` を使い、どちらも無ければ Windows の `more.com` を使います。

- 環境変数 `LESS` が無ければ `less -FR` で動き、1 画面に収まるファイルはすぐに表示して終わります。
- 別のコマンドを使うには、`READNULLCMD=bat` のように設定します。`more` という関数を作った場合は、その関数を使います。`less` や `cat` という関数を作っていても、使うのは外部コマンドです。関数を使うには、`READNULLCMD=cat` のように設定します。
- `more.com` は、日本語の多い行を表示しないことがあります。それでも使うには、`READNULLCMD=more.com` とします。

### 組み込みコマンドの説明（`run-help`）

`.zshrc` に次の 2 行を加えると、`run-help cd` のように打つか、コマンドの入力中に `Esc` `h` を押すと、説明を表示します。`man` は要りません。

```zsh
unalias run-help
autoload -Uz run-help
```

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
- **ファイルの権限**: `chmod +x` だけでの実行権付与、`chmod` による読み取り禁止や setuid / setgid / sticky ビットには対応していません。実行権が無いため、`#!` の無いテキストも、名前を指定すると台本として実行されます（`.txt` や `.csv` など、文書やデータの拡張子を持つものを除きます）。
- **シンボリックリンク**: 作るには、Windows の開発者モードか管理者権限が要ります。Git for Windows の `ln -s` は、既定ではリンクではなくコピーを作ります。リンクを作るには、`zmodload -F zsh/files b:zf_ln` の後に `zf_ln -s` を使ってください。
- **MSYS 製プログラムへの FD 3 以降の引き継ぎ**: Git for Windows の `sh` などには、FD 0〜2 だけが渡ります（ネイティブ製プログラムには 3 以降も渡ります）。
- **外部プログラムへの `kill`**: `kill -INT` では Python や Node.js などの後始末が動きます。`kill -TERM` で後始末ができるのは、Windows のシャットダウンの通知を受け取る Go などのプログラムと Git Bash 製だけで、ほかはその場で終わります。
- **資源制限**: `ulimit` は `-t`（CPU 時間）と `-v`・`-d`（メモリ）が有効です。`-c` も受け付けますが、Windows では core ファイルを作らないため効果はありません。`-f`・`-n`・`-u`・`-m`・`-l`・`-s` を有限の値に変えようとするとエラーになります。
- **`BG_NICE`**: 既定で無効です。Windows では、優先度を下げたジョブは CPU が埋まっている間まったく進まないためです。`setopt bgnice` で有効にできます。
- **`read` の行編集**: 上矢印や `F7` による、コンソール標準の履歴呼び出しは使えません。
- **使用中ディレクトリの操作**: カレントディレクトリとして使用中のフォルダは Windows がハンドルで保護するため、改名・削除できません。
- **MSYS 製プログラムへの `Ctrl-Z`**: MSYS ランタイムとの端末制御の競合を避けるため、MSYS 製プログラムを `Ctrl-Z` で一時停止することはできません（`Ctrl-C` による中断や、最初から `&` を付けたバックグラウンド実行は可能です）。
- **入力を待っているプログラムへの `Ctrl-Z`**: Python の `input()` や `findstr` のように 1 行の入力を待っているプログラムは、`Ctrl-Z` を押しても止まりません（`^Z` と表示されるだけです）。`Ctrl-\` も同じです。`Ctrl-C` では終わります。Windows では、行の先頭の `Ctrl-Z` と `Enter` が入力の終わりを表します。
- **背景で動かす Windows 製プログラムの入力**: `&` を付けて動かしたプログラムが端末から入力を読むと、プロンプトに打った文字を取ってしまいます。`python x.py </dev/null &` のように、`</dev/null` を付けてください。そのプログラムが zsh のスクリプトを呼ぶ場合（git のフック、npm、make など）も同じです。
- **Shift_JIS のバッチファイル**: zsh から動かす `.cmd` と `.bat` は、UTF-8 として読まれます。Shift_JIS（CP932）で保存したものは日本語が化け、別の名前のファイルやフォルダを扱うことがあります。UTF-8 で保存し直してください。保存し直せないときの動かし方は、DESIGN.md の 5 章にあります。`chcp` で変えた文字コードは、zsh を終えるまで残ります。ほかのプログラムの日本語が化けたら、`chcp.com 65001` で戻してください。
- **引数の長さ**: 外部プログラムに渡せる引数は、合わせて約 32000 文字までです。バッチファイルと `cmd.exe` では約 8000 文字です。ファイルの多いフォルダでの `ls *` などは `arg list too long` になります。`autoload -Uz zargs` の後に `zargs -- * -- ls` とすると、分けて実行します。バッチファイルには `zargs -s 5000 -- * -- ./a.cmd` のように長さも指定してください（空白を含む名前に付く引用符は、この長さに数えられないため、上限より小さくします）。
- **並び順と日付の形式**: `LANG` や `LC_ALL` に `ja_JP.UTF-8` などを設定しても、`*` や `${(o)...}` の並び順、曜日と月の名前、桁区切りは `C.UTF-8` と同じです。大文字が小文字より先に並びます。区別せずに並べるには `${(oi)...}` を使います。
- **プロセス置換 `<(...)`**: Git Bash 製の `head -c 3 <(cmd)` のように先頭の 3 バイトだけを読むと、エラーになります。`cmd | head -c 3` と書いてください。Git Bash の台本へ渡して中で `source` すると、空のファイルとみなされます。`bash s.sh =(cmd)` のように `=(...)` を使ってください。
- **複数のプロセスでの `read`**: 1 つのファイルやパイプを、複数のプロセスが同時に `read` で読んで分け合うと、行が混ざったり、抜けたり、重複したりします。`zmodload zsh/system` を実行してから、`zsystem flock` で 1 つずつ読むようにしてください。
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

win-zsh は、`fork()` のために自分のプロセスを複製し、`kill -INT` などのために相手のプロセスの中でスレッドを動かします。どちらもマルウェアが使う手口と似ており、`zsh.exe` にはコード署名も無いため、ウイルス対策ソフトや Windows のスマート アプリ コントロールに止められることがあります。リリースする zip は、作るときに Microsoft Defender で検査しています。zsh から起動したプログラムが止められたときは、`permission denied` と表示します。

1. zip の SHA256 が、[Releases](https://github.com/WakaTaira/win-zsh/releases) に表示されている値と同じか確かめてください。違う場合は使わずに削除してください。

   ```powershell
   Get-FileHash .\win-zsh-5.9.3-windows.6-x64.zip -Algorithm SHA256
   ```

2. 同じなら、検出名とウイルス対策ソフトの名前を [Issues](https://github.com/WakaTaira/win-zsh/issues) で知らせてください。Defender の場合は、[Microsoft の窓口](https://www.microsoft.com/en-us/wdsi/filesubmission)へ誤検知として送ることもできます。
3. 除外を設定する場合は、`zsh.exe` 1 つだけを指定してください。フォルダやドライブ全体を除外すると、そこに置かれた別のファイルも検査されなくなります。

配布版を使わずに、ソースからビルドすることもできます。

## 配布物の作成

検査に合格したビルドから、リリースに添付する zip を作ります。版名は `<本家の版>-windows.<番号>`、タグはその先頭に `v` を付けたものです。

```powershell
pwsh scripts/package.ps1 -Version 5.9.3-windows.6
```

zip には、本家 `zsh`・PCRE2・Unicode のデータのライセンス（`LICENSE-zsh`、`LICENSE-pcre2`、`LICENSE-unicode`）も入ります。作る前に `zsh.exe` で `zsh/pcre` を読み込めることを確かめ、読み込めなければ中止します。できた zip は Microsoft Defender で検査し、脅威が見つかれば削除して中止します。

## 詳しい文書

- [docs/recipes.md](docs/recipes.md): 常駐・並列実行・coproc・TCP サーバー・フォルダの監視・クリップボード・起動の高速化などの実用例
- [DESIGN.md](DESIGN.md): アーキテクチャ設計（`RtlCloneUserProcess` と Spawn Broker の仕組み、プロセス表、コンソール・擬似端末・FIFO の設計）、制約と代替手段、Linux との対応一覧
- [UPSTREAM.md](UPSTREAM.md): 本家 `zsh` の新しい版への追従手順、パッチ一覧、動作確認とテスト結果の記録、取得物の出所

## ライセンス

このリポジトリのコードは [MIT License](LICENSE) です。ただし、本家 `zsh` に由来する部分（`patches/` の内容と、ビルドした `zsh.exe`・付属関数）には、本家のライセンス（[LICENCE](https://github.com/zsh-users/zsh/blob/master/LICENCE)）が適用されます。

`zsh.exe` に組み込む [PCRE2](https://github.com/PCRE2Project/pcre2) には、[BSD ライセンス](https://github.com/PCRE2Project/pcre2/blob/main/LICENCE.md)が適用されます。文字の幅と種類の表は Unicode のデータから作っており、[Unicode のライセンス](win32/src/LICENSE-unicode)が適用されます。

本家の付属関数のうち、GPL の補完関数（`_darcs`、`_osc`、`_qdbus`、`_zypper`）は配布版の zip に含めていません。自分でビルドした場合は含まれます。
