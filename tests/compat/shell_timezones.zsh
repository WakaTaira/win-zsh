# TZ に書く地域名と、POSIX の書式の規則
zmodload zsh/datetime; export TZ
show() { local zone t; for zone in "$@"; do TZ=$zone; for t in 1735689600 1751328000; do strftime "%F %T %z %Z  $zone" $t; done; done }
# 別名、30 分や 45 分の時差、南半球、冬を夏時間として扱う地域を含む
show Europe/Vienna Europe/Dublin Asia/Manila Asia/Kathmandu Australia/Adelaide Australia/Lord_Howe America/Mexico_City
show America/St_Johns America/Havana Pacific/Chatham US/Pacific EST CET Etc/GMT+9 Zulu :Asia/Tokyo
# 切り替えの日を通日で書く。J の付くものは 2 月 29 日を数えない
show EST5EDT,J74/2,J311/2 EST5EDT,59,300
for TZ in EST5EDT,J60/0,J300 EST5EDT,60/0,300 EST5EDT,59/0,300; do for t in 1709182800 1709269199 1709269200 1740805199 1740805200; do strftime -n '%m-%d %T %Z  ' $t; done; print; done
# 負の時刻と、24 時以降の切り替え
for TZ t in America/Nuuk 1806195600 Asia/Jerusalem 1806019200 America/Santiago 1820116800; do strftime "%F %T %Z" $(( t - 1 )); strftime "%F %T %Z  $TZ" $t; done
# 空の TZ と、知らない名前は UTC になる
TZ=; strftime '%F %T %z %Z' 0; TZ=:; strftime '%T %z' 0; TZ=Foo/Bar; strftime '%T %z' 0
# 現地時刻から戻す
for TZ in Europe/Dublin US/Pacific Asia/Kathmandu; do for t in 1735689600 1751328000; do strftime -r '%F %T' "$(strftime '%F %T' $t)"; strftime %s $t; done; done
