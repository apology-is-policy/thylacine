# addruns.py WINDOWTEST RUNS.ADD: a copy of the test for this job alone: the ends are runs of their own, over https with the list of their own, and "held" ones with the holder
import sys
p, add = sys.argv[1:3]; s = open(p).read()
def one(a, b):
    global s
    assert s.count(a) == 1, (s.count(a), a)
    s = s.replace(a, b)
one('    local name=$1 r=0; case $name in ', '    local name=$1 r=0; case $name in *-held-*) export LD_PRELOAD=$HOLD;; esac; case $name in ')
one('case $name in saves-secure|saves-chunked-secure) export -p', 'case $name in saves-secure|saves-chunked-secure|exit-tls*) export -p')
one('\ntile() {\n', '\n' + open(add).read() + '\ntile() {\n')
open(p, 'w').write(s)
