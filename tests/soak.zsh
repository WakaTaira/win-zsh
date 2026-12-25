# tests/soak.py が動かす負荷。標準入力から 1 行受け取るたびに全部を 1 回ずつ行い、「done」を返す。
# 止まった場所が分かるよう、各負荷の前に「at <名前>」を出力する。
# どの負荷も、終わった時点で子・FD・ファイルを残さない。結果が違えば「fail <名前> <内容>」を出力する。
zmodload zsh/system zsh/zselect zsh/net/tcp zsh/net/socket zsh/zpty zsh/win/watch zsh/win/tools
zmodload -F zsh/files b:zf_rm b:zf_mkdir
sys=$SYSTEMROOT/System32

expect() { [[ $2 == $3 ]] || print -r -- "fail $1 期待=${(q)3} 実際=${(q)2}" }

load_fork() {
  local out
  (exit 3); expect fork $? 3
  out=$( (print a; (print b)); print $(print c) ); expect fork_nested "${(j: :)${(f)out}}" 'a b c'
}

load_pipe() {
  local n
  print -l {1..3000} | while read -r n; do print -r -- $n; done | { local s=0; while read -r n; do (( s += n )); done; expect pipe $s 4501500 }
  n=$(print -rn -- ${(l:200000::x:)}); expect pipe_large $#n 200000
  read -r n <<< heredoc; expect pipe_here $n heredoc
}

load_external() {
  $sys/cmd.exe /d /c 'exit 7'; expect external $? 7
  expect external_pipe "$(print -l b a c | $sys/findstr.exe a | $sys/findstr.exe a)" a
  $sys/cmd.exe /d /c 'echo x' > ext.txt; expect external_file "$(<ext.txt)" x
  zsh -fc 'print -r -- $1; exit 5' nested arg > nested.txt; expect nested "$? $(<nested.txt)" '5 arg'
  no-such-command 2>/dev/null; expect external_missing $? 127
}

load_signal() {
  local got=0 pid
  trap '(( got++ ))' USR1
  ( kill -USR1 $PPID_SHELL ) &
  while (( ! got )); do zselect -t 1; done
  wait; trap - USR1
  zselect -t 6000 & pid=$!; kill $pid; wait $pid; expect signal_term $? 143
  ( while :; do :; done ) & pid=$!; kill -KILL $pid; wait $pid; expect signal_kill $? 137
  $sys/ping.exe -n 60 127.0.0.1 >/dev/null & pid=$!; zselect -t 5; kill $pid; wait $pid; expect signal_external $? 143
  ( trap 'exit 9' TERM; print up > up.txt; zselect -t 6000 ) & pid=$!
  until [[ -s up.txt ]]; do zselect -t 1; done
  kill -STOP $pid; kill -CONT $pid; kill $pid; wait $pid; expect signal_trap $? 9
  zf_rm -f up.txt
}

load_jobs() {
  local i pids=()
  for i in {1..12}; do (exit $i) & pids+=$!; done
  for i in {1..12}; do wait $pids[i]; expect jobs $? $i; done
  ( (print -n gone > orphan.txt) &! ); until [[ -s orphan.txt ]]; do zselect -t 1; done; zf_rm orphan.txt
}

load_procsubst() {
  local a b
  read -r a < <(print in); expect procsubst_in $a in
  paste_() { local x y; read -r x < $1; read -r y < $2; print $x$y }; expect procsubst_two "$(paste_ <(print 1) <(print 2))" 12
  : > sub.txt; print out | tee >(read -r b; print $b > sub.txt) >/dev/null
  until [[ -s sub.txt ]]; do zselect -t 1; done; expect procsubst_out "$(<sub.txt)" out
  : <(print unread)
}

load_coproc() {
  local x pid
  coproc while read -r x; do print -r -- "<$x>"; done
  pid=$!; print -p hello; read -p x; expect coproc $x '<hello>'
  # coproc は自分への書き込み側も持つため、新しい coproc に替えても EOF にならない (Linux でも同じ)
  coproc :; kill $pid; wait 2>/dev/null
}

load_socket() {
  local l c s x
  ztcp -l $PORT || { print "fail socket listen"; return }; l=$REPLY
  ztcp 127.0.0.1 $PORT; c=$REPLY; ztcp -a $l; s=$REPLY
  print -u $c ping; read -u $s x; expect socket $x ping
  ( print -u $s from-child ); read -u $c x; expect socket_fork $x from-child
  ztcp -c $c; ztcp -c $s; ztcp -c $l
  zf_rm -f sock; zsocket -l sock; l=$REPLY; zsocket sock; c=$REPLY; zsocket -a $l; s=$REPLY
  print -u $s unix; read -u $c x; expect socket_unix $x unix
  exec {c}>&- {s}>&- {l}>&-; zf_rm -f sock
}

load_files() {
  local fd lock i
  for i in {1..50}; do print $i > f.$i; done
  local -a all=(f.*(N)); expect files $#all 50; zf_rm f.*
  : > lock; zsystem flock -f lock lock; ( zsystem flock -t 0 lock 2>/dev/null ); expect flock $? 1; zsystem flock -u $lock
  exec {fd}< lock; exec {fd}<&-
}

load_zpty() {
  local x
  zpty p 'read x; print got:$x'; zpty -w p hi; zpty -r p x '*got:hi*'; [[ $x == *got:hi* ]] || print "fail zpty ${(q)x}"
  zpty -d p
}

load_watch() {
  local fd
  zf_mkdir -p w; zfswatch -v fd w; : > w/a; zfswatch -t 10 -u $fd; expect watch "$? ${reply[1]}" '0 create'
  zfswatch -c $fd; zf_rm w/a
}

PPID_SHELL=$$
loads=(${(ok)functions[(I)load_*]})
[[ -n $ONLY ]] && loads=(load_${^=ONLY})
while read -r line && [[ $line == go ]]; do
  for load in $loads; do
    print at ${load#load_}
    $load
    [[ $PWD == $HOME ]] || cd $HOME
  done
  expect jobs_left "${#jobstates}" 0
  print done
done
print bye
