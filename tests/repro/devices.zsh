# /dev/zero, /dev/full, /dev/random, /dev/urandom が zsh 内と外部プログラムの標準入力で使えることを確認する (python が必要)
zmodload zsh/system
for d in zero full random urandom; do [[ -c /dev/$d ]] || print "$d が無い"; done
sysread -s 4 x < /dev/zero; print -r -- "zero: ${(q)x} (期待 NUL が 4 つ)"
sysread -s 8 x < /dev/urandom; sysread -s 8 y < /dev/urandom; [[ $x != $y ]]; print "urandom: $? (期待 0)"
print x > /dev/zero; print "zero への書き込み: $? (期待 0)"
print x > /dev/full; print "full への書き込み: $? (期待 1、直前に no space left on device)"
python -c 'import sys; d = sys.stdin.buffer.read(3000000); print(len(d), set(d), "(期待 3000000 {0})")' < /dev/zero
python -c 'print("読まずに終わるプログラムも止まらない")' < /dev/urandom
