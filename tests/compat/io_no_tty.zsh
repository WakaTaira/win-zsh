# 端末が無い環境での /dev/tty
( print x > /dev/tty ) 2>/dev/null; print st=$?
[[ -t 0 ]]; print t0=$?
