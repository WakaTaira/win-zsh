# 接続ごとに子へ処理させるサーバーと、サブシェルやパイプの中での送受信
export WINZSH_LISTEN_ADDRESS=127.0.0.1
zmodload zsh/net/tcp zsh/system
for i in {1..50}; do port=$((20000 + RANDOM % 9000)); ztcp -l $port 2>/dev/null && break; done
l=$REPLY
serve() {
  local line
  while read -ru $1 line; do
    [[ $line == quit ]] && break
    print -u $1 "$(print -r -- "<$line>")"
  done
}
( trap 'exit 0' TERM
  while ztcp -a $l; do fd=$REPLY; ( serve $fd ) & ztcp -c $fd; done ) &
server=$!
ztcp -c $l
client() {
  ztcp 127.0.0.1 $port || return
  local fd=$REPLY x i
  for i in 1 2 3; do print -u $fd "$1-$i"; read -ru $fd x; print -r -- $x; done
  print -u $fd quit; read -ru $fd x; print "$1 end $?"; ztcp -c $fd
}
client main
( client subshell )
client piped | cat
print -r -- "$(client captured)"
for i in {1..12}; do client c$i > out$i & pids+=($!); done
wait $pids
cat out{1..12} | grep -c end
cat out7
# 大きなデータを、相手がゆっくり読む
ztcp 127.0.0.1 $port; fd=$REPLY
( print -r -u $fd ${(l:300000::x:)} ) & sleep 0.2
n=0; while (( n < 300003 )) && sysread -i $fd d; do (( n += $#d )); done; print total $n
wait $!; ztcp -c $fd
kill $server; wait $server; print server $?
