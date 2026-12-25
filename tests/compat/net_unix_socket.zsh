# UNIX ドメインソケット
zmodload zsh/net/socket zsh/zselect
# エラーの前に付く台本の名前を、環境によらず同じにする
main() {
zsocket ./none; print "missing: $?"
zsocket -l ./s.sock; l=$REPLY
[[ -S s.sock && -e s.sock && ! -f s.sock && ! -h s.sock ]]; print "test: $?"
print *(=)
zsocket -l ./s.sock; print "again: $?"
zsocket ./s.sock; c=$REPLY
zsocket -a $l; s=$REPLY
print -u $c hi; read -u $s x; print $x
( read -u $c x; print "child got $x" ) & print -u $s yo; wait
zsocket -t -a $l; print "none: $?"
zsocket -a $s; print "not listening: $?"
zsocket -a 1; print "not a socket: $?"
exec {c}>&-; read -u $s x; print "eof $?"
exec {s}>&- {l}>&-
zsocket ./s.sock; print "no listener: $?"
rm s.sock; [[ -e s.sock ]]; print "removed: $?"
mkdir -p a/b; cd a/b; zsocket -l ../up.sock; print $?; cd ../..; [[ -S a/up.sock ]]; print $?
}
main
