# Windows が特別扱いする文字を含むファイル名
for n in 'log-12:30.txt' 'q?x' 'star*' 'pipe|x' 'lt<gt>' 'dq"x' $'tab\tx' 'あ:memo'; do
  print -r -- "${(q)n}" > "./$n"; print -r -- "$? $(<"./$n")"
done 2>/dev/null
print -r -- ${(q)$(print -l *(N))}
mkdir 'dir:1'; print in > 'dir:1/f?'; print -r -- */*(.); (cd 'dir:1' && print -r -- ${PWD:t} *)
zmodload zsh/files zsh/stat; zf_ln -s 'log-12:30.txt' 'link:a'; print -r -- "$(<'link:a')"; zstat +link 'link:a'
mv 'log-12:30.txt' 'moved:1'; [[ -e 'log-12:30.txt' ]] || print moved; rm -r -- *:* *\?*; print -r -- ${(q)$(print -l *(N))}
