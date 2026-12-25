# err_return、set -e、always
f() { setopt local_options err_return; false; print never }; f; print r=$?
( set -e; false; print never ); print r=$?
( trap 'print zerr $?' ZERR; false; true )
{ print body; return 3 2>/dev/null } always { print always $TRY_BLOCK_ERROR; TRY_BLOCK_ERROR=0 }
