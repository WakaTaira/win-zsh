# エラー番号の名前と文言
zmodload zsh/system
print -r -- $errnos[1,14]; print -r -- [ ${(M)errnos:#(ERA|ERA_*|EXIT_*)} ]
for name in EPERM ENOENT ENETDOWN ENOMSG ETXTBSY ESTALE EDQUOT; do
    syserror -e text $name; print -r -- $? $name $text $(( ${errnos[(Ie)$name]} > 0 ))
done
syserror -e text EXIT_FAILURE; print $?
