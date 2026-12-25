# 無視した SIGHUP の扱い。zsh は POSIX_TRAPS を付けたときだけ、無視の設定を子へ引き継ぐ
try() {
  sleep 5 & p=$!
  sleep 0.7; kill -HUP $p; sleep 0.3
  kill $p 2>/dev/null; wait $p 2>/dev/null; print st=$?
}
trap '' HUP
try
setopt posixtraps
try
( sleep 0.7; print sub:alive ) & p=$!; sleep 0.3; kill -HUP $p; wait $p; print st=$?
