# 先に動いていたジョブを待ってから開くプロセス置換
after() { wait $job; "$@" }
sleep 0.3 & job=$!; after cat <(print external)
readline() { read -r x < $1; print $x }
sleep 0.3 & job=$!; after readline <(print builtin)
write() { print written > $1 }
sleep 0.3 & job=$!; after write >(cat > out); until [[ -s out ]]; do sleep 0.02; done; cat out
sleep 0.3 & job=$!; both() { cat $1; wait $job; cat $2 }; both <(print first) <(print second)
