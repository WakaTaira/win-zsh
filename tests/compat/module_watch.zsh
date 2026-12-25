# zsh/watch の変数と、対象が誰もいないときの log
whence -w log; print -r -- "${WATCHFMT-unset} ${LOGCHECK-unset}"
log; print none=$?
print -r -- $WATCHFMT $LOGCHECK
WATCH=alice:bob@host; print -rl -- $watch; watch+=(carol%tty1); print -r -- $WATCH ${(t)WATCH} ${(t)watch}
WATCH=no-such-user; log; print $?; ( log; print $? ); print -r -- "$(log; print $?)"
WATCHFMT=custom; log; print $?
unset WATCH; log; print $?
zmodload -u zsh/watch; print unload=$?
