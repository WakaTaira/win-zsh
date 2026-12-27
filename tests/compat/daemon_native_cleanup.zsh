# 外部プログラムへの INT で後始末が走る
cat > s.py <<'P'
import time,sys
open("up","w").close()
try:
    while True: time.sleep(0.1)
except KeyboardInterrupt:
    open("clean","w").write("cleaned\n"); sys.exit(0)
P
PY=${commands[python]:-${commands[python3]}}
[[ -n $PY ]] || { print nopython; exit }
setopt monitor
# ジョブの番号の表示を捨てる
{ $PY s.py & } >/dev/null; p=$!
while [[ ! -e up ]]; do sleep 0.05; done; sleep 0.3
kill -INT $p; wait $p; print rc=$?
[[ -e clean ]] && cat clean || print NOT-CLEANED
