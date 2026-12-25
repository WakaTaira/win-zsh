# 送信元が生き続ける場合の wait 中断
zmodload zsh/datetime
trap 'print got' USR1
( sleep 0.3; kill -USR1 $$; sleep 3 ) &
sleep 2 & p=$!
t=$EPOCHREALTIME; wait $p; print st=$?; (( EPOCHREALTIME - t < 1 )) && print prompt || print late
