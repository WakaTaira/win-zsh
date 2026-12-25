# 子を待ちながら HUP を受ける常駐の定番
zmodload zsh/datetime
trap 'print reload' HUP
{ sleep 0.4; kill -HUP $$ } &
sleep 3 & c=$!; t=$EPOCHREALTIME
while kill -0 $c 2>/dev/null; do wait $c; s=$?; print "wait=$s"; (( s > 128 )) && { kill $c; break }; done
(( EPOCHREALTIME - t < 1.5 )) && print prompt || print late
