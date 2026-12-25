# 冒頭で自分の出力をまるごとログへ流す
exec 3>&1
exec > >(while IFS= read -r l; do print -r -- "[log] $l"; done > out.log) 2>&1
print one; print -u2 two; ls /nonexistent_zz >/dev/null
exec 1>&3 2>&3
sleep 0.5
sed 's/ls:.*/ls-error/' out.log
