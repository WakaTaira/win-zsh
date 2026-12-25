# disown した子を wait が待たない
sleep 1 &!
print jobs=${#jobstates}; wait; print waited
sleep 1 & disown; jobs; print end
