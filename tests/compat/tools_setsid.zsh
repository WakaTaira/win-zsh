# setsid: 待つかどうかの決まりと、終了コードとシグナルの取り次ぎ
q() { "$@" 2>/dev/null; print "rc=$?" }
q setsid sh -c 'echo out; exit 3'
q setsid nosuchcommand
q setsid
q setsid -z true
q setsid printf '%s|' 'a b' "it's" '' '*' 'q"r' 'b\' '日本語'

# スクリプトの中では終わるまで待ち、-f ならすぐに戻る
setsid sh -c 'sleep 0.5; echo first'; print second
setsid -f sh -c 'sleep 0.7; echo later'; print "sooner $?"; sleep 1.7
setsid -f -w sh -c 'exit 7'; print "wait $?"
setsid --fork --wait sh -c 'exit 8'; print "long $?"

# 標準入出力・FD・環境変数・作業場所
print in | setsid cat
print "$(setsid sh -c 'echo captured')"
print line > file; setsid zsh -fc 'cat <&5; pwd -P' 5< file | sed "s|$(pwd -P)|HERE|"
A=1 setsid sh -c 'echo "A=$A"'
setsid zsh -fc 'print a; sh -c "echo b"' >> log; setsid sh -c 'echo c' >> log; cat log

# 端末は無い
setsid zsh -fc '{ : < /dev/tty } 2>/dev/null; print "tty $?"'
setsid zsh -fc 'zsh -fc "{ : < /dev/tty } 2>/dev/null; print nested \$?"'

# $! へ送ったシグナルが届く
setsid zsh -fc 'trap "print bye; exit 4" TERM; print up > up; while :; do sleep 0.05; done' & p=$!
while [[ ! -s up ]] sleep 0.05; kill $p; wait $p; print "term $?"
rm up; setsid zsh -fc 'trap "print hup" HUP; trap "print usr; exit" USR1; print up > up; while :; do sleep 0.05; done' & p=$!
while [[ ! -s up ]] sleep 0.05; kill -HUP $p; sleep 0.5; kill -USR1 $p; wait $p; print "usr1 $?"
setsid sleep 20 & p=$!; sleep 0.7; kill $p; wait $p; print "native $?"
setsid sleep 20 & p=$!; sleep 0.7; kill -9 $p; wait $p; print "kill $?"
(trap '' USR1; setsid zsh -fc 'kill -USR1 $$; print ignored')

# スクリプトを直接指定する
print -l '#!/usr/bin/env zsh' 'trap "print stop; exit 6" TERM; print -r -- "$1" > up2; while :; do sleep 0.05; done' > script; chmod +x script
setsid ./script arg & p=$!; while [[ ! -s up2 ]] sleep 0.05; kill $p; wait $p; print "script $? $(<up2)"
setsid timeout 0.2 sleep 5; print "nested $?"
setsid ./script --headless & p=$!; sleep 0.7; kill $p; wait $p; print "option $? $(<up2)"
