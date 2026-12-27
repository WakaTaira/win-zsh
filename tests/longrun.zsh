#!/usr/bin/env zsh
# 長時間の負荷検査 (tests/soak.py) を裏で動かし、終わった後も待機して、ログオフとシャットダウンの通知を記録する。
#
# 使い方:
#   zsh.exe --headless tests/longrun.zsh [24h]
#
# 結果は build/longrun/ に残る。
#   events.log   開始・検査の終わり・受け取ったシグナル・後始末の時刻
#   soak.log     負荷検査の結果 (最後の行が「失敗 0 件」なら合格)
#   soak.csv     ハンドル数とメモリの推移
# シャットダウンした後に events.log を見て、シグナルの行と cleanup の行があれば、後始末が動いている。
# 途中で止めるには kill -TERM <events.log にある PID> を実行する。
emulate -R zsh
zmodload zsh/datetime

root=${0:A:h:h}
out=$root/build/longrun
mkdir -p $out/bin || exit 1
# 動かしている間もビルドできるよう、写しを使う
cp -f $root/build/bin/zsh.exe $out/bin/zsh.exe || exit 1

note() { print -r -- "$(strftime '%F %T' $EPOCHSECONDS) $*" >> $out/events.log }

# 後始末。外部コマンドも、OS に終わらせられる前に動くことを確かめる
cleanup() {
    trap '' HUP TERM INT
    note "$1: received $2"
    cmd.exe /c exit 0 && note "$1: cleanup (external command ran)"
    note "$1: cleanup done"
    exit 0
}

note "main: start pid=$$ time=${1:-24h}"
(
    for s in HUP TERM INT; do trap "cleanup subshell $s" $s; done
    while :; do sleep 60 & wait $!; done
) &
child=$!
for s in HUP TERM INT; do trap "kill -TERM $child; [[ -n \$soak ]] && kill -TERM \$soak; cleanup main $s" $s; done

PYTHONUTF8=1 WINZSH_LISTEN_ADDRESS=127.0.0.1 \
    python $root/tests/soak.py $out/bin/zsh.exe --time ${1:-24h} --csv $out/soak.csv > $out/soak.log 2>&1 &
soak=$!
wait $soak
note "main: soak ended status=$? $(tail -n 1 $out/soak.log)"
soak=
while :; do sleep 60 & wait $!; done
