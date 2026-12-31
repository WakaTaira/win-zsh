# flock: util-linux と同じ使い方と終了コード
q() { "$@" 2>/dev/null; print "rc=$?" }
q flock f echo hello
q flock f nosuchcommand
q flock f sh -c 'exit 7'
q flock f -c 'print -r -- "shell *"; exit 3'
q flock f -c 'a' b
q flock
q flock x
q flock 77
q flock -z f true
q flock -w x f true
q flock -E 300 f true
q flock nodir/f true
q flock --nonblock --exclusive f echo long
q flock f echo "a b" "it's" '$HOME' ''

# 同じファイルを別に開いたものとは競合し、開き直して閉じても解除されない
exec 9>lock 8>lock
q flock 9
q flock -n 9
q flock -n 8
q flock -n lock true
q flock -n -E 42 lock true
q flock -w 0.1 -E 43 lock true
print keep >lock; cat <lock; read -r x <lock
q flock -n lock true
exec 7>&9; exec 9>&-
q flock -n lock true
exec 7>&-
q flock -n lock echo free

# 共有ロック
exec 9<lock 8>&-
q flock -s 9
q flock -s -n lock echo shared
q flock -x -n lock true
q flock -u 9
q flock -n lock echo free

# サブシェルの間の排他と、待ってからの取得
( flock 9; print first; sleep 0.4; print second ) 9>lock &
sleep 0.15
( flock 9; print third ) 9>lock
wait
( flock -n 9 && sleep 5 ) 9>lock & pid=$!
sleep 0.15
q flock -n lock true
kill $pid; wait $pid 2>/dev/null
q flock -w 10 lock echo released

# 数え上げの競合
print 0 >n
for i in {1..8}; do
  ( for j in 1 2 3; do flock lock /bin/sh -c 'n=$(<n); echo $((n + 1)) >n'; done ) &
done
wait; cat n
flock lock cat <<<stdin | tr a-z A-Z

# ファイルができるのを待つ。できなければ、そのことを出力する
arrive() { repeat 1000; do [[ -e $1 ]] && return; sleep 0.02; done; print "$1 did not appear" }

# 中のコマンドが動いている間は、flock が timeout や kill で止められても、ロックが空かない
timeout 30 flock f /bin/sh -c 'trap ": >cleaning; until test -e go; do sleep 0.05; done; exit" TERM; : >ready; while :; do sleep 0.05; done' &
arrive ready; kill $!; arrive cleaning
q flock -n f true
: >go; wait
q flock -w 10 f echo cleaned
# flock だけを終わらせても、コマンドは残ってロックを持ち続ける。待っている flock を終わらせれば、コマンドは始まらない
flock f /bin/sh -c ': >started; until test -e go2; do sleep 0.05; done' & holder=$!
arrive started
flock f echo never & sleep 0.3; kill $!; wait $!; print "waiter $?"
kill $holder; wait $holder; print "holder $?"
q flock -n f true
: >go2
q flock -w 10 f echo released
flock -F f sleep 30 & sleep 0.3; kill $!; wait $!; print "killed $?"
q flock -n f echo free
q flock f timeout 0.3 sleep 20
q flock f timeout 20 /bin/sh -c 'flock -n f true; exit $((40 + $?))'
q flock f /bin/sh -c 'kill -9 $$'
