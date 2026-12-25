# 複数の出力先と入力元
print hi >a >b | cat; cat a b; print two >>a >&2 2>/dev/null; cat a
cat <a <b | wc -l | tr -d ' '
