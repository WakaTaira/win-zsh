# レシピ集

win-zsh で実際に使える例を集めました。どの例も `tests/test_recipes.py` がこの文書から取り出して動かし、結果を確かめています。

- [使う前に](#使う前に)
- [常駐](#常駐)
- [並列実行](#並列実行)
- [coproc](#coproc)
- [TCP サーバー](#tcp-サーバー)
- [フォルダの監視](#フォルダの監視)
- [クリップボード](#クリップボード)
- [定期実行と排他](#定期実行と排他)
- [Windows Terminal](#windows-terminal)
- [起動を速くする](#起動を速くする)
- [プラグインマネージャー](#プラグインマネージャー)
- [starship と zoxide を使う](#starship-と-zoxide-を使う)
- [困ったときの調べ方](#困ったときの調べ方)

## 使う前に

- 例の中の `zsh` という名前と、`#!/usr/bin/env zsh` は、`PATH` から `zsh.exe` を探します。`zsh.exe` のある `bin` フォルダを `PATH` に加えてください（[README](../README.md#path-に加える)）。
- 例の中の `cat`・`grep`・`mkdir`・`mv`・`rm`・`wc` は外部のコマンドで、zsh には含まれません。Git for Windows の `usr\bin` フォルダなどを `PATH` に加えてください（[README](../README.md#ls-や-grep-などを使えるようにする)）。
- `sort` と `find` は、Windows にも同じ名前の別のコマンドがあります。`usr\bin` を `PATH` の末尾に加えた場合は、そちらが動きます。スクリプトの中で Git for Windows のものを使うには、`C:\Windows\System32` より前に置いてください。どれが動くかは `whence -p sort` で分かります。
- `#!/usr/bin/env zsh` で始まる例はファイルに保存して実行し、それ以外は `.zshrc` や自分のスクリプトに写して使います。

## 常駐

### 一式そろった常駐スクリプト

起動・停止・設定の再読み込み・ログの切り替えができます。`work` の中身を書き換えて使ってください。

<!-- test: daemon -->
```zsh
#!/usr/bin/env zsh
# 使い方: mydaemon.zsh start | stop | reload | rotate | status
zmodload zsh/system zsh/zselect zsh/datetime
dir=${${MYDAEMON_DIR:-$HOME/.mydaemon}:A}
mkdir -p $dir || exit 1

log() { print -r -- "$(strftime '%F %T' $EPOCHSECONDS) $*" }
load_config() { interval=60; [[ -f $dir/config ]] && . $dir/config; log "設定を読んだ: interval=$interval" }
work() { log "仕事をした" }

run() {
  cd $dir || return 1    # 起動したときのフォルダを使い続けると、そのフォルダを消せなくなる
  # 二重起動を防ぐ。ロックはプロセスが終わると自動で外れるため、強制終了されても残らない
  : >> $dir/lock
  zsystem flock -t 1 $dir/lock 2>/dev/null || { log "既に動いている"; return 1 }
  print $sysparams[pid] > $dir/pid    # ( ... ) の中の $$ は、起動した側の番号になる
  trap 'rm -f $dir/pid; log "終了した"' EXIT
  trap 'exit 0' TERM INT
  trap 'load_config' HUP
  trap 'exec >> $dir/log 2>&1; log "ログを開き直した"' USR1
  load_config
  while true; do
    work
    last=$EPOCHSECONDS
    while (( EPOCHSECONDS < last + interval )); do zselect -t 100; done    # 1 秒 (1/100 秒単位) ずつ待つ
  done
}

# 動いているかは、ロックの有無で確かめる (2 は、ほかのプロセスが持っていることを表す)。
# PID ファイルは強制終了や電源断で残り、同じ番号を別のプログラムが使っていることがある
running() { ( : >> $dir/lock; zsystem flock -t 0.1 $dir/lock 2>/dev/null ); (( $? == 2 )) }
need_running() { running || { print -u2 "止まっている"; exit 1 } }
send() { kill -$1 $(<$dir/pid) }

case $1 in
  start)  running && { print -u2 "既に動いている"; exit 1 }
          ( run ) >> $dir/log 2>&1 < /dev/null &! ;;
  run)    run ;;
  stop)   need_running; send TERM ;;
  reload) need_running; send HUP ;;
  rotate) need_running; mv $dir/log $dir/log.1 && send USR1 ;;
  status) need_running; print "動いている" ;;
  *)      print -u2 "使い方: $0 start | stop | reload | rotate | status"; exit 2 ;;
esac
```

- 端末を閉じても動き続けるのは、サブシェルを `( ... ) &!` で切り離しているためです。**`zsh スクリプト &!` のように別の zsh や外部プログラムを直接切り離した場合は、端末と一緒に終わります。** 代わりに `setsid zsh スクリプト` で起動すると、動き続けます。
- 端末を閉じた後は、外部プログラムの起動を受け持つ補助プロセスを起動し直せません。これが強制終了されると、以後の外部コマンドは失敗します（[DESIGN.md](../DESIGN.md) の 3.1）。長く動かす場合は、`setsid ./mydaemon.zsh run` で起動するか、後で述べるタスク スケジューラを使ってください。どちらも、補助プロセスを起動し直せます。画面への出力は捨てられるため、`run` の `cd` の後に `exec >> $dir/log 2>&1` を加えてください。
- `work` の作業フォルダは、起動した場所ではなく `~/.mydaemon` です。
- 1 秒ずつ待つのは、`stop` と `reload` を 1 秒以内に効かせるためです。まとめて `sleep 60` とすると、`sleep` が終わるまで `trap` が動きません。`work` の中の外部コマンドも、終わるまで待ちます。
- ログオン時に自動で始めるには、タスク スケジューラから `zsh.exe --headless C:\path\to\mydaemon.zsh run` を実行します。Windows 11 24H2 以降では、ウィンドウは出ません（それより前の Windows では表示されます）。

### 落ちたら起動し直す

<!-- test: supervise -->
```zsh
zmodload zsh/zselect
# 使い方: supervise コマンド [引数...]   正常終了 (0) するまで、間隔を延ばしながら起動し直す
supervise() {
  local delay=1 started code
  while true; do
    started=$SECONDS
    "$@" && return 0
    code=$?
    (( SECONDS - started > 60 )) && delay=1    # しばらく動いていたなら、間隔を元に戻す
    print -u2 "終了コード $code。$delay 秒後に起動し直す"
    zselect -t $(( delay * 100 ))    # 1/100 秒単位で待つ
    (( delay = delay < 60 ? delay * 2 : 60 ))
  done
}
```

### 出力のすべてに時刻を付ける

スクリプトの先頭に書くと、以後の出力（外部コマンドの分も）が時刻付きでファイルへ残ります。

<!-- test: timestamp -->
```zsh
zmodload zsh/datetime
exec > >(while IFS= read -r line || [[ -n $line ]]; do print -r -- "$(strftime '%T' $EPOCHSECONDS) ${line%$'\r'}"; done >> app.log) 2>&1
```

## 並列実行

### 同時に動かす数を決めて、全ファイルを処理する

<!-- test: parallel_zargs -->
```zsh
autoload -Uz zargs
convert() { print -r -- "$1: $(wc -c < $1)" > $1.size }
zargs -P 4 -n 1 -- *.txt -- convert
```

### 失敗したものを後で調べる

<!-- test: parallel_status -->
```zsh
typeset -A jobs_of
for file in *.txt; do
  grep -q OK $file &
  jobs_of[$!]=$file
done
for pid file in ${(kv)jobs_of}; do
  wait $pid || print -r -- "失敗 ($?): $file"
done
```

## coproc

### 起動の重いプログラムを 1 つだけ動かし、何度も問い合わせる

Python などは、毎回起動するより速くなります。Windows のプログラムは行末に `\r` を付けるため、取り除きます。

<!-- test: coproc -->
```zsh
coproc python -u -c '
import sys
for line in sys.stdin:
    print(line.strip().upper())
'
exec {to}>&p {from}<&p    # 名前付きの FD に移すと、別の coproc も使える

# 相手が終わっていれば失敗する。スクリプトの中では SIGPIPE で全体が終わるため、続けるなら先に trap '' PIPE とする
ask() { print -r -u $to -- $1 && IFS= read -r -u $from REPLY && REPLY=${REPLY%$'\r'} }

ask hello; print -r -- $REPLY
ask world; print -r -- $REPLY
```

### 2 つの処理の間で、完了を知らせ合う

<!-- test: coproc_queue -->
```zsh
coproc { while read -r job; do print -r -- "$job: $(( job * job ))"; done }
for n in 1 2 3; do print -p $n; done
for n in 1 2 3; do read -r -p answer; print -r -- $answer; done
kill $!    # シェルの関数やループで作った coproc は、自分からは終わらない
```

## TCP サーバー

### 小さな HTTP サーバー

接続ごとにサブシェルで応答するため、同時に来ても待たせません。この例は、同じ機械からの接続だけを受け付けます。ほかの機械からも接続させるときは、`WINZSH_LISTEN_ADDRESS=0.0.0.0` を指定して起動してください。

<!-- test: http_server -->
```zsh
#!/usr/bin/env zsh
# 使い方: serve.zsh ポート番号
zmodload zsh/net/tcp
export WINZSH_LISTEN_ADDRESS=${WINZSH_LISTEN_ADDRESS:-127.0.0.1}

# Content-Length は文字数ではなくバイト数で数える
count_bytes() { setopt localoptions nomultibyte; REPLY=${#1} }

answer() {
  local fd=$1 method target rest header body
  read -t 10 -r -u $fd method target rest || return    # 何も送ってこない相手は、10 秒であきらめる
  while read -t 10 -r -u $fd header && [[ $header != $'\r' ]]; do :; done    # 残りのヘッダーを読み捨てる
  body="$method $target を受け取りました"$'\n'
  count_bytes $body
  print -rn -u $fd -- "HTTP/1.0 200 OK"$'\r\n'"Content-Type: text/plain; charset=utf-8"$'\r\n'"Content-Length: $REPLY"$'\r\n\r\n'"$body"
}

ztcp -l $1 || exit 1
listener=$REPLY
while ztcp -a $listener; do
  client=$REPLY
  answer $client &!
  ztcp -c $client
done
```

### 接続する側

<!-- test: tcp_client -->
```zsh
zmodload zsh/net/tcp
get() {    # 使い方: get ホスト ポート パス
  ztcp $1 $2 || return
  local fd=$REPLY line
  print -rn -u $fd -- "GET $3 HTTP/1.0"$'\r\n'"Host: $1"$'\r\n\r\n'
  while IFS= read -r -u $fd line || [[ -n $line ]]; do print -r -- ${line%$'\r'}; done
  ztcp -c $fd
}
```

## フォルダの監視

### 保存するたびに実行する

<!-- test: watch_run -->
```zsh
zmodload zsh/win/watch
zfswatch -r -p '*.(c|h)' -i '(.git|build)' -x 'make' src
```

### 置かれたファイルを順に処理する

<!-- test: watch_inbox -->
```zsh
#!/usr/bin/env zsh
zmodload zsh/win/watch zsh/datetime
mkdir -p inbox done || exit 1

process_file() { print -r -- "処理: ${1:t} ($(wc -l < $1) 行)" }    # ここを書き換える。失敗したら 0 以外を返す

process_all() {
  local file
  for file in inbox/*.csv(N.); do
    # 失敗したものは inbox に残る。時刻を付けるのは、同じ名前で届いた前の分を上書きしないためである
    process_file $file && mv $file done/$EPOCHREALTIME-${file:t}
  done
}

zfswatch -p '*.csv' -v fd inbox || exit 1
process_all    # 監視を始める前からあった分
while zfswatch -u $fd; do process_all; done
```

- 変更の内容（`$reply`）は使わず、届くたびにフォルダ全体を調べます。変更が多すぎて個別に伝えられなかったとき（`overflow`）にも、取りこぼしません。
- 失敗して残ったファイルは、次に何かが届いたときにもう一度処理します。
- 変更は、ファイルへの書き込みが 0.1 秒途切れてから届きます。書き込みの間隔が長く空く相手には、`-w 2` などで、空く時間より長くしてください。ただし、`-w` の 10 倍の時間が過ぎると、書き込みの途中でも届きます。確実なのは、相手が別の名前（`data.tmp` など）で書き終えてから `.csv` に改名することです。

## クリップボード

### テキストを加工して戻す

読み取りか加工に失敗したときは書き戻さないため、元の内容が残ります。

<!-- test: clipboard_text -->
```zsh
# 並べ替えて、重複と空行を除く (外部のコマンドは使わない)
sort_clipboard() { local text; text=$(</dev/clipboard) && print -rl -- ${(fou)text} > /dev/clipboard }

# 使い方: edit_clipboard sed 's/古い/新しい/g'
edit_clipboard() { local text; text=$("$@" < /dev/clipboard) && print -r -- "$text" > /dev/clipboard }
```

### 画像を保存する、コピーする

スクリーンショットを撮った後（`Win`+`Shift`+`S`）に使います。`tee` は内蔵のものが動きます。

<!-- test: clipboard_image -->
```zsh
zmodload zsh/datetime
save_shot() {
  local file=${1:-shot-$(strftime %Y%m%d-%H%M%S).png}
  # 画像が無ければ tee は実行されず、同じ名前のファイルがあっても元のまま残る
  tee $file 2>/dev/null < /dev/clipboard/png > /dev/null || { print -u2 "画像を保存できない"; return 1 }
  print -r -- $file
}
copy_image() { tee /dev/clipboard/png < $1 > /dev/null }
```

### ファイルをコピーした状態にする

エクスプローラーやメールに、そのまま貼り付けられます。

<!-- test: clipboard_files -->
```zsh
print -rl -- $PWD/*.pdf > /dev/clipboard/files
```

### 今ある形式で処理を分ける

無い形式を読もうとすると失敗するため、画像、ファイル、テキストの順に試します。

<!-- test: clipboard_formats -->
```zsh
paste_any() {
  if tee pasted.png 2>/dev/null < /dev/clipboard/png > /dev/null; then print "画像を pasted.png に保存した"
  else cat 2>/dev/null < /dev/clipboard/files || cat < /dev/clipboard
  fi
}
```

## 定期実行と排他

### 前回の実行が終わっていなければ、何もしない

タスク スケジューラから短い間隔で呼ぶときに使います。実行する `job.zsh` は、このスクリプトと同じフォルダに置きます。

<!-- test: cron_lock -->
```zsh
#!/usr/bin/env zsh
zmodload zsh/system
: >> /tmp/myjob.lock
zsystem flock -t 0.1 /tmp/myjob.lock 2>/dev/null
case $? in
  0) ;;
  2) exit 0 ;;    # 前回の実行がロックを持っている
  *) print -u2 "ロックを取れない"; exit 1 ;;
esac
# 10 分を超えたら打ち切る。job.zsh が起動したプログラムも止まる。応じなければ 10 秒後に強制終了する
timeout -k 10 600 zsh ${0:A:h}/job.zsh
```

### 書きかけのファイルを見せない

コマンドの出力を別の名前のファイルに書き、成功してから置き換えます。読む側が途中までの内容を読むことはなく、コマンドが失敗したときは元のファイルが残ります。

<!-- test: atomic_write -->
```zsh
zmodload zsh/system
# 使い方: write_atomically 出力先 コマンド [引数...]
write_atomically() {
  local new=$1.new.$sysparams[pid]
  "${@:2}" > $new && mv -f $new $1 || { rm -f $new; return 1 }
}
```

## Windows Terminal

### 同じフォルダでタブや画面を開き、コマンドの成否に印を付ける

Windows Terminal は、シェルが今いるフォルダを自分では調べません。そのため、タブを複製したり画面を分割したりすると、いつも最初のフォルダで開きます。次の行を `.zshrc` に加えると、プロンプトを出すたびに、今のフォルダとコマンドの終了コードを知らせます。

<!-- test: windows_terminal -->
```zsh
if [[ -n $WT_SESSION && $TERM_PROGRAM != vscode ]]; then
  autoload -Uz add-zsh-hook
  wt_command_start() { wt_ran=1; printf '\e]133;C\e\\' }
  wt_prompt_start() {
    local code=$?
    [[ -n $wt_ran ]] && printf '\e]133;D;%s\e\\' $code    # 何も実行していなければ、印を付けない
    wt_ran=
    printf '\e]9;9;"%s"\e\\\e]133;A\e\\' ${PWD//\//\\}
  }
  add-zsh-hook preexec wt_command_start
  add-zsh-hook precmd wt_prompt_start
fi
```

- 同じフォルダで開くには、タブの複製（`Ctrl`+`Shift`+`D`）か、画面の分割（`Alt`+`Shift`+`D`）を使います。普通の「新しいタブ」は、これまでどおり設定したフォルダで開きます。
- 印は、Windows Terminal の設定（`settings.json`）で、プロファイルに `"showMarksOnScrollbar": true` を加えると、スクロールバーに出ます。失敗したコマンドは色が変わります。
- 前のプロンプトへ飛ぶには、`scrollToMark` という操作にキーを割り当てます。書き方は [Microsoft の説明](https://learn.microsoft.com/windows/terminal/tutorials/shell-integration)にあります。印とこの操作は、Windows Terminal 1.21 以降で使えます。
- プロンプトのテーマが自分で印を出す場合は、`133` を含む出力を外してください。powerlevel10k では、`POWERLEVEL9K_TERM_SHELL_INTEGRATION` を `true` にした場合が当たります。

## 起動を速くする

端末を開いてからプロンプトが出るまでの時間は、ほとんどが `.zshrc` の中身で決まります。Windows で特に遅いのは次の 2 つです。

- **外部コマンドの起動**: Git for Windows の `who` や `stty` は、1 回で 0.1 秒以上かかることがあります。
- **初めて開くファイル**: ウイルス対策ソフトが検査するため、小さなファイルでも 1 個あたり数ミリ秒かかります。検査の記録は定義の更新で消えるので、しばらく使わなかった後の起動が遅くなります。

### 起動中に動く外部コマンドを探す

普段使う端末の中で実行し、プロンプトが出たら `exit` と入力してください。最後に何も表示されなければ、起動中に外部コマンドは動いていません。

<!-- test: startup_trace -->
```zsh
rm -f startup.log    # 記録は追記されるため、前回の分を消す
WINZSH_TRACE=startup.log zsh -i
grep ' exec ' startup.log
```

### ツールの初期化コードを保存しておく

`fzf --zsh` や `zoxide init zsh` の出力を保存し、ツールか `.zshrc` が新しくなったときだけ作り直します。scoop で入れたツールは、`shims` フォルダにある `.shim` ファイルの日時で更新を見分けます。zip を展開して更新したときなど、日時が古いままの場合は見分けられないため、`~/.cache/zsh` の中のファイルを消してください。

<!-- test: cached_init -->
```zsh
# 使い方: source_cached 名前 コマンド [引数...]
source_cached() {
  local file=$HOME/.cache/zsh/$1.zsh exe=${commands[$2]}
  [[ -n $exe ]] || return
  if [[ ! -s $file || $exe -nt $file || ${exe:r}.shim -nt $file || $HOME/.zshrc -nt $file ]]; then
    mkdir -p ${file:h} && "${@:2}" >| $file
  fi
  source $file
}
# 例: source_cached fzf fzf --zsh
```

### powerlevel10k を使う場合

powerlevel10k には、設定を読み終える前にプロンプトを出す機能（instant prompt）があります。ただし、`C:/` で始まるフォルダでは動きません。また、SSH で接続しているかを調べるために `who` を、端末の設定のために `stty` を起動します。さらに、Git の状態を調べる付属のプログラム（gitstatus）を始められず、端末を開くたびに `gitstatus failed to initialize` と表示します。次の 3 つを `.zshrc` に加えると、いずれも解消します。v1.20.0 で確かめました。

1 つ目は、`p10k-instant-prompt-*.zsh` を読み込む行より前に置きます。

<!-- test: p10k_ssh -->
```zsh
# SSH で接続していないことを伝え、who を起動させない
if [[ -z $SSH_CLIENT$SSH_TTY$SSH_CONNECTION ]]; then
  export P9K_SSH=0 _P9K_SSH_TTY=$TTY
fi
```

2 つ目は、`powerlevel10k.zsh-theme` を読み込む行より後に置きます。

<!-- test: p10k_instant_prompt -->
```zsh
() {
  emulate -L zsh -o no_aliases    # 利用者の別名が、書き換えた関数に入り込まないようにする
  local text=$functions[_p9k_dump_instant_prompt]
  # C:/ で始まるフォルダでも、先にプロンプトを出す
  local from='$pwd == /*' to='$pwd == (/|[A-Za-z]:/)*'
  text=${text/"$from"/"$to"}
  # 外部の stty は Windows の端末の設定を変えられないため、起動しない
  functions[_p9k_dump_instant_prompt]=${text/command stty -icanon/true}
}
```

3 つ目は、`~/.p10k.zsh` を読み込む行より後に置きます。`~/.p10k.zsh` は、先頭で `POWERLEVEL9K_` で始まる変数をすべて消すため、前に置くと効きません。

<!-- test: p10k_gitstatus -->
```zsh
# gitstatus を使わず、zsh に付属する vcs_info で Git の状態を表示する
typeset -g POWERLEVEL9K_DISABLE_GITSTATUS=true
```

ブランチ名と変更の印は、gitstatus が無くても表示されます。ただし、大きなリポジトリではプロンプトが遅くなることがあります。

保存済みの古いプロンプトを消してから、端末を 2 回開き直してください。2 回目から効きます。`%TEMP%` に `gitstatus.` で始まり `.fifo` か `.fifo.lnk` で終わるファイルが残っていれば、消してかまいません。

```
rm -r ~/.cache/p10k-*
```

## プラグインマネージャー

### zinit を使う場合

zinit は、`/` で始まらないパスを相対パスとみなします。そのため、標準の手順で入れると、起動のたびに `cp: cannot stat` と表示し、zinit 自身の補完と man も入りません。`zinit.zsh` を読み込む行より前に、次の行を置くと直ります。`ZINIT_HOME` は、標準の手順で `.zshrc` に書く、zinit のフォルダです。

<!-- test: zinit_bin_dir -->
```zsh
# C:/... の形のパスを、/c/... の形で zinit に渡す
typeset -A ZINIT
[[ $ZINIT_HOME == [A-Za-z]:/* ]] && ZINIT[BIN_DIR]=/${ZINIT_HOME[1]:l}${ZINIT_HOME#?:}
```

## starship と zoxide を使う

どちらも、Windows の zsh には MSYS2 の `cygpath` コマンドがあるとみなします。`PATH` に無いと、starship ではプロンプトが空になり、zoxide は移動先を覚えません。次のように書くと、`cygpath` が無くても動きます。

<!-- test: tools_without_cygpath -->
```zsh
# 隣り合う引用符 ('') はつながって消え、パスの \ が失われるため、" に替える
() { local init="$(starship init zsh)"; eval "${init//\'\'/\"}" }
eval "$(zoxide init zsh)"
(( $+commands[cygpath] )) || __zoxide_pwd() { print -r -- $PWD }
```

Git for Windows の `usr\bin` フォルダを `PATH` に加えている場合は、`cygpath` も入っているため、公式の手順のままで動きます。

## 困ったときの調べ方

環境変数 `WINZSH_TRACE` にファイル名を指定すると、fork・exec・シグナルなどの呼び出しが残ります（[README](../README.md#追跡ログwinzsh_trace)）。

<!-- test: trace -->
```zsh
WINZSH_TRACE=trace.log zsh ./job.zsh
grep -E ' (exec|exec-failed|exit) ' trace.log    # 何を起動し、どう終わったか
```
