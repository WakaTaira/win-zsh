# zsh/files の mkdir -p が、ドライブ名から始まる絶対パスで失敗しないこと。「ok」と表示されれば合格
zmodload -F zsh/files b:zf_mkdir b:zf_rmdir
top=${TMPDIR:-/tmp}; top=${top:A}/winzsh-mkdir-$$
zf_mkdir -p $top/a/b && zf_mkdir -p $top/a/b && [[ -d $top/a/b ]] && ! zf_mkdir $top 2>/dev/null &&
  zf_rmdir $top/a/b $top/a $top && print "ok ($top)" || print ng
