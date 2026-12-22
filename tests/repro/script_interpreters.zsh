# Unix の置き場所を書いたシバンと .ps1 が動くことを確認する (python, bash または git, PowerShell が必要)
d=${TMPPREFIX:-/tmp/zsh}.interp.$$; mkdir -p $d; cd $d
print -l '#!/bin/bash' 'echo "bash [$1] (期待 [a b])"; exit 4' > b.sh
print -l '#!/usr/bin/python' 'import sys; print("python", sys.argv[1:], "(期待 a b)")' > p
print -l '#!/usr/bin/env -S python -B' 'import sys; print("env -S", sys.flags.dont_write_bytecode, "(期待 1)")' > e
print -l 'param($x) "ps1 [$x] (期待 [a b])"; exit 7' > t.ps1
print -l '#!/no/such/interpreter' > bad
./b.sh "a b"; print "$? (期待 4)"
./p "a b"; ./e
./t.ps1 "a b"; print "$? (期待 7)"
./bad; print "$? (期待 127、直前に bad interpreter)"
cd ..; rm -rf $d
