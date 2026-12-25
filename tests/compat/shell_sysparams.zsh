# sysparams と errnos
zmodload zsh/system
print x > >(cat >/dev/null); [[ $sysparams[procsubstpid] == <-> ]] && print psp
( [[ $sysparams[pid] != $$ ]] && print sub ); [[ $sysparams[ppid] == $PPID ]] && print ppid
print $errnos[(I)ENOENT] $errnos[2]
