# 二重 fork で親から切り離す
( ( sleep 0.6; print survived > s; zmodload zsh/system; print $sysparams[ppid] > pp ) & )
sleep 1.2; cat s; (( $(<pp) != $$ )) && print orphan
