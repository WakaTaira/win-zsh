# zsh/pcre の各指定、UTF-8、サブシェルでの利用、エラー
zmodload zsh/pcre || exit
# 台本のパスを除いて、エラーの文言と終了状態を示す
failing() { local e; e=$("$@" 2>&1); print -r -- $? ${e##*zsh:} }
show() { print -r -- $? "<$MATCH>" "${(j:|:)match}" "${(j:,:)mbegin} ${(j:,:)mend}"; MATCH= match=() mbegin=() mend=() }
[[ '東京😀2026年' -pcre-match '(\p{Han}+)(\X)(?<y>\d{4})' ]]; show
[[ 'ÄÖ' -pcre-match '(?i)^äö$' ]]; show
[[ 'price: 1200円' -pcre-match '(?<=: )\d+(?=円)' ]]; show
[[ aa-bb -pcre-match '^(\w)\1-(?:(\w)\2)$' ]]; show
() { setopt local_options rematch_pcre; [[ 'x1' =~ '^\D\d$' ]]; show; unsetopt case_match; [[ ABC =~ '^abc$' ]]; show }
pcre_compile -imx $'^ b (.) $ # 注釈'; pcre_match $'a\nBé\nc'; show
pcre_compile -s 'a(.)b'; pcre_match $'a\nb'; print -r -- $? ${(q)match}
pcre_compile -a 'b'; pcre_match ab; print $?
pcre_compile '(\d)(\d)'; pcre_match -v whole -a parts -b -- 'あ12'; print -r -- $? $whole $parts "$ZPCRE_OP"
pcre_match -n 2 -- 1234; show
# 走査: 前回の終わりから続ける
pcre_compile -m '\d{5}'; text='78884 90210 99513'; found=()
ZPCRE_OP='0 0'; while pcre_match -b -n ${ZPCRE_OP[(w)2]} -- $text; do found+=$MATCH; done; print -r -- $found
# 親でコンパイルしたパターンを子で使う
pcre_compile '^(k)=(.*)$'; pcre_study; print study=$?
( pcre_match k=sub; show ); print -r -- "$(pcre_match k=subst; show)"; print k=pipe | { read -r l; pcre_match -- $l; show }
# 長い文字列と、多数の候補
pcre_compile '^(a|b)*$'; pcre_match ${(l:200000::ab:)}; print long=$? $#MATCH
pcre_compile '(a+)+$'; failing pcre_match ${(l:40::a:)}b
failing pcre_compile '('; pcre_compile '(' 2> /dev/null; failing pcre_match x; failing pcre_study
cond() { [[ x -pcre-match '[' ]] }; failing cond
LC_ALL=C; [[ é -pcre-match '^..$' ]]; print bytes=$?; LC_ALL=C.UTF-8; [[ é -pcre-match '^.$' ]]; print chars=$?
