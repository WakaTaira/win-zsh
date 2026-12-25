# リダイレクト元の読み取り位置の共有
print -l 1 2 3 4 5 > n; { read a; sed -n 1p; } < n; { head -1; cat; } < n | wc -l | tr -d ' '
