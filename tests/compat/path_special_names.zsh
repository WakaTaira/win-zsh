# Windows が特別扱いする文字を含むファイル名
for n in 'log-12:30.txt' 'q?x' 'star*' 'pipe|x' 'lt<gt>' 'dq"x' 'trail.' 'trail ' $'tab\tx'; do
  print -r -- "${(q)n}" > "./$n"; print -r -- "$? $(<"./$n")"
done 2>/dev/null
print -r -- ${(q)$(print -l *(N))}
