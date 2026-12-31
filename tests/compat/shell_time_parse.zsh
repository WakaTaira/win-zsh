# strftime -r による日時の読み取りと、1970 年より前や 2106 年より後の表示
zmodload zsh/datetime; export TZ=UTC0
parse() { local v; strftime -rqs v -- "$1" "$2" && print -r -- "$v  $1  $2" || print -r -- "不一致  $1  $2" }
parse '%F %T' '2024-02-03 04:05:06'; parse '%D %R' '02/03/24 04:05'; parse '%c' 'Sat Feb  3 04:05:06 2024'
parse '%s' 1706933106; parse '%Y-%m-%d%n%H' '2024-02-03 04'; parse '%Od/%m/%Y' 03/02/2024
# 月と曜日の名前は、長さと大文字・小文字を問わない
parse '%b %d %H:%M:%S %Y' 'Jun  5 10:20:30 2024'; parse '%d %B %Y' '2 FEBRUARY 2020'; parse '%a, %d %b %Y %T %Z' 'Tue, 14 Nov 2023 22:13:20 GMT'
# 時差は読むだけで、値には反映しない
parse '%d/%b/%Y:%H:%M:%S %z' '10/Oct/2000:13:55:36 -0700'; parse '%FT%T%z' '2023-11-14T22:13:20+0900'; parse '%FT%T%z' '2023-11-14T22:13:20Z'
# 午後と時、世紀と年は、順序を問わない
parse '%Y-%m-%d %I:%M %p' '2024-02-03 04:05 PM'; parse '%Y-%m-%d %I:%M:%S %p' '2023-11-14 12:13:20 AM'; parse '%p %I %F' 'PM 12 2024-02-03'
parse '%C%y' 1905; parse '%y %C' '05 21'
# 通日や週からも日付を決める
parse '%Y %j' '2024 60'; parse '%Y-%j' 2020-032; parse '%Y %U %w' '2024 5 6'; parse '%Y %W %a' '2024 5 Sun'
# 合わない入力
parse '%b' Foo; parse '%m' 13; parse '%F' 2024-02; parse '%z' +9; parse '%P' am; parse '%Q' 1; parse '%s' x
# 書いて読み戻す
for t in 0 951782400 1709164800 2145916799; do
    for f in '%F %T' '%c' '%D %r' '%s' '%Y %j %H %M %S' '%G %d %B %Y, %l:%M:%S %p'; do
        strftime -rqs v -- "$f" "$(strftime $f $t)"; (( v == t )) || print -r -- "戻らない: $f $t $v"
    done
done
for t in -1 -86400 4294967296 5x; do strftime '%F %T' $t; done 2>/dev/null
for d in 1900-01-01 1960-01-01 2150-01-01 9999-12-31; do strftime -rs v %F $d; print -r -- $v $(strftime %F $v); done
# 付属の関数も、月名のある日付を読める
autoload -Uz calendar_scandate; calendar_scandate 'Feb 3, 2020' && print $REPLY
