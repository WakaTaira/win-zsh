# 大きなヒアドキュメント
x=${(l:300000::ab:)}; cat <<X | wc -c | tr -d ' '
$x
X
wc -c <<< $x | tr -d ' '
