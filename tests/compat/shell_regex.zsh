# =~ (zsh/regex): 一致の範囲、グループ、日本語、単語境界、後方参照、長い文字列、エラー
show() { print -r -- $? "<$MATCH>" "${(j:|:)match}" "${(j:,:)mbegin} ${(j:,:)mend}"; MATCH= match=() mbegin=() mend=() }
t() { [[ $1 =~ $2 ]]; show }
print -r -- '- 繰り返しの中身を短く取り直す'
t foo.com '^([a-z.]+)?com$'
t abx '^(.+)?x$'
t ab '^(ab|a)*b$'
t aaa '^(a+)+a$'
t 'x foo y z' '^(.* )?foo( .*)?$'
t a-v1-b '^(.*-)?v[0-9]'
t aab '^(a+b?)+b$'
t /usr/local/bin/x '^(/.*)?/([^/]+)$'
t key=val '^(.*)?=(.*)$'
t a.b.example.com '^([a-z.]+\.)?example\.com$'
t foo1.2.tar '^foo([0-9.]+)?\.tar$'
print -r -- '- 最も左で最も長い一致と、グループの範囲'
t abcd '(a|ab)(c|bcd)(d*)'
t xfoobar 'foo|foobar'
t ab '((a)|b)*'
t b '(a*)*'
t aba '(c?(|(ab{,2}a?|ab*))[a-b]*)|a?[a-b]'
t cb '(c*){0,2}'
t aaab '((|a)|)*b'
t aaaa '^a{,3}'
t xaby '(a|b){2}{1}'
print -r -- '- 日本語などの文字'
t い '^[あ]$'; t い '^[^あ]$'
t '全角　空白' '^[^　]+'
t ああ '^あ+$'; t 日日 '^日{2}$'; t 本 '^日?本$'; t '' '^é?$'
t ß '[é日]'; t éèa '[^é]'
t 日本語 '^[[:alpha:]]+$'; t É '^[[:upper:]]$'; t é '^\w$'
t 'x😀y' '(.)(y)'
unsetopt case_match; t É '^é$'; t ABé '^[a]b[É]$'; t abAB '^(ab)\1$'; setopt case_match
t $'a\xffb' '^a.b$'; t $'a\xffb' $'\xff'
print -r -- '- 位置を示す要素、後方参照、角括弧の中の記号'
t 'foo bar' '\bbar\b'; t 'foo bar' '\<bar\>'; t foobar '\Bbar'; t 'a b' '\W\S'
t abcabc '^(abc)\1$'; t 'a cat cat b' '\b([a-z]+) \1\b'; t abab '^(a*)*b\1b$'
t 'a\' '^[a\]+$'; t 'a\b' '^[^\.]+$'; t 'a]' '^[]a]+$'; t a-b 'a[[.-.]]b'; t 'a)' 'a)'
print -r -- '- 32 個以上のグループ'
r=${(j:,:)${(s: :)$(repeat 100 print -n '([0-9]+) ')}}
t ${(j:,:)${:-{1..100}}} "^$r\$"
print -r -- '- 長い文字列'
long() { [[ $1 =~ $2 ]]; print -r -- $? $#MATCH ${#match[1]}; MATCH= match=() }
a=${(l:300000::a:)}
for r in '.*' '^a+$' '^(a|b)*$' '^([a-z],?)*$' '[^,]*,' '(a+)+b' '(a|a)*b' '^(a*)(a*)$'; do long $a $r; done
long "x\"id\": $a}" '"id": (.*)}'; long ${(l:100000::あ:)} '^(あ|い)*$'; ( long $a '^(.*)a$' )
long ${(l:40::a:)}b '^(a*)*\1c$'
w=(w{1..3000}); long "key $w key" '^(.*) (.*) \1$'; long ${(l:12000::a,b:)} '^(.*),(.*),\1$'
print -r -- '- エラー'
for r in '[[:foo:]]' '[a' '(a' 'a{2,1}' 'a{1' '*a' '^*' 'a\' '(a)\2' '[b-a]' 'a{99999}'; do
  e=$( [[ aXb =~ $r ]] 2>&1; print -n $? ); print -r -- "$r" ${e##*regex: }
done
LC_ALL=C; [[ é =~ '^..$' ]]; print bytes=$?; [[ é =~ '[[:alpha:]]' ]]; print alpha=$?
