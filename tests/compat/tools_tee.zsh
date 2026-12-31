# tee: 追記、複数の出力先、バイナリ、エラーの扱い
print abc | tee a b; cat a b
print def | tee -a a >b; cat a b
print x | tee --append a -i >/dev/null; cat a
print z | tee a --app >/dev/null; cat a
print one | tee - >/dev/null; [[ -f - ]]; print "dash $?"
rm ./-

# バイナリと大きなデータ
for i in {0..255}; do printf "\\x$(( [##16] i ))"; done >bin
cat bin | tee bin2 | cmp - bin; cmp bin bin2; print "bin $?"
for i in {1..17}; do cat bin bin >t; mv t bin; done
cat bin | tee >(cksum >c1) big >c2; sleep 0.3
cksum <bin >c0; cksum <big | cmp - c0; cmp c1 c0; cksum <c2 | cmp - c0; print "big $?"

# 開けない出力先があっても、残りへ書いて 1 を返す
print abc | tee nodir/x f 2>/dev/null; print "rc $?"; cat f
print abc | tee . 2>/dev/null; print "dir $?"
print abc | tee f >&- 2>/dev/null; print "closed $?"; cat f
print abc | tee /dev/full f 2>/dev/null; print "full $?"; cat f
tee f </dev/null; print "empty $?"; wc -c <f

# 切断されたパイプ。シェル自身は終わらない
seq 300000 | tee f > >(true); print "pipe $pipestatus[2]"
seq 300000 | tee >(true) >/dev/null; print "arg $pipestatus[2]"
seq 300000 | tee -p f > >(true); print "keep $pipestatus"; wc -l <f
seq 300000 | tee --output-error=exit f > >(true) 2>/dev/null; print "exit $pipestatus[2]"
(trap '' PIPE; seq 1000 | tee f > >(true) 2>/dev/null; print "ignored $pipestatus[1]"; wc -l <f)
seq 300000 | tee f | head -1; print "middle $pipestatus[2]"

# 関数・別名・サブシェル・背景ジョブ
tee() { print "function $#"; command tee "$@" }
print q | tee f; unfunction tee
(print sub | tee f); print bg | tee g & wait; cat f g
print $(print cs | tee f) "$(<f)"
exec 5>five; print five | tee /dev/fd/5; cat five

# --output-error=exit では、開けない出力先があれば、どこにも書かずに終わる
for mode in exit exit-nopipe; do
  print abc | tee --output-error=$mode nodir/x unmade 2>/dev/null; print "$mode $pipestatus[2]" unmade*(N)
done
