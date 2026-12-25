# 読まれないパイプへ書き込み中でも TERM が届く
mkdir d; { ( zmodload zsh/system; print $sysparams[pid] > pid; trap 'print cleaned > d/c; exit 9' TERM; while :; do print -r -- ${(l:4096::x:)}; done ) | sleep 4 } &
while [[ ! -s pid ]]; do sleep 0.05; done; sleep 0.7
zmodload zsh/datetime; t0=$EPOCHREALTIME
kill -TERM $(<pid)
for i in {1..20}; do [[ -e d/c ]] && break; sleep 0.1; done
(( EPOCHREALTIME - t0 < 1.5 )) && print prompt || print late
wait
