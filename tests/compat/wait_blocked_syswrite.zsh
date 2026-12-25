# 読まれないパイプへの syswrite は、シグナルの処理後に続きを書き、欠けも重複も生じない
zmodload zsh/system
{ ( print $sysparams[pid] > pid; integer n=0; trap 'n+=1' USR1
    for i in {1..400}; do syswrite -- "$i ${(l:997::x:)}"$'\n' || print -u2 "err $i"; done
    print -u2 "割り込み $(( n >= 3 ))"
  ) | { for i in {1..8}; do sleep 0.3; sysread -s 60000 -o 1; done; cat } > out } &
while [[ ! -s pid ]]; do sleep 0.05; done; sleep 0.2
for i in {1..12}; do kill -USR1 $(<pid) 2>/dev/null; sleep 0.15; done
wait
awk '{ if ($1 != NR || length($2) != 997) bad++ } END { print NR, bad + 0 }' out
print -- '-- 同じパイプへ 2 つのプロセスが書いていても、それぞれが中断される'
{ ( for f in a b; do
      ( print $sysparams[pid] > $f; trap "print x > t$f; exit 5" TERM; while :; do syswrite ${(l:4096::x:)}; done ) &
    done; wait ) | sleep 4 } &
while [[ ! -s a || ! -s b ]]; do sleep 0.05; done; sleep 0.7
for f in a b; do
    kill -TERM $(<$f)
    for i in {1..20}; do [[ -e t$f ]] && break; sleep 0.05; done
    [[ -e t$f ]] && print "$f 中断" || print "$f 中断されない"
done
wait
