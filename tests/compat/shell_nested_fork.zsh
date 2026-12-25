# fork した子がさらに fork する。古い Windows では、子に残ったロックを待って止まっていた
( ( ( ( print deep ) ) ; print middle ) ; print outer )
print -r -- $(print -r -- $(print -r -- $(print nested)))
( print a | ( read x; print $x$(print b) ) | ( read y; ( print $y ) ) )
for i in {1..10}; do ( ( : ); ( : ) & wait; exit $i ) ; print -n "$? "; done; print
