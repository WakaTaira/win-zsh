# FIFO を使った並列数の制限
mkfifo q || exit 1; exec 9<>q
print -u9 job1; print -u9 job2; read -u9 a; read -u9 b; print $a $b
# トークン方式の並列数制限
for i in 1 2; do print -u9 tok; done
for n in {1..6}; do read -u9; { sleep 0.1; print -u9 tok } & done; wait; print done
