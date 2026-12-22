# zpty が fork の意味論 (親シェルの関数の引き継ぎ) と端末の性質を備えていることを確かめる
zmodload zsh/zpty
worker() { print "tty=$TTY isatty=${${:-$([[ -t 0 ]] && print yes)}:-no}"; read x; print "got:$x" }
zpty w worker
zpty -r w line; print -r -- "1:${(V)line}"
zpty -w w hello
zpty -r w line; print -r -- "2:${(V)line}"
zpty -d w
zpty z "$1 -fiV +Z"
zpty -w z 'print $((6*7)); sleep 0.1; exit'
sleep 1
while zpty -r z line; do print -r -- "3:${(V)line}"; done
zpty -d z
