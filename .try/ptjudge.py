# reads out.txt of psloop.sh over a kernel of pt_tree.py
import collections,re
R=re.compile(r'(\d+) \[measure\] (fair|UNFAIR) (\d+) PREEMPT\(ran us (\d+)/(\d+) turns (\d+)/(\d+) gap us (\d+)/(\d+) counts (\d+)/(\d+)\)')
n=collections.Counter(); diff=collections.Counter(); turns=collections.Counter(); worst=[]; ends=collections.Counter()
for l in open('out.txt',errors='replace'):
    m=R.match(l)
    if m:
        b,r,x,y,tx,ty,gx,gy,cx,cy=int(m[1]),*map(int,m.groups()[2:]); d=abs(x-y); k=max(cx,cy)/max(1,min(cx,cy))
        n[m[2]]+=1; diff[f'{d//1000} ms']+=1; turns[(tx,ty)]+=1; n['counts 3x and more']+=k>=3; n['gap over 1 ms']+=max(gx,gy)>1000
        worst.append((d-max(gx,gy),l.strip()[:200],m[2]))
    elif '[measure]' in l: n['not read']+=1
    elif 'EXTINCTION' in l: ends[l.split(' ',1)[1].strip()[:80]]+=1
print('SUMMARY',dict(n)); print('SUMMARY difference:',dict(sorted(diff.items(),key=lambda x:int(x[0].split()[0])))); print('SUMMARY turns:',dict(turns.most_common(8))); print('SUMMARY ends:',dict(ends))
for d,l,v in sorted(worst,reverse=True)[:4]: print('SUMMARY nearest:',l)
for d,l,v in worst:
    if v=='UNFAIR': print('SUMMARY unfair:',l)
