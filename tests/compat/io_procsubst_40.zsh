# プロセス置換 40 個の同時使用
args=(); for i in {1..40}; do args+=("<(print $i)"); done
eval "cat $args" | awk '{s+=$1} END {print NR, s}'
