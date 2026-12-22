# コマンドが引数の <(...) / >(...) を開かずに終わっても、中身を担う子が残らないことを確かめる。
# 使い方: zsh -f procsubst_unopened.zsh （数秒以内に全行 ok となれば合格。止まれば不具合）
x=$(true <(print a) <(print b)); print "ok 1 $x"
true <(print c); print "ok 2"
true >(cat); print "ok 3"
[[ "$(cat <(print d))" == d ]] && print "ok 4"
[[ "$(cat <(print e) <(print f))" == $'e\nf' ]] && print "ok 5"
integer bad=0
repeat 40; do
  [[ "$(cat <(print g) <(print h))" == $'g\nh' ]] || (( bad++ ))
  y=$(true <(print i))
done
(( bad == 0 )) && print "ok 6"
wait
print "ok 7"
