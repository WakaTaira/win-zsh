# FIFO の開き方と終わり方が Linux と同じであること
mkfifo p || exit 1
mkfifo p 2>/dev/null; print again=$?
[[ -p p && ! -f p && -e p ]] && print kind
# 書き手がいなければ読み手は待ち、書き手が全員閉じると終わる
{ sleep 0.3; { print a; print b } > p } & print -l -- "${(@f)$(<p)}"; wait
# 読み手が先でも後でも同じ
cat p & { print one; print two } > p; wait
{ cat < p } & print three > p; wait
# 2 つの書き手が続けて書いても、読み手は 1 つで足りる
{ cat p | wc -l | tr -d ' ' } & ( exec 3>p; ( print x >&3; sleep 0.1; print y >&3 ) & print z >&3; wait ); wait
# 読み手が去ると書き手は SIGPIPE で終わる
( while :; do print xxxxxxxxxxxxxxxx; done > p ) & read l < p; wait $!; print $l status=$?
# 待っている間もシグナルで止められる
( : < p ) & sleep 0.2; kill $!; wait $!; print killed=$?
# 名前を変えても同じ FIFO である
{ sleep 0.2; print moved > q } & mv p q; read l < q; print $l; wait
# 大きなデータ
{ repeat 3000; do print -r -- ${(l:99::0:)}; done > q } & wc -c < q | tr -d ' '; wait
exec 5<>q; print -u5 five; read -u5 l; print $l; print -u5 six; ( read -u5 l; print sub $l ); exec 5>&-
rm q; [[ -e q ]] || print gone
