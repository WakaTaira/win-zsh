# 組み込みの小道具を外部コマンドと同じ動きにする: 前置変数・trap・シェルの状態に影響しない
FOO=bar timeout 5 sh -c 'echo "$FOO"'; print "${FOO-unset}"
A=1 tee out <<< text; print "${A-unset}"; cat out
trap 'print TERM-trap' TERM; trap 'print ZERR' ZERR
timeout 5 true; print "ok $?"
timeout 0.2 sleep 5; print "rc $?"
timeout 5 sh -c 'exit 3'; print "rc $?"
trap - ZERR
( trap 'print EXIT-trap' EXIT; timeout 5 echo in; print x | tee copy )
x=$(timeout 5 echo sub | tee copy2); print "$x $(<copy2)"
print -l a b | tee >(wc -l | tr -d ' ' > count) > /dev/null; sleep 0.5; cat count
tee < /dev/zero > /dev/null & p=$!
sleep 0.3; kill $p; wait $p; print "killed $?"
{ timeout 5 cat; print after } <<< body
# coproc を閉じると、入力の EOF を受け取って終わる
coproc tee; print -p co; read -p x; coproc exit; wait; print "coproc tee $x"
coproc timeout 9 cat; print -p co; read -p x; coproc exit; wait; print "coproc timeout $x"
# コマンドがシグナルで終わったら、timeout 自身も同じシグナルで終わる
( timeout 5 sh -c 'kill -TERM $$'; print "sub $?" )
timeout 5 sh -c 'kill -INT $$'; print "int $?"
