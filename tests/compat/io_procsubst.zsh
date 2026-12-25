# プロセス置換の基本形
diff <(print -l 1 2 3) <(print -l 1 3); print d=$?
paste <(print -l a b) <(print -l c d)
cat =(print tmpfile)
print -l z y x > >(sort > sorted); sleep 0.4; cat sorted
wc -l < <(print -l 1 2 3) | tr -d ' '
