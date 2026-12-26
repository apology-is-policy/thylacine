# errs.py BUILD_OUT: the compiler's errors counted by kind (names left out), each with its first place; then the files that did not compile.
import re, sys, collections
kind=collections.Counter(); first={}; exact=collections.Counter(); bad=set()
for l in open(sys.argv[1], errors='replace'):
    m=re.match(r'(\S+?):(\d+):(\d+): (?:fatal )?error: (.*)', l)
    if m:
        f=re.sub(r'.*/(Source|DerivedSources|usr/include|sysroot|stage)/', r'\1/', m[1]); t=m[4].strip()
        k=re.sub(r"'[^']*'", "'_'", t) if not t.startswith(("no ", "use of undeclared", "unknown type", "'")) else t
        kind[k]+=1; first.setdefault(k, f'{f}:{m[2]}')
    m=re.match(r'FAILED: (?:\[code=\d+\] )?(\S+)', l)
    if m: bad.add(re.sub(r'.*/(?:CMakeFiles/)?([A-Za-z]+)\.dir/', r'\1: ', m[1]))
print(f'ERRORS {sum(kind.values())} of {len(kind)} kinds; {len(bad)} files did not compile')
for k,n in kind.most_common(90): print(f'{n:5} {k[:170]}   ({first[k][:120]})')
for b in sorted(bad)[:120]: print('BAD', b[:150])
