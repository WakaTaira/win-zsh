# 各種のシバン
print '#!/usr/bin/env zsh\nprint z $1' > s1; print '#!/bin/sh\necho sh $1' > s2; print 'echo noshebang $1' > s3; print -n '#!/usr/bin/env -S sh -c "echo envS"' > s4; chmod +x s*
./s1 a; ./s2 b; ./s3 c; print st=$?; ./s4 2>/dev/null; print st=$?
print -n '#! /bin/sh -x\necho y' > s5; chmod +x s5; ./s5 2>&1
