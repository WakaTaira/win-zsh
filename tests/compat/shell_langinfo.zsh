# zsh/langinfo の日時の書式と、はい・いいえの判定
zmodload zsh/langinfo zsh/datetime; export TZ=UTC0
for name in D_T_FMT D_FMT T_FMT T_FMT_AMPM YESEXPR NOEXPR CRNCYSTR DAY_1 ABDAY_7 MON_12 ABMON_1 AM_STR RADIXCHAR; do print -r -- "$name [$langinfo[$name]]"; done
for pair in D_T_FMT:%c D_FMT:%x T_FMT:%X T_FMT_AMPM:%r; do
    [[ $(strftime $langinfo[${pair%:*}] 86399) == $(strftime ${pair#*:} 86399) ]] || print -r -- "一致しない: $pair"
done
for answer in yes No ''; do [[ $answer =~ $langinfo[YESEXPR] ]]; print -rn -- "$? "; [[ $answer =~ $langinfo[NOEXPR] ]]; print $?; done
