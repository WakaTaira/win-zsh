# wait が trap 付きのシグナルで中断される
trap 'print got-usr1' USR1
( sleep 0.3; kill -USR1 $$ ) &
sleep 2 & p=$!
wait $p; print st=$?
kill $p 2>/dev/null
