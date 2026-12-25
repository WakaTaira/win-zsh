# 8 プロセスの同時追記で行が欠けない
for i in {1..8}; do ( for j in {1..200}; do print -r -- "w$i-$j" >> race.log; done ) & done; wait
wc -l < race.log | tr -d ' '; sort -u race.log | wc -l | tr -d ' '
