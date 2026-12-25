# 外部プログラムの終了コード
for c in 0 1 5 127 255; do sh -c "exit $c"; print -n "$? "; done; print
sh -c 'kill -TERM $$'; print $?
