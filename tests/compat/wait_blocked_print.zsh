# 読まれないパイプへの print を中断するシグナル。割り込みの扱いは、書けた分があるかどうかで変わる
zmodload zsh/system
# trap の動きは、読み手が読み始めるより前に確かめる
trapped() { repeat 40; do [[ -d $1 ]] && break; sleep 0.05; done; [[ -d $1 ]] && print 'trap 済み' }
ready() { while [[ ! -s pid ]]; do sleep 0.05; done; sleep 0.7 }
print -- '-- 1 バイトも書けていない print は失敗する'
{ ( print $sysparams[pid] > pid; trap 'mkdir t' USR1
    for i in {1..60}; do print -r -- $i ${(l:4000::x:)}; done; print -u2 end
  ) | { sleep 3.5; cat > out }; print "status $pipestatus" } 2>/dev/null &
ready; kill -USR1 $(<pid); trapped t; wait
wc -l < out
print -- '-- 一部を書いた print は続きを書き切る'; rm -f pid
{ ( print $sysparams[pid] > pid; trap 'mkdir t2' USR1; print -r -- ${(l:200000::x:)}; print -u2 "rc $?"
  ) | { sleep 3.5; cat > out }; print "status $pipestatus" } &
ready; kill -USR1 $(<pid); trapped t2; wait
wc -c < out
print -- '-- trap が無ければ終了し、バッファの残りは書かれない'
for sig in TERM HUP; do rm -f pid
{ ( print $sysparams[pid] > pid; print -r -- ${(l:200000::x:)}; print -u2 NG
  ) | { sleep 1.5; cat > out }; print "status $pipestatus" } &
ready; kill -$sig $(<pid); wait
wc -c < out
done
print -- '-- trap の中の exit は、詰まった出力を待たずに終わる'; rm -f pid
{ ( print $sysparams[pid] > pid; trap 'exit 9' TERM; print -r -- ${(l:65000::x:)}; print -r -- ${(l:4000::y:)}
  ) | { sleep 3; cat > out }; print "status $pipestatus" } &
ready; kill -TERM $(<pid); sleep 0.6; kill -0 $(<pid) 2>/dev/null && print 残っている || print 終了済み; wait
wc -c < out
