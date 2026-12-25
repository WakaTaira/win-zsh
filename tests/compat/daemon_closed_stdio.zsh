# 標準入出力をすべて閉じて動き続ける
( exec <&- >&- 2>&-
  x=$(echo inner); echo "x=$x" > r1
  /bin/true 2>/dev/null; y=$(cat r1); echo "y=$y" > r2
  sleep 0.2; echo done > r3 ) &
wait $!; print rc=$?; cat r1 r2 r3
