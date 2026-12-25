# 関数をつないだパイプライン
f() { while read -r l; do print "f$l"; done }
g() { local l; while read -r l; do print "g$l"; done | sort -r }
print -l 1 2 3 | f | g | { read a; cat >/dev/null; print $a }; print $pipestatus
print -l 1 2 3 | while read x; do (( s += x )); done; print s=$s
