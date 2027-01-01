# addruns.py WINDOWTEST RUNS.ADD: a copy of the test for this job alone: the ends are runs of their own, over https with the list of their own, the "held" ones with the holder in /etc/ld.so.preload, which the job puts there
import sys
p, add = sys.argv[1:3]; s = open(p).read()
def one(a, b):
    global s
    assert s.count(a) == 1, (s.count(a), a)
    s = s.replace(a, b)
one('case $name in saves-secure|saves-chunked-secure) export -p', 'case $name in saves-secure|saves-chunked-secure|exit-tls*) export -p')
one('\ntile() {\n', '\n' + open(add).read() + '\ntile() {\n')
open(p, 'w').write(s)
