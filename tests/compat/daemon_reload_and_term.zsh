# HUP で再読み込みし、TERM で後始末する
daemon() { trap 'print reload >> ev' HUP; trap 'print bye >> ev; exit 7' TERM; print up >> ev; while :; do sleep 0.1; done }
daemon & p=$!
while [[ ! -s ev ]]; do sleep 0.05; done
kill -HUP $p; sleep 0.5; kill -HUP $p; sleep 0.5; kill -TERM $p; wait $p; print st=$?
cat ev
