# zmv と zargs
autoload -Uz zargs zmv
touch f{1..5}.txt; zmv -Q '(*).txt(.)' '$1.md'; print -l *.md
print -l {1..10} | xargs -P4 -n1 echo | sort -n | tr '\n' ' '; print
zargs -P 4 -n 1 -- {1..8} -- print | sort | tr '\n' ' '; print
