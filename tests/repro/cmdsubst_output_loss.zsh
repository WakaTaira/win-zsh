# コマンド置換の出力が失われないことを、入れ子・並列・リダイレクト付きで確認する
cd ${0:A:h}/../..
integer n=${1:-150} a b c d
for i in {1..$n}; do
  x=$(git rev-parse --is-inside-work-tree 2>/dev/null); [[ $x = true ]] || (( a++ ))
  x=$( (git rev-parse --is-inside-work-tree 2>/dev/null) ); [[ $x = true ]] || (( b++ ))
  x=$(y=$(git rev-parse --is-inside-work-tree 2>/dev/null); print -r -- "<$y>$?"); [[ $x = '<true>0' ]] || (( c++ ))
done
print "単純: $a / サブシェル: $b / 入れ子: $c (いずれも期待 0)"
f() { local y; y=$(git rev-parse --is-inside-work-tree 2>/dev/null); print -r -- "<$y>$?" }
for i in {1..$(( n / 10 ))}; do
  for j in {1..10}; do exec {fd}< <(f); fds[j]=$fd; done
  for j in {1..10}; do IFS= read -r x <&$fds[j]; [[ $x = '<true>0' ]] || { (( d++ )); print -r -- "異常: $x" }; fd=$fds[j]; exec {fd}<&-; done
done
print "並列プロセス置換: $d (期待 0)"
