# strftime とプロンプトの %D で使う、修飾と幅の指定
zmodload zsh/datetime; export TZ=UTC0
show() { local f; for f in "$@"; do print -rn -- "$f [$(strftime $f 1700000000)]  "; done; print }
# 詰め方
show %-I %-j %-V %-U '%-I:%M %p' %_H %_d %_m %_j %-d %-H %0e %0k %-e
# 大文字と小文字
show %^a %^B '%#a' '%#B' '%#Z' '%#p' %^P %^c %^x
# 幅。文字列は空白で詰め、0 を付けると 0 で詰める
show %03d %10Y %010s %_10Y %10a %^10b %010A %012F %12T %_3OM
# 知らない指定は、そのまま表示する
show %_Q %^Q
# 1 桁の時刻と日付
TZ=UTC-9; for f in %-I %_I %0k %-M %_M %_S %l %-j; do print -rn -- "$f [$(strftime $f 1704067329)]  "; done; print
print -rP -- '%D{%_H|%^a}' | grep -Ec '^[ 0-9][0-9]\|[A-Z]{3}$'
