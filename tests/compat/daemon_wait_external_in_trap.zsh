# trap の中で外部コマンドを動かした場合の wait
zmodload zsh/datetime
trap 'sleep 0.1; print ext' USR1
( sleep 0.3; kill -USR1 $$ ) & sleep 2 & p=$!
t=$EPOCHREALTIME; wait $p; print st=$?; (( EPOCHREALTIME - t < 1.5 )) && print prompt || print late
kill $p 2>/dev/null; wait
trap '(:); print sub' USR2
( sleep 0.3; kill -USR2 $$ ) & sleep 2 & p=$!
t=$EPOCHREALTIME; wait; print st=$?; (( EPOCHREALTIME - t < 1.5 )) && print prompt || print late
