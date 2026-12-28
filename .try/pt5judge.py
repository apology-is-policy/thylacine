# reads out.txt of psloop.sh over a kernel of pt5_tree.py: how near the turns come to the judge's two bounds (5 ms at least from the turn before to the one behind, 8 ms at most seen running)
import collections,re
R=re.compile(r'(\d+) \[measure\] (fair|UNFAIR|IDLE) (\d+) PREEMPT\((.*?); us, and of them running:((?: (?:a|b|boot) \d+/\d+)+)\)')
n=collections.Counter(); turns=collections.Counter(); ends=collections.Counter(); short=[]; long=[]; bad=[]; stood=0
for l in open('out.txt',errors='replace'):
    m=R.match(l)
    if m:
        n[m[2]]+=1; t=[(w,int(x),int(y)) for w,x,y in re.findall(r' (a|b|boot) (\d+)/(\d+)',m[5])]
        turns[''.join(w[-1] for w,_,_ in t)]+=1
        long.append((max(y for _,_,y in t),l.strip()[:300])); inner=t[1:-1]
        if inner: short.append((min(x for _,x,_ in inner),l.strip()[:300]))
        stood+=any(x-y>1000 for _,x,y in t)
        if m[2]!='fair': bad.append(l.strip()[:400])
    elif '[measure]' in l: n['not read']+=1
    elif 'EXTINCTION' in l: ends[l.split(' ',1)[1].strip()[:80]]+=1
print('SUMMARY',dict(n),'rounds in which the CPU stood a tick or more:',stood); print('SUMMARY orders:',dict(turns.most_common(6))); print('SUMMARY ends:',dict(ends))
for v,l in sorted(short)[:3]: print('SUMMARY shortest',v,l)
for v,l in sorted(long,reverse=True)[:3]: print('SUMMARY longest run',v,l)
for l in bad[:12]: print('SUMMARY bad:',l)
