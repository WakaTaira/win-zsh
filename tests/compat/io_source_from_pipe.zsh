# 標準入力やパイプからの source
source /dev/stdin <<< 'print sourced; X=9'; print $X
source <(print 'Y=8'); print $Y
. =(print 'Z=7'); print $Z
print 'print from-pipe $1' | zsh -s -- arg
zsh <(print 'print script $1') A
