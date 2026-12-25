# 落ちた子を起こし直す監視ループ
c=0
until (( c == 3 )); do
  sh -c 'exit 3' ; r=$?
  (( c++ )); print "restart $c after $r"
done
