# env の各種の書き方
export FOO=old
env FOO=new sh -c 'echo $FOO'; env -u FOO sh -c 'echo ${FOO-unset}'; env -i A=1 PATH=$PATH sh -c 'echo $A ${FOO-none}'
env FOO=a BAR='b c' sh -c 'echo "$FOO|$BAR"'; env FOO=x | grep '^FOO='; env -- FOO=y sh -c 'echo $FOO'
env no_such_cmd_zz 2>/dev/null; print st=$?; env sh -c 'exit 5'; print st=$?
env -S "A='1 2' sh -c 'echo \$A'"
unset UNSET; export EMPTY=
print -r -- 'printf "<%s>" "$@"; echo' > show.sh
for t in '${UNSET} x' 'x ${UNSET}' '"${UNSET}" x' '${EMPTY} x' '${UNSET}${EMPTY} x' '${UNSET}a x'; do env -S "sh show.sh $t"; done
