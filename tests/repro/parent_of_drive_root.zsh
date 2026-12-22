# 「/ に着くまで親をたどる」定番の繰り返しが、ドライブ直下や UNC パスでも終わること。「ok」と表示されれば合格
for dir in C:/Windows/System32 C:/ //server/share/dir /tmp; do
  integer steps=0
  while [[ $dir != / ]]; do
    dir=${dir:h}
    (( ++steps < 20 )) || { print "ng: $dir で止まらない"; exit 1 }
  done
done
[[ ${:-C:/a} != C:/a || ${${:-C:/a}:h} != C:/ ]] && { print ng; exit 1 }
print ok
