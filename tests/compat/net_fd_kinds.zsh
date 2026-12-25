# ソケットを標準入出力にしたときの種別・SIGPIPE・標準入力としての継承
export WINZSH_LISTEN_ADDRESS=127.0.0.1
zmodload zsh/net/tcp zsh/zselect
for i in {1..50}; do port=$((20000 + RANDOM % 9000)); ztcp -l $port 2>/dev/null && break; done
l=$REPLY
pair() { ztcp 127.0.0.1 $port; a=$REPLY; ztcp -a $l; b=$REPLY }
pair
zsh -fc '[[ -S /dev/fd/0 ]]; print S$?; [[ -p /dev/fd/0 ]]; print p$?; read -t 5 x; print "got $x"' <&$b &
zselect -t 50; print -u $a hey; wait $!
ztcp -c $a; ztcp -c $b
# 相手が閉じた後の print は SIGPIPE で終わる
pair; ztcp -c $b
( for i in {1..200}; do print hi; zselect -t 1; done; print -u2 survived ) >&$a; print "sigpipe $?"
( trap '' PIPE; for i in {1..50}; do print hi 2>/dev/null || break; zselect -t 1; done; print -u2 "ignored $(( i < 50 ))" ) >&$a
ztcp -c $a
# 送信が詰まっている print を TERM で止める
pair; big=${(l:20000000::q:)}
( print -r -- $big ) >&$a & p=$!
zselect -t 50; kill $p; wait $p; print "blocked $?"
ztcp '' $port 2>/dev/null; print "empty $?"
