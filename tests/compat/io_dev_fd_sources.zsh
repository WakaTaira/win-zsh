# FD の種類 (ファイル・パイプ・ヒアドキュメント) と実行場所を変えて /dev/fd/N を渡す
print -l one two three > in
{ read a; cat /dev/fd/3; read b } 3< in < in; print "$a $b"
( print sub | cat /dev/fd/0 ) | cat
cat /dev/fd/4 4< <(print from-pipe)
{ read a; cat /dev/stdin; read b; print "$a $b" } <<< $'h1\nh2'
diff /dev/fd/5 /dev/fd/6 5<<< left 6<<< right; print st=$?
r=$(print captured | cat /dev/stdin); print "r=$r"
sort /dev/fd/3 3< <(print -l b a) | cat
cat /dev/fd/8 2>/dev/null; print st=$?
true /dev/stdin < <(print unread); print st=$?
{ cat /dev/stdin > /dev/null; print after } < <(head -c 300000 /dev/zero)
