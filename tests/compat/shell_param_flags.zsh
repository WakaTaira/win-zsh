# パラメータ展開のフラグ
a='x y'; print -r -- ${(q)a} ${(qq)a} ${(qqq)a} ${(qqqq)a}
b='$(( 1+2 ))'; print ${(e)b}; print ${(z)$(print 'a b"c d" $e; f')}; typeset -A m; m=(k v k2 v2); print ${(kv)m[(I)k*]} | tr ' ' '\n' | sort | tr '\n' ' '; print
print ${(j:,:)${(s:-:)$(print a-b-c)}} ${(U)a} ${(C)a} ${(l:5::0:)$(print 42)}
