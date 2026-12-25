# 標準出力と標準エラー出力の入れ替え
f() { print OUT; print -u2 ERR }
{ f 3>&1 1>&2 2>&3 3>&- | sed 's/^/pipe:/' } 2>&1 | sort
