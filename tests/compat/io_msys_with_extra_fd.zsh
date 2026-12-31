# FD 3 以降を開いたまま動かしても、MSYS 製プログラムの終了コード・引数・環境変数が保たれる
print -l one two three > in
sh -c 'exit 7' 3< in; print st=$?
sh -c 'kill -TERM $$' 3< in; print st=$?
sh -c 'for a in "$@"; do printf "<%s>\n" "$a"; done' x 'a\\*b' "it's" '' 'q"x\' '~' 日本 3< in
VAR='v w' sh -c 'echo "$VAR"; echo err >&2' 3< in 2>&1
