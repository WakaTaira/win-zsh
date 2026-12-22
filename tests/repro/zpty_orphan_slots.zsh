# マスターを閉じる前に kill された子の擬似端末が回収され、枠 (16 個) が尽きないこと。「ok」と表示されれば合格
zmodload zsh/zpty zsh/system
for i in {1..40}; do
  exec {fd}< <(print $sysparams[pid]; zpty p sleep 30 && print ready || print failed; sleep 30)
  read -u $fd pid; read -u $fd state
  kill -KILL $pid; exec {fd}<&-
  [[ $state == ready ]] || { print "ng: $i 回目で確保に失敗"; exit 1 }
done
print ok
