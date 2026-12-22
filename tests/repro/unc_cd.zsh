# ネットワーク上のパスへ cd できることを確認する (管理共有 //localhost/c$ が使える環境で実行する)
r='//localhost/c$'
cd $r/Windows/System32 && print -r -- "$PWD (期待 $r/Windows/System32)"
cd ..; print -r -- "$PWD (期待 $r/Windows)"
cd ../../..; print -r -- "$PWD (期待 $r/)"
cd /; print -r -- "$PWD (期待 C:/)"
cd //; print -r -- "$PWD (期待 C:/)"
