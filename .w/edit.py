# edit.py DIR: measures-beside says when each of the forty saves was done and when the neighbour asked and was answered, in ms since the forty were told to begin
import sys
d=sys.argv[1]; s=open(d+'/walktest.sh').read(); i=s.index('run measures-beside <<STEPS'); j=s.index('\nSTEPS\n',i); w=s[i:j]
def one(a,b):
    global w
    assert w.count(a)==1,(w.count(a),a); w=w.replace(a,b)
one("else if(++over===40) end('forty saved');","else { times.push(Date.now()-t0); if(++over===40) end('saves '+times.sort((a,b)=>a-b).join(' ')); }")
one("js!=for(const f of document.querySelectorAll('iframe')) f.contentWindow.postMessage('measure','*')","js!=window.times=[]; window.t0=Date.now(); localStorage.t0=t0; for(const f of document.querySelectorAll('iframe')) f.contentWindow.postMessage('measure','*')")
one("const start=performance.now(), value=await (await neighbor.match('/part')).text(); document.title=value+(performance.now()-start<2000?' in time':' late');","const start=Date.now(), value=await (await neighbor.match('/part')).text(); document.title=value+' asked '+start+' waited '+(Date.now()-start);")
one("document.title='forty opened'","document.title='forty opened'")
w=w.replace("window.finished=new Promise(","window.finished=new Promise(",1)
w+="\njs=document.title='began '+t0 => x"
open(d+'/walktest.sh','w').write(s[:i]+w+s[j:])
