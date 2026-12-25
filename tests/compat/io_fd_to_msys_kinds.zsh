# FD 3 以降の種類ごとに、MSYS 製プログラムとの間で内容・読み取り位置・終了コードが保たれる
print -l one two three > in
exec 5< in; read -u 5 a; print "zsh $a"
sh -c 'read b <&5; echo "sh $b"'; read -u 5 c; print "zsh $c"; exec 5<&-
print base > log; exec 6>> log; print z1 >&6; sh -c 'echo s1 >&6'; print z2 >&6; exec 6>&-; cat log
sh -c 'cat <&7' 7< <(print piped)
sh -c 'echo to-pipe >&8' 8> >(sed 's/^/got /') | cat
sh -c 'echo null >&9; echo st=$?' 9> /dev/null
( sh -c 'echo sub >&3' 3>&1 ) | cat
sh -c 'exit 7' 3< in; print st=$?
sh -c 'kill -TERM $$' 3< in; print st=$?
sh -c 'for a in "$@"; do printf "<%s>\n" "$a"; done' x 'a\\*b' "it's" '' 'q"x\' '~' 日本 3< in
VAR='v w' sh -c 'echo "$VAR"; echo err >&2' 3< in 2>&1
