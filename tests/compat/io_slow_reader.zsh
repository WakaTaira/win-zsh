# 遅い読み手への大量の書き込み
head -c 3000000 /dev/zero | { sleep 0.3; wc -c } | tr -d ' '
