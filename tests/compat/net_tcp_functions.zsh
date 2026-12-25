# 付属関数 (tcp_open など)
export WINZSH_LISTEN_ADDRESS=127.0.0.1
zmodload zsh/net/tcp
autoload -Uz tcp_open
for i in {1..50}; do port=$((20000 + RANDOM % 9000)); ztcp -l $port 2>/dev/null && break; done
l=$REPLY
( ztcp -a $l; fd=$REPLY
  while read -ru $fd x; do [[ $x == bye ]] && break; print -u $fd "echo $x"; print -u $fd second; done ) &
tcp_open -q 127.0.0.1 $port main; print open $?
tcp_send hello; tcp_read -b -d -t 0.5; print -l -- $tcp_lines
tcp_send -s main again; tcp_expect -t 5 'echo*'; print "expect $? $TCP_LINE"
tcp_sess | sed 's/ fd .*//'
tcp_command one
tcp_send bye; tcp_read -b -t 1; print "last $?"
tcp_close -a -q; print close $?
wait
