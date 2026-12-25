# coproc との往復
coproc { while read -r l; do print "echo:$l"; done }
print -p hello; read -p x; print $x
print -p again; read -p x; print $x
exec 5>&p; exec 5>&-; print done; kill %1 2>/dev/null
