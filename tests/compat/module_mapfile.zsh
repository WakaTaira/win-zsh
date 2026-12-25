# mapfile による作成・読み取り・削除
zmodload zsh/mapfile; mapfile[mf]=$'l1\nl2\n'; cat mf; print ${#mapfile[mf]}; print ${${(f)mapfile[mf]}[2]}; unset 'mapfile[mf]'; [[ -e mf ]] || print gone
