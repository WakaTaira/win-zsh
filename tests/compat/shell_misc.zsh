# そのほかの定番
f() { { print try; false || { print handled; return 3 } } always { print cleanup:$TRY_BLOCK_ERROR } }; f; print r=$?
TRAPDEBUG() { (( D++ )) }; :; :; unfunction TRAPDEBUG; (( D >= 2 )) && print debug-ok
zmodload zsh/zutil; g() { zparseopts -D -E -A o -- a: -long=l; print ${(kv)o} rest=$* }; g -a 1 --long z
ab='a,b'; xs=xyz; print -l ${(s:,:)ab} ${(j:-:)${(s::)xs}}
typeset -A h=(k v); typeset -p h; integer -Z 4 n=7; print $n; float -F 2 x=3.14159; print $x
exec 5>&1; o=$(print to-real >&5; print captured); print "[$o]"; exec 5>&-
sleep 5 & kill $!; wait $! 2>/dev/null; print killed=$?; ( exit 7 ); print sub=$?; ! true; print neg=$?
h() { local -a s; s=(${(f)"$(print -l b a c)"}); print ${(o)s}; }; h; print ${(l:6::.:)${:-ab}} ${(r:6::.:)${:-ab}}
time_it() { local t=$SECONDS; sleep 0.1; }; typeset -F SECONDS; time_it; print ok; print ${(%):-%N:%i} | tail -c 4
exec 6< <(print one; print two); read -u6 a; read -u6 b; print $a$b; exec 6<&-; print $(( $(print 3) ** 2 )); [[ abc =~ (b)(c) ]] && print $match[1] $MATCH
