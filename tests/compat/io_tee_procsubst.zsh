# tee へのプロセス置換
print -l 1 2 3 | tee >(sed 's/^/A/' > ta) >(sed 's/^/B/' > tb) > tc; sleep 0.8; cat ta tb tc
