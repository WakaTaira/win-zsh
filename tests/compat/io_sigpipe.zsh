# 読み手が先に終わったときの SIGPIPE
yes | head -1; print $pipestatus
while :; do print x; done | head -2; print $pipestatus
( while :; do print x; done; print never ) | sed 1q; print $pipestatus
seq 1 100000 | head -1; print $pipestatus
