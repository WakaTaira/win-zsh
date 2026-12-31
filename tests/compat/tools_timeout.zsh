# timeout: GNU 互換の終了コードとシグナル
q() { "$@" 2>/dev/null; print "rc=$?" }
q timeout 5 echo quick
q timeout 0.2 sleep 5
q timeout -s KILL 0.2 sleep 5
q timeout --preserve-status 0.2 sleep 5
q timeout --signal=HUP 0.2 sleep 5
q timeout 0 echo unlimited
q timeout 1m sh -c 'exit 3'
q timeout x true
q timeout 5 nosuchcommand
q timeout
q timeout -s FOO 1 true
q timeout -k x 1 true
q timeout -z 1 true
q timeout 5 /bin/sh -c 'kill -9 $$'
q timeout 5 printf '%s|' 'a b' "it's" ''; 

# TERM を無視する相手を KILL で終わらせる
q timeout -k 0.2 0.3 /bin/sh -c 'trap "" TERM; while :; do sleep 0.1; done'
# TERM の trap を実行させる
q timeout 0.5 /bin/sh -c 'trap "echo bye; exit 4" TERM; while :; do sleep 0.05; done'
q timeout -p 0.5 /bin/sh -c 'trap "echo bye; exit 4" TERM; while :; do sleep 0.05; done'

# パイプ・サブシェル・コマンド置換・背景
timeout 0.2 sleep 5 | cat; print "pipe $pipestatus"
print in | timeout 5 cat
print "$(timeout 0.2 sleep 5; print cs $?)"
(timeout 0.2 sleep 5; print "sub $?")
timeout 0.3 sleep 5 & wait $!; print "bg $?"
timeout 20 /bin/sh -c 'trap "echo stopped; exit 0" TERM; while :; do sleep 0.05; done' & p=$!
sleep 0.5; kill $p; wait $p; print "killed $?"
timeout 5 timeout 0.2 sleep 5; print "nested $?"
timeout 5 flock lock echo locked
SECONDS=0; timeout 0.3 sleep 20; (( SECONDS < 5 )); print "fast $?"

# コマンドが起動した子も止め、台本の続きを動かさない。正常に終われば、残した背景の処理には触れない
SECONDS=0; x=$(timeout 0.5 /bin/sh -c 'sleep 20; echo end'); print "child $? [$x]"
x=$(timeout -s KILL 0.5 /bin/sh -c 'sleep 20; echo end'); print "child kill $? [$x]"
timeout 0.5 /bin/sh -c '/bin/sh -c "sleep 20; echo inner"; echo end' | cat; print "deeper $pipestatus"
(( SECONDS < 15 )); print "fast $?"
timeout 20 /bin/sh -c '{ sleep 0.3; echo kept >kept; } & exit 6'; print "rc $?"
until [[ -s kept ]]; do sleep 0.05; done; cat kept

# 小文字のシグナル名と、期限なしの指定
q timeout -s term 0.2 sleep 5
q timeout -s sigterm 0.2 sleep 5
q timeout -s Kill 0.2 sleep 5
q timeout infinity echo forever
q timeout INF echo forever
q timeout -k inf 5 echo forever
q timeout infinityx true
q timeout nan true
