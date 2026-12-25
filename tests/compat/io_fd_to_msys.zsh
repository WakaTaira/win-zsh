# FD 3 以降を MSYS 製プログラムへ渡す
exec 4>of; print a >&4; ( print b >&4 ); sh -c 'echo c >&4'; print d >&4; exec 4>&-; cat of
