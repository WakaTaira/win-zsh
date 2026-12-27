# setsid: 待っている間の、timeout・パイプ・資源制限・ロックの扱い
# 時間切れの timeout は、待っている setsid のコマンドも止める
for t in 'timeout 0.6' 'timeout -s KILL 0.6' 'timeout -k 0.2 0.6' 'timeout --foreground 0.6'; do
  : > ticks; ${=t} setsid sh -c 'while :; do echo t >> ticks; sleep 0.1; done' 2>/dev/null; print "timeout $?"
  sleep 0.3; a=$(wc -l < ticks); sleep 0.5; b=$(wc -l < ticks); (( a > 0 && a == b )) && print stopped
done

# コマンドが閉じた出力と入力は、待っている間も相手に伝わる
SECONDS=0; setsid zsh -fc 'print x; exec >&-; sleep 3' | { cat; (( SECONDS < 2 )) && print eof }
SECONDS=0; { while print x 2>/dev/null; do :; done; (( SECONDS < 2 )) && print -u2 epipe } | setsid zsh -fc 'exec <&-; sleep 3'

# 資源制限
(ulimit -t 100; setsid zsh -fc 'ulimit -t; ulimit -Ht; ulimit -t 200; ulimit -t')
(ulimit -St 100; setsid zsh -fc 'ulimit -St; ulimit -Ht; ulimit -t 200; ulimit -St')

# exec で置き換わった setsid は、コマンドが終わるまでロックを持ち続ける
(flock 9; exec setsid zsh -fc 'print up > up4; sleep 1') 9> lock & p=$!
while [[ ! -s up4 ]] sleep 0.05; flock -n lock true; print "locked $?"
wait $p; flock -n lock true; print "unlocked $?"

# スクリプト本体が exec で置き換わった場合も、コマンドが閉じた出力は相手に伝わる
SECONDS=0; zsh -fc 'exec setsid sh -c "echo x; exec >&-; sleep 3"' | { cat; (( SECONDS < 2 )) && print eof }
