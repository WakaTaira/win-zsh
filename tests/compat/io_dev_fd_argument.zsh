# 外部プログラムの引数に /dev/fd/N と /dev/stdin を渡す
print zz | cat /dev/stdin; print st=$?
print 'echo sh ok' | { sh /dev/stdin 2>&1 || true } | tail -1
