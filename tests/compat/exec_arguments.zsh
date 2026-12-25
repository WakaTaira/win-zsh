# 記号を含む引数が、外部プログラムへ書いたまま届く
: > foo1; : > foo2; : > a; : > b; print 'INJECTED1 INJECTED2' > resp
args=("it's" 'foo*' '[ab]' '{x,y}' '~' '~/x' '@resp' '?' "''" "'" "a'b*c" 'a\*b' '(x)' 'a b*' '"*"' 'C:\x\' '*\' '$HOME' '%PATH%' '!' '' $'n\nl' '日本😀')
sh -c 'for a in "$@"; do printf "<%s>\n" "$a"; done' x "$args[@]"
print fooooo | grep -c 'foo*'
