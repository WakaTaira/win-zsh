# wait を中断した trap の中で、子の終了を外部コマンド無しで待つ
zmodload zsh/zselect
sleep 30 & c=$!
trap 'kill $c; n=0; while kill -0 $c 2>/dev/null; do zselect -t 10; (( ++n > 40 )) && { print STUCK; break }; done; print gone' TERM
( sleep 0.5; kill -TERM $$ ) &
wait $c; print st=$?
trap 'n=0; while (( ${#jobstates} )); do zselect -t 10; (( ++n > 60 )) && { print STUCK; break }; done; print drained' USR1
sleep 1 & sleep 1.2 & c=$!
( sleep 0.3; kill -USR1 $$ ) &
wait $c 2>/dev/null
