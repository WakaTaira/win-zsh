# 改名されたログを HUP で開き直す
( trap 'exec >>app.log' HUP; exec >>app.log; for i in {1..12}; do print l$i; sleep 0.1; done ) & p=$!
sleep 0.4; mv app.log app.log.1; kill -HUP $p; wait $p
cat app.log.1 app.log | sort -V | uniq | wc -l | tr -d ' '; [[ -s app.log && -s app.log.1 ]] && print both
