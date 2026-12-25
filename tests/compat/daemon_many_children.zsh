# 200 個の子の終了コードを取り違えない
typeset -a pids; typeset -A h
for i in {1..200}; do ( exit $(( i % 7 )) ) & pids+=($!); done
for p in $pids; do wait $p; (( h[$?]++ )); done
print $#pids; for k in ${(ko)h}; do print $k $h[$k]; done
