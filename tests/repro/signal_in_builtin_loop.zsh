# 外部コマンドを一切呼ばないループの最中でも、シグナルと trap が処理されることを確認する
zmodload zsh/zselect
# (背景ジョブの SIGINT は、ジョブ制御が無効なら POSIX の規定で無視されるため対象にしない)
# HUP は zsh 自身のハンドラが status 1 で終了させる (本家と同じ)
for sig in TERM HUP USR2; do
  ( while :; do :; done ) & pid=$!
  zselect -t 20; kill -$sig $pid; wait $pid; print "$sig: $? (期待 ${${(M)sig:#HUP}:+1}${${sig:#HUP}:+$(( 128 + ${signals[(i)$sig]} - 1 ))})"
done
( trap 'print trapped; exit 7' USR1; integer i; while (( ++i )); do :; done ) & pid=$!
zselect -t 20; kill -USR1 $pid; wait $pid; print "USR1 trap: $? (期待 7)"
