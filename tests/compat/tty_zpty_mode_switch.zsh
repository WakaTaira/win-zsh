# 入力の途中で行単位と 1 文字単位の読み取りが切り替わり続けても、入力が欠けず、途中で終わりと誤解しないこと
zmodload zsh/zpty
cat > reader.zsh <<'S'
zmodload zsh/system
print -n ready
while (( total < 200000 )); do
    stty -icanon
    sysread chunk || { print end=$total; exit }
    stty icanon
    (( total += $#chunk ))
    rest+=$chunk
    rest=${rest//0123456789/}
done
print "all=$total rest=$rest."
S
zpty t 'zsh -f reader.zsh'
zpty -r -m t out '*ready*'
repeat 20000; do zpty -n -w t 0123456789; done
zpty -r -m t out $'*(all|end)=*\r*'
print -r -- ${${(M)out%(all|end)=*}%%$'\r'*}
zpty -d t
