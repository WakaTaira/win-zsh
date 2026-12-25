# 数値計算と printf
zmodload zsh/mathfunc; print $(( sin(1) )) $(( 2**62 )) $(( 7 / 2. )) $(( [#16] 255 )) $(( rand48() < 1 )) $(( int(3.7) )) $((0x7fffffffffffffff + 1)) $(( 1e400 ))
printf '%.3f %5d|%-5s|%q\n' 3.14159 42 ab 'a b'; printf '%(%Y)T\n' 0 2>/dev/null; print -f '%s\n' a b; float -F 3 z=1.23456; print $z; integer -i 2 b=10; print $b
