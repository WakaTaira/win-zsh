# pgrep / pkill: 自分が起動したプロセスだけを、親の番号と一意な引数で選ぶ
q() { "$@" 2>/dev/null; print "rc=$?" }
q pgrep
q pkill
q pgrep a b
q pgrep '('
q pgrep -u nosuchuser x
q pgrep -P x
q pgrep nosuchprocess-31337
q pgrep -c nosuchprocess-31337
q pkill -TERM nosuchprocess-31337

sleep 41.5 & a=$!
sleep 42.5 & b=$!
sleep 0.3
# 番号の大小は起動順と限らないため、名前に置き換えてから並べる
ids() { local -a r; r=("${(@f)$("$@")}"); r=(${${r//$a/A}//$b/B}); print -r -- ${(o)r} }
ids pgrep -P $$ sleep
ids pgrep -P $$ -x sleep
ids pgrep -P $$ -x slee
ids pgrep -P $$ -n sleep
ids pgrep -P $$ -o sleep
ids pgrep -P $$ -l sleep
[[ $(pgrep -P $$ -d, sleep) == ($a,$b|$b,$a) ]]; print "delimiter $?"
ids pgrep -P $$,1 -i SLEEP
ids pgrep -P $$ -f 'sleep 41\.5'
ids pgrep -P $$ -f '42.5$'
ids pgrep -P $$ -u $EUID sleep
pgrep -P $$ -c sleep
pgrep -P $$ sleep | wc -l
(pgrep -P $$ -x sleep | wc -l)

# 41.5 だけを終わらせる
pkill -P $$ -f 'sleep 41\.5'; print "pkill $?"
wait $a; print "a $?"
ids pgrep -P $$ sleep
pkill -0 -P $$ -x sleep; print "check $?"
(pkill -KILL -P $$ -x sleep; print "sub $?")
wait $b; print "b $?"
q pkill -P $$ -x sleep

sleep 43.5 & c=$!
sleep 0.2
[[ $(pidof sleep) == *$c* ]]; print "pidof $?"
q pidof nosuchprocess-31337
kill $c

# シグナルの名前は、大文字と小文字を区別しない
pkill -term -P $$ nosuch; print "none $?"
sleep 30 &
until pgrep -P $$ -x sleep >/dev/null; do sleep 0.1; done; sleep 0.2
pkill -sigterm -P $$ -x sleep; wait $!; print "lower $?"
