# FD 3 以降をネイティブ製プログラムへ渡す
PY=${commands[python]:-${commands[python3]}}; [[ -n $PY ]] || PY=
print data > in; exec 7<in 8>out
if [[ -n $PY ]]; then $PY -c 'import os; os.write(8, os.read(7,99).upper())'; else sh -c 'tr a-z A-Z <&7 >&8'; fi
exec 7<&- 8>&-; cat out
