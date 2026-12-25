# zcompile と autoload
print 'zz() { print from-zwc $1 }' > lib.zsh; zcompile lib.zsh; [[ -s lib.zsh.zwc ]] && print c; source lib.zsh; zz 1
mkdir fn; print 'print auto $1' > fn/af; zcompile -U fn.zwc fn/af; fpath=($PWD/fn.zwc $fpath); autoload -w fn.zwc 2>/dev/null || autoload af; af 2
