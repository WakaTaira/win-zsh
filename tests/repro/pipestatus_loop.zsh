# 回帰確認用: ジョブ制御ありの多段パイプラインを繰り返しても停止せず、$pipestatus が正しいことを確かめる
setopt monitor
repeat 200; do
  (return 2 | return 1 | while true; do false; break; done; print "${pipestatus[@]}")
done | sort | uniq -c
