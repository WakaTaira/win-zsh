# 終了時の trap
( trap 'print exit-trap' EXIT; print body )
( TRAPEXIT() { print te }; false ); print $?
f() { trap 'print fn-exit' EXIT; print in }; f; print out
( trap 'print ex' EXIT; kill -TERM $sysparams[pid] ) 2>/dev/null; print st=$?
