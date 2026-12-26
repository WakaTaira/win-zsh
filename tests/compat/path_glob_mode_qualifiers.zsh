# 実行ビットを条件に含む glob 修飾子と、含まないもの
zmodload -F zsh/files b:zf_mkdir
zf_mkdir d; print x > d/plain; print '#!/bin/sh' > d/run; chmod 644 d/plain; chmod 755 d/run
for q in x ^x '*' '^*' f:u+x: f:u-x: ^f:u+x: f:u+r: 'f:u+r,o+x:' 'x,w' 'w^x' u$UID ^u$UID u0 ^u0 G '^u0u'$UID; do
  print -r -- "$q:" ${~:-d/*(N$q:t)}
done
setopt listtypes markdirs; print -r -- d*(N) d/*(NT) d/*(NMu$UID)
