# 5MB のコマンド置換
x=$(head -c 5000000 /dev/zero | tr '\0' a); print $#x
y=$(repeat 20000 print line); print ${#${(f)y}}
