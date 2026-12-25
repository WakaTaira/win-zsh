# 標準入出力の一部または全部が端末でない zsh からも、zpty の中なら /dev/tty で端末を読み書きできること
zmodload zsh/zpty zsh/zselect
run_in_zpty() {
    local name=$1 out line
    shift
    zpty t "$@"
    zselect -t 60
    zpty -w t hello
    zselect -t 60
    while zpty -r -t t line; do out+=$line; done
    zpty -d t
    print -r -- "$name: ${(q+)${out//$'\r'/}}"
}
cat > ask.zsh <<'S'
read x </dev/tty
print -r -- got=$x >/dev/tty
S
run_in_zpty all_tty 'zsh -f ask.zsh'
run_in_zpty stdin_null 'zsh -f ask.zsh </dev/null'
run_in_zpty stdout_pipe 'zsh -f ask.zsh | cat'
run_in_zpty stdin_pipe 'print piped | { zsh -f ask.zsh; read y; print -r -- rest=$y }'
run_in_zpty only_stderr 'zsh -f ask.zsh </dev/null >/dev/null'
run_in_zpty no_tty 'zsh -f ask.zsh </dev/null >/dev/null 2>&1'
run_in_zpty nested_twice 'zsh -fc "zsh -f ask.zsh; :" </dev/null >/dev/null 2>&1'
run_in_zpty exec_twice 'exec zsh -fc "exec zsh -f ask.zsh" </dev/null >/dev/null 2>&1'
run_in_zpty read_write 'zsh -fc "exec 3<>/dev/tty; read -u3 x; print -u3 -r -- got=\$x" </dev/null >/dev/null 2>&1'
run_in_zpty password 'zsh -fc "read -s \"x?Password: \" </dev/tty; print; print -r -- got=\$x" </dev/null'
