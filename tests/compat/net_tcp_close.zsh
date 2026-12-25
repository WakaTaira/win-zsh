# 相手が閉じた後の書き込み、EINTR、接続待ちの中断
export WINZSH_LISTEN_ADDRESS=127.0.0.1
zmodload zsh/net/tcp zsh/system
for i in {1..50}; do port=$((20000 + RANDOM % 9000)); ztcp -l $port 2>/dev/null && break; done
l=$REPLY
pair() { ztcp 127.0.0.1 $port; c=$REPLY; ztcp -a $l; s=$REPLY; }
pair; ztcp -c $c
( print -u $s one; sleep 0.1; print -u $s two; sleep 0.1; print -u $s three; print not reached ); print "SIGPIPE $?"
ztcp -c $s; pair; ztcp -c $c
( trap '' PIPE; syswrite -o $s one; sleep 0.1; syswrite -o $s two; print "syswrite $?" ); ztcp -c $s
pair; ( ztcp -c $s; exit 0 ); print -u $s still open; read -u $c x; print $x
ztcp -c $s; ztcp -c $c
trap 'print trapped' USR1
( sleep 0.3; kill -USR1 $$; sleep 0.3; ztcp 127.0.0.1 $port; print -u $REPLY after signal ) &
ztcp -a $l; print "accept $?"; read -u $REPLY x; print $x; wait
( ztcp -a $l; print not reached ) & sleep 0.3; kill $!; wait $!; print "killed $?"
( TRAPINT() { print int; return 130 }; ( sleep 0.3; kill -INT $sysparams[ppid] ) & ztcp -a $l; print not reached ); print "interrupted $?"
