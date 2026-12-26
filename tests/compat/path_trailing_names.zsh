# 末尾がピリオドや空白のファイル名
for n in 'trail.' 'trail '; do
  print -r -- "$n" > "./$n"; print -r -- "$? $(<"./$n")"
done 2>/dev/null
print -r -- ${(qq)${(f)"$(print -rl -- *(N))"}}
