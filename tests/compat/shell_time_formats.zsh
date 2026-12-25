# 時刻の書式とタイムゾーン
TIMEFMT='%J|%U|%S|%P|%M|%F'; { time ( : ) } 2>&1 | awk -F'|' '{print NF}'
zmodload zsh/datetime; strftime '%Y-%m-%d %H:%M:%S %j %a %b' 86400; strftime -r '%Y-%m-%d' 2020-02-29; strftime '%s %N' 5 7 2>&1; print ${(%):-%D{%Y}} | grep -c 20
TZ=Asia/Tokyo strftime '%H %Z' 0; TZ=America/New_York strftime '%H %Z' 1720000000
