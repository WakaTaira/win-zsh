# mapfile による長さの変わる上書き
zmodload zsh/mapfile
print -n 0123456789 > f; mapfile[f]=abc; print "短くする: $(<f) size=$(wc -c < f | tr -d ' ')"
print -n 0123456789 > g; mapfile[g]=${(l:50::x:)}; print "長くする: size=$(wc -c < g | tr -d ' ')"
print -n 0123456789 > h; mapfile[h]=ABCDEFGHIJ; print "同じ長さ: $(<h)"
mapfile[new]=hello; print "新規: size=$(wc -c < new | tr -d ' ')"; print "読み取り: ${mapfile[h]}"
