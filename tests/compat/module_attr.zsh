# zsh/attr による拡張属性の設定・読み取り・一覧・削除
zmodload zsh/attr || exit; zmodload -F zsh/files b:zf_ln; zmodload -F zsh/stat b:zstat
failing() { local e; e=$("$@" 2>&1); print -r -- $? ${e##*zsh:} }
print body > f; touch -d '2020-01-02 03:04:05' f; mkdir d; zf_ln -s f link; print -n x > a
zlistattr f; print empty=$?
zsetattr f user.b $'値 😀\0end'; zsetattr f user.a one; zsetattr d user.dir folder; zsetattr a user.x short
zgetattr f user.b v; print -r -- ${(q)v} $#v; zgetattr f user.a; zgetattr d user.dir; zgetattr a user.x
zlistattr f names; print -r -- ${(o)names}; print "$(<f)" $(zstat -F %F +mtime f)
zsetattr f user.a 1; zgetattr f user.a
( zsetattr link user.via 子; zgetattr f user.via ); zlistattr -h link; print link=$?
zsetattr f user.none ''; zgetattr f user.none v; print -r -- $? ${+v}
zdelattr f user.a user.via user.none; zlistattr f; zdelattr f user.b; zlistattr f
failing zgetattr f user.a; failing zdelattr f user.a; failing zgetattr missing user.a; failing zsetattr missing user.a x
ls
# 末尾の「.」と空白は名前の一部である。長い名前も、パスの長さによらず使える
print x > g; zsetattr g user.memo. dot; zsetattr g 'user.memo ' space; zsetattr g user.memo plain
zgetattr g user.memo.; zgetattr g 'user.memo '; zdelattr g user.memo.; zgetattr g user.memo; failing zgetattr g user.memo.
long=user.${(l:240::n:)}; zsetattr g $long 長い; zgetattr g $long; zdelattr g $long 'user.memo '; zlistattr g
# -h を付けても、末尾に / のあるフォルダを扱える。リンクに / を付けると、指す先を表す
zf_ln -s d dirlink; zsetattr -h d/ user.slash own; zsetattr -h dirlink/ user.link through
zlistattr -h d/ names; print -r -- ${(o)names}; zlistattr -h dirlink; zgetattr -h d/ user.link; zdelattr -h d/ user.slash; zgetattr d user.link
