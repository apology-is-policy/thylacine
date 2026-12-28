import collections,re
first,rest=collections.Counter(),collections.Counter(); red=[]; ends=collections.Counter()
def bucket(a,b):
    x=max(a,b)/max(1,min(a,b)); return next((f'under {k}x' for k in (2,3,5,10) if x<k),'10x and more')
for l in open('out.txt',errors='replace'):
    m=re.match(r'(\d+) \[measure\] (\d+) counts (\d+) (\d+) ',l)
    if m:
        k=bucket(int(m[3]),int(m[4])); (first if m[2]=='0' else rest)[k]+=1
        if k not in('under 2x','under 3x'): red.append(l.strip())
    elif 'EXTINCTION' in l: ends[l.split(' ',1)[1].strip()[:80]]+=1
print('SUMMARY first round of a boot:',dict(first)); print('SUMMARY the 40 behind it:',dict(rest)); print('SUMMARY ends:',dict(ends))
for l in red[:40]: print('SUMMARY uneven:',l)
print('::group::traces'); print(''.join(l for l in open('out.txt',errors='replace') if '[trace]' in l)[:900000]); print('::endgroup::')
