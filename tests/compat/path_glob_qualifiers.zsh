# glob 修飾子
zmodload -m -F zsh/files b:zf_\*
zf_mkdir -p d/e/f; : > d/a; print -n xxxxxxxxxxxx > d/big; : > d/.hid; print '#!/bin/sh' > d/s; chmod +x d/s
print e: d/*(e:'[[ $REPLY == *b* ]]'::t); f() { [[ -s $REPLY ]] }; print fn: d/*(.+f:t); print mod: d/*(.mm-5:t); print none: d/*(mh+5N)
print num: ${(on)$(print a10 a9 a1)}; print -r -- d/*(N:t:r); print ${(f)"$(print -l d/**/*(.))"}; print P: d/*(.P:x:)
