# プロセス置換を外部プログラムへ渡す確認。引数: 試すプログラムのあるディレクトリ (Git の usr/bin など)
# 期待値: bad=0。属性確認のために何度も開閉するプログラム (sort, wc) を含む。
# tee >(...) は対象外: NPFS は既存ファイルの切り詰め (TRUNCATE_EXISTING 等) を拒否するため、MSYS 製と Rust 製の tee は失敗する。
b=${1:?ディレクトリを指定すること}
integer n bad=0
check() { [[ $2 == $3 || $2 == ${~3} ]] || { print -r -- "NG $1: ${(q)2}"; (( bad++ )) } }
repeat ${2:-10}; do
  check cat   "$($b/cat <(print a) <(print b))" $'a\nb'
  check sort  "$($b/sort <(print b; print a))" $'a\nb'
  check wc    "$($b/wc -l < <(print a; print b))" '*2*'
  check wc2   "$($b/wc -l <(print a; print b))" '*2*'
  check diff  "$($b/diff <(print a) <(print b))" $'1c1\n< a\n---\n> b'
  check paste "$($b/paste <(print a) <(print b))" $'a\tb'
  check head  "$($b/head -n 1 <(print a; print b))" a
  check grep  "$($b/grep b <(print a; print b))" b
  check read  "$(while read x; do print -n $x; done < <(print a; print b))" ab
  check big   "$($b/wc -c <(repeat 30000 print 0123456789))" '*330000*'
done
print "bad=$bad"
