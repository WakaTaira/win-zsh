# sh と ksh の模倣
emulate sh -c 'x="a b"; set -- $x; echo $#'; x="a b"; set -- $x; print $#
emulate ksh -c 'a=(1 2 3); echo ${a[0]}'
ln -s $(whence -p zsh) ./sh 2>/dev/null; zsh --emulate sh -c 'echo ${ZSH_VERSION+z} $-' | cut -c1
