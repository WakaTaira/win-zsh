# リンク先の無いリンクの判定
zmodload -m -F zsh/files b:zf_\*; zf_ln -s nowhere dang; : > real; zf_ln -s real good
[[ -e dang ]]; print e=$?; [[ -f dang ]]; print f=$?; [[ -d dang ]]; print d=$?; [[ -s dang ]]; print s=$?; [[ -r dang ]]; print r=$?; [[ -L dang ]]; print L=$?
print broken: *(-@N); print links: *(@N); print follow: *(-.N)
(cat dang) 2>/dev/null; print cat=$?
