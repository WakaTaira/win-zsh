# ulimit による CPU 時間の制限 (152 = 128 + SIGXCPU、137 = 128 + SIGKILL)
( ulimit -t 1; while :; do :; done ) 2>/dev/null; print $?
( ulimit -HS -t 1; while :; do :; done ) 2>/dev/null; print hard $?
( ulimit -t 1; : | while :; do :; done ) 2>/dev/null; print pipe $?
( ulimit -t 1; awk 'BEGIN { while (1); }' ) 2>/dev/null; print external $?
( trap 'print caught; exit 3' XCPU; ulimit -t 1; while :; do :; done ); print $?
( ulimit -t 5; ulimit -t; ulimit -t unlimited; ulimit -t )
( ulimit -Ht 5; ulimit -Ht 6 ) 2>/dev/null; print raise $?
# 子の設定は親へ波及しない
ulimit -t
# メモリの上限を超えた確保は失敗する
( ulimit -v 200000; big=${(l:400000000::x:)}; print allocated ) 2>/dev/null; print memory $?
( ulimit -v 200000; ulimit -v unlimited; big=${(l:400000000::x:)}; print $#big )
( ulimit -c 0; ulimit -c )
