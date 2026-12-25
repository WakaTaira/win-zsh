# FD が漏れない
zmodload zsh/system zsh/zselect
for i in {1..150}; do exec {f}< <(print $i); read -u $f x; exec {f}<&-; done; print last=$x
exec {f}</dev/null; (( f < 30 )) && print low || print high=$f
