# プロセス置換の繰り返し
for i in {1..60}; do cat <(print $i) >/dev/null || print fail $i; done; print ok
