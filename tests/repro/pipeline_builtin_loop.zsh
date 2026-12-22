# 回帰確認用: 左辺が組み込みだけで構成されたパイプラインを繰り返し、途中で停止しないことを確かめる
testfn() { (LC_ALL=C; print $'\u00e9') }
repeat 8 testfn 2>&1 | while read line; do
  echo "got $line"
done
