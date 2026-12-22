# FD 3 以降が、番号を保ったまま外部プログラムへ引き継がれることを確認する
zsh=${1:-$ZSH_NAME}; tmp=$(mktemp -d 2>/dev/null) || tmp=${TMPPREFIX}fd$$; mkdir -p $tmp
$zsh -fc 'print -u7 seven; print -u8 eight' 7>$tmp/7 8>$tmp/8
print "ファイル: $(<$tmp/7) $(<$tmp/8) (期待 seven eight)"
print "パイプ: $($zsh -fc 'print -u5 five' 5>&1 >/dev/null) (期待 five)"
print hello >$tmp/in; $zsh -fc 'read -u6 x; print "読み取り: $x (期待 hello)"' 6<$tmp/in
exec 4>$tmp/4; $zsh -fc 'print -u4 four'; exec 4>&-; print "exec: $(<$tmp/4) (期待 four)"
$zsh -fc '(print -u4 x) 2>/dev/null; print "閉じた後: $? (期待 1)"'
if (( $+commands[python] )); then
  python -c 'import os; os.write(9, b"nine")' 9>$tmp/9; print "Python (CRT): $(<$tmp/9) (期待 nine)"
fi
