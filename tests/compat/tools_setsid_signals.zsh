# setsid: 待っている間に届いたシグナルの取り次ぎ
# 後始末のできるシグナルはすべて届く
for s in ALRM PIPE VTALRM PROF USR2 INT QUIT URG TSTP TTIN TTOU ABRT TRAP SEGV; do
  rm -f up; setsid zsh -fc "trap 'print got $s; exit 9' $s; print up > up; while :; do sleep 0.05; done" & p=$!
  while [[ ! -s up ]] sleep 0.05; kill -$s $p; wait $p; print "$?"
done

# 背景のジョブが無視している INT は、trap を設定しないコマンドには効かない
setsid zsh -fc 'print up > up3; sleep 0.8; print "not interrupted"' & p=$!
while [[ ! -s up3 ]] sleep 0.05; kill -INT $p; wait $p; print "ignored $?"

# 起動の途中に届いた、無視しているはずの INT でも終わらない
for n in 0 0 300 3000 10000; do
  setsid zsh -fc 'sleep 0.3; exit 9' & p=$!
  repeat $n; do :; done; kill -INT $p; wait $p; print "early $?"
done

# 停止したジョブを残してスクリプトが終わっても、別のグループの setsid には HUP が届かない
cat > stopped.zsh <<'E'
setsid zsh -fc "trap 'print hup > done1; exit' HUP; print up > up5; sleep 1; print done > done1" &
while [[ ! -s up5 ]] sleep 0.05
zsh -fc 'sleep 2' & q=$!; sleep 0.2; kill -STOP $q; sleep 0.1
E
zsh -f stopped.zsh; while [[ ! -s done1 ]] sleep 0.05; cat done1

# 続けて届いたシグナルは、届いた順に取り次ぐ
zmodload zsh/zselect
for n in 1 2 3 4; do
  rm -f up6; setsid zsh -fc 'zmodload zsh/zselect; trap "print -n usr." USR1; trap "print term; exit" TERM; print up > up6; while :; do zselect -t 100; done' & p=$!
  while [[ ! -s up6 ]] sleep 0.05; kill -USR1 $p; zselect -t 1; kill -TERM $p; wait $p
done

# ジョブごとにグループを分ける場合も、時間切れのシグナルは setsid のコマンドに 1 回だけ届く
cat > count.zsh <<'E'
integer n; TRAPTERM() { n+=1 }; repeat 14; do sleep 0.1; done; print "terms $n"
E
for n in 1 2 3 4; do zsh -fmc 'timeout 0.8 setsid zsh -f count.zsh'; done

# setsid で起動した小道具にもシグナルが届き、その先のコマンドも止まる
for t in 'timeout 9' 'timeout 9 timeout 8' 'flock lock2'; do
  rm -f up7 left; setsid ${=t} zsh -fc 'trap "print got; exit 3" TERM; print up > up7; repeat 15 sleep 0.1; print left > left' & p=$!
  while [[ ! -s up7 ]] sleep 0.05; kill $p; wait $p; print "$?"; sleep 3; [[ -e left ]] && print left
done
setsid timeout 0.3 sleep 5; print "expired $?"
