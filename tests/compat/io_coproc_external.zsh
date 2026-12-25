# 外部プログラムの coproc と、その FD の複製
coproc sed -u 's/^/S:/'
print -p hello; read -t 5 -p x; print "$x"
exec 5>&p 6<&p; coproc :
print -u5 fd; read -t 5 -u6 x; print "$x"; exec 5>&-; wait; print end
