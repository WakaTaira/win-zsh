# CHLD の trap
n=0; trap '(( n++ ))' CHLD
( exit 1 ) & wait; ( exit 2 ) & wait; (( n >= 2 )) && print chld-ok
