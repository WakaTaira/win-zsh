# シンボリックリンクとハードリンク
zmodload -m -F zsh/files b:zf_\*; zmodload -F zsh/stat b:zstat
zf_mkdir -p real/sub; : > real/f; zf_ln -s real ln; print ln=$?; zf_ln -s nowhere dang; zf_ln -s ln/f viaf
print -r -- ln(:A:t) viaf(:A:t); print dang(@); [[ -L dang && ! -e dang ]] && print dangling
print rec: **/*(N); print rec3: ***/*(N)
zstat -L +link ln; ( cd ln; print ${PWD:t}; pwd -P | sed 's#.*/##' ); ( setopt chase_links; cd ln; print ${PWD:t} )
zf_ln real/f hard; print x > hard; print "$(<real/f)"; [[ real/f -ef hard ]] && print same; zstat +nlink hard
zf_rm ln; [[ -e real/f ]] && print target-kept; zf_rm -r real; print gone=$?
