# 端末上で fd 0 を閉じたまま fork したとき、コマンド置換の出力が失われないことを確認する（要コンソール。期待値はすべて 0）
integer a b i
for i in {1..40}; do
 x=$(git --version 2>&1); [[ $x = git* ]] || (( a++ ))
 x=$( (exec <&-; y=$(git --version); print -r -- $y) 2>&1 ); [[ $x = git* ]] || (( b++ ))
done
print "開 $a 閉 $b"
exec <&-; b=0
for i in {1..40}; do x=$(git --version); [[ $x = git* ]] || (( b++ )); done; print "親で閉 $b"
