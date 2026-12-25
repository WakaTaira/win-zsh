# mkfifo で作った FIFO
mkfifo p 2>/dev/null; print mk=$?
[[ -p p ]] && print isfifo
( print through > p ) & 
read -t 3 x < p; print "got=$x"; wait
