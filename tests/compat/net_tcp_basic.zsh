# ztcp の接続・受け付け・一覧・エラー文言。待ち受けは 127.0.0.1 だけにする (win-zsh のみの指定)
export WINZSH_LISTEN_ADDRESS=127.0.0.1
zmodload zsh/net/tcp zsh/zselect zsh/system
setopt extendedglob
listen() { local i; for i in {1..50}; do port=$((20000 + RANDOM % 9000)); ztcp -l $port 2>/dev/null && return; done; print no port; exit 1 }
hide() { print -r -- "${(@)@//$port/PORT}" }
# エラーの前に付く台本の名前を、環境によらず同じにする
main() {
listen; l=$REPLY
ztcp -l 0; print "port 0: $?"
hide "$(ztcp -l $port 2>&1)"
ztcp -t -a $l; print "nothing to accept: $?"
ztcp 127.0.0.1 $port; c=$REPLY
zselect -t 200 -r $l; print "ready: $?"
ztcp -a $l; s=$REPLY
ztcp -L | while read -r fd kind rest; do print -r -- "$kind ${${rest//$port/PORT}//localhost [1-9][0-9]#/localhost N}"; done
[[ -S /dev/fd/$s ]]; print "socket: $?"
print -u $c hello; read -u $s x; print "got $x"
print -u $s back; read -u $c x; print "got $x"
zselect -t 5 -r $s; print "idle: $?"
zselect -t 5 -w $s; print "writable: $? $reply[1]"
read -t 0.05 -u $s x; print "read timeout: $?"
sysread -t 0.05 -i $s x; print "sysread timeout: $?"
{ print to socket } >&$c; { read x } <&$s; print "redirected: $x"
sysseek -u $s 0; print "seek: $?"
print -n -u $c tail; ztcp -c $c; read -u $s x; print "rest $? $x"; read -u $s x; print "eof $? $x"
ztcp -c $s; ztcp -c $l; ztcp -L; ztcp -c 97; print "bad close: $?"
hide "$(ztcp 127.0.0.1 $port 2>&1)"
ztcp ::1 $port; print "IPv6: $?"
ztcp -a 98; print "bad accept: $?"
}
main
