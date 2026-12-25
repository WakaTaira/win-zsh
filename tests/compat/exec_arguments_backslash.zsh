# 連続したバックスラッシュと記号を含む引数が、MSYS 製プログラムへ書いたまま届く
sh -c 'for a in "$@"; do printf "<%s>\n" "$a"; done' x 'a\\*b' 's/\\*/x/'
