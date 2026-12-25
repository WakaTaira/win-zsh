# 260 文字を超えるパス
seg=${(l:40::d:)}; p=$PWD; for i in {1..10}; do p=$p/$seg; done
mkdir -p $p 2>/dev/null; print mk=$?; [[ -d $p ]] && print isdir
print x > $p/f 2>/dev/null; print w=$?; [[ -f $p/f ]] && print isf
cd $p 2>/dev/null && { print cd-ok; print y > g; cat g; print *; cd - >/dev/null } || print cd-fail
print **/f(N) | wc -c | awk '{print ($1>400)}'
cat $p/f 2>/dev/null; rm -rf $seg; print rm=$?
