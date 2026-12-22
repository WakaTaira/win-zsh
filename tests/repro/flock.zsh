# 助言ロックが、別プロセスとは競合し、同一プロセス内と通常の読み書きは妨げないことを確認する
zmodload zsh/system zsh/zselect
f=${TMPPREFIX:-/tmp/zsh}.flock.$$; : > $f
# 同じファイルの別 FD を閉じると POSIX の規約でロックが外れるため、書き込みは保持期間の最後に行う
( zsystem flock $f; zselect -t 100; print locked >> $f ) &
zselect -t 30
zsystem flock -t 0.2 $f; print "他プロセスが保持中: $? (期待 2)"
zsystem flock -t 5 $f; print "解放待ち: $? (期待 0)"
zsystem flock -t 0 $f; print "同一プロセス再取得: $? (期待 0)"
print -r -- "内容: $(<$f) (期待 locked)"
wait; rm -f $f
