# ulimit によるファイルの大きさの制限
( ulimit -f 1; head -c 5000 /dev/zero > big ) 2>/dev/null; wc -c < big | tr -d ' '
