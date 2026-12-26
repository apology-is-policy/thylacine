#!/usr/bin/env python3
# keepserve.py DIR PORT TLSPORT [CERTFILE]: serves DIR for keep.html: a cookie that no script can read, a request that is moved, an answer that is packed; for sites.html
# what a page of another site needs (its answers name the asking page's origin), and /saw, whose title names the cookies that came;
# on TLSPORT the same with a certificate nobody vouches for (made here, a copy to CERTFILE): a browser that shows a page from it checks nothing.
# /how says in its title which way the request came; ?set asks for https from now on, ?short for 100 seconds, ?forget takes that back.
# /frames holds two frames of other sites; each puts its name into a Blob in a database of the same name, and says what it finds there when both have.
# /behind asks for /old, a kept redirect, three times, once out of the cache alone: /new says how often it was asked. /form is sent to /posted, which goes on to /away, which goes back.
# /large is an answer to keep for a day. /lines plants a header line by a cookie and writes one that is not ASCII, /lined says what came of it.
# /crowd?N goes through seventy hosts that all ask for https. /logs leaves a refused cookie behind and writes many: how long is the database's log (its path is KEEPLOG) by then?
# /named leaves cookies that are named like attributes. /socketed says which cookies came with the handshake that /sockets opened, and which of its answer's were kept.
# /part?N is /crowd?N below one name, with longer promises. /cookie?told is asked for by OPTIONS first and names the cookies that came with either.
# /guard names the cookies that came; ?secure sets one for https alone, ?plain tries to stand six beside it; ?mine sets one for other.test, ?foreign tries that from elsewhere. /flood leaves 400 cookies. /turn goes on to /turned, both ask for a moving change.
import base64, gzip, hashlib, http.server, json, os, socketserver, ssl, subprocess, sys, tempfile, threading
root,port,tls=sys.argv[1],int(sys.argv[2]),int(sys.argv[3])
class Answer(http.server.SimpleHTTPRequestHandler):
    protocol_version='HTTP/1.1'; news=posts=0; told=shaken=''
    def __init__(self,*a): super().__init__(*a,directory=root)
    def say(self,body,status=200,**heads):
        self.send_response(status)
        for c in getattr(self,'cookies',[]): self.send_header('Set-Cookie',c)
        self.cookies=[]
        for k,v in heads.items(): self.send_header(k.replace('_','-'),v)
        if self.headers.get('Origin'): self.send_header('Access-Control-Allow-Origin',self.headers['Origin']); self.send_header('Access-Control-Allow-Credentials','true')
        if getattr(self,'near',None): self._headers_buffer.append(f'Set-Cookie:{self.near}\r\n'.encode()); self.near=None # no space behind the colon: that is no error
        if 'Cache_Control' not in heads: self.send_header('Cache-Control','no-store')
        self.send_header('Content-Length',str(len(body))); self.end_headers(); self.wfile.write(body)
    def do_GET(self):
        if self.path=='/cookie?told': return self.say('; '.join(filter(None,[Answer.told,self.headers.get('Cookie')])).encode(),Content_Type='text/plain')
        if self.path=='/agent?asked': return self.say((self.headers.get('User-Agent') or 'none').encode(),Content_Type='text/plain')
        if self.path=='/agent': return self.say(('<!doctype html><title>agent: ...</title><script>fetch("/agent?asked").then(a => a.text()).then(asked => { document.title = "agent: '
            +(self.headers.get('User-Agent') or 'none')+' " + (asked == navigator.userAgent) + " " + asked; });</script>').encode(),Content_Type='text/html')
        if self.path=='/named': return self.say(b'''<!doctype html><title>named: ...</title><script>
for (const line of ["domain=eu; path=/", "path=/away; path=/", "secure=1; path=/", "max-age=0; path=/"]) document.cookie = line;
location.href = "/saw";</script>''',Content_Type='text/html')
        if self.path=='/sockets': return self.say('''<!doctype html><meta charset="utf-8"><title>sockets: ...</title><script>
document.cookie = "script=k\u016f\u0148; Path=/"; const socket = new WebSocket("ws://" + location.host + "/socket"); socket.onopen = socket.onerror = () => { location.href = "/socketed"; };</script>'''.encode(),Content_Type='text/html')
        if self.path=='/socket':
            Answer.shaken=(self.headers.get('Cookie') or 'nothing').encode('latin-1').decode('utf-8','replace')
            self.send_response(101); accept=base64.b64encode(hashlib.sha1((self.headers['Sec-WebSocket-Key']+'258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest()).decode()
            for k,v in (('Upgrade','websocket'),('Connection','Upgrade'),('Sec-WebSocket-Accept',accept),('Set-Cookie','first=1; Path=/'),('Set-Cookie','second=\u017elu\u0165; Path=/'.encode().decode('latin-1'))): self.send_header(k,v)
            self.end_headers(); self.wfile.flush(); self.close_connection=True; self.connection.settimeout(20)
            try: self.rfile.read(1)
            except OSError: pass
            return
        if self.path=='/socketed':
            came=(self.headers.get('Cookie') or 'nothing').encode('latin-1').decode('utf-8','replace')
            return self.say(f'<!doctype html><meta charset="utf-8"><title>sockets: went {Answer.shaken}, then {" ".join(sorted(came.split("; ")))}</title>'.encode(),Content_Type='text/html')
        if self.path=='/cookie': return self.say((self.headers.get('Cookie') or '').encode(),Content_Type='text/plain')
        if self.path.startswith('/hop?'): return self.say(b'',302,Location=self.path[5:])
        if self.path.startswith('/how'):
            safe=isinstance(self.connection,ssl.SSLSocket); h={'?set':'max-age=86400; includeSubDomains','?short':'max-age=100','?forget':'max-age=0'}.get(self.path[4:])
            return self.say(('<!doctype html><title>how: %s</title>'%('https' if safe else 'http')).encode(),Content_Type='text/html',**({'Strict_Transport_Security':h} if h else {}))
        if self.path=='/saw':
            n=' '.join(sorted(c.split('=')[0] for c in (self.headers.get('Cookie') or '').split('; ') if c)) or 'nothing'
            return self.say(('<!doctype html><title>saw: %s</title>'%n).encode(),Content_Type='text/html')
        if self.path.startswith('/guard'):
            self.cookies={'?secure':['guard=1; Secure; Domain=strict.test; Path=/; Max-Age=86400'],'?plain':['guard=2; Domain=strict.test; Path=/; Max-Age=86400','guard=3; Path=/; Max-Age=86400','guard=4; Path=/guard; Max-Age=86400',
                '=guard=5; Domain=strict.test; Path=/guard; Max-Age=86400','=__Host-guard=6; Domain=strict.test; Path=/; Max-Age=86400','__host-guard=7; Domain=strict.test; Path=/; Max-Age=86400'],
                '?mine':['guard=1; Domain=other.test; Path=/; Max-Age=86400'],'?suffix':['own=1; Path=/; Max-Age=86400','asked=1; Domain=github.io; Path=/; Max-Age=86400'],'?customer':['mine=1; Path=/; Max-Age=86400','stolen=1; Domain=github.io; Path=/; Max-Age=86400'],
                '?foreign':['guard=9; Domain=other.test; Path=/; Max-Age=86400','guard=; Domain=.other.test; Path=/; Max-Age=0']}.get(self.path[6:],[])
            return self.say(('<!doctype html><title>guard: %s</title>'%(self.headers.get('Cookie') or 'nothing')).encode(),Content_Type='text/html')
        if self.path=='/large': return self.say(b'0123456789abcdef'*19200,Content_Type='text/plain',Cache_Control='max-age=86400')
        if self.path=='/old': return self.say(b'',301,Location='/new',Cache_Control='max-age=86400')
        if self.path=='/new': Answer.news+=1; return self.say(str(Answer.news).encode(),Content_Type='text/plain')
        if self.path=='/behind': return self.say(b'''<!doctype html><title>behind: ...</title><script>
(async () => { const ask = options => fetch("/old", options).then(answer => answer.text(), () => "refused"); const said = [await ask(), await ask({ cache: "only-if-cached", mode: "same-origin" }), await ask()]; document.title = "behind: " + said.join(", "); })();
</script>''',Content_Type='text/html')
        if self.path=='/form': return self.say(b'<!doctype html><title>form: ...</title><form method="post" action="/posted"><input name="a" value="1"></form><script>onload = () => setTimeout(() => document.forms[0].submit())</script>',Content_Type='text/html')
        if self.path=='/away': return self.say(b'<!doctype html><title>away: ...</title><script>onload = () => setTimeout(() => history.back())</script>',Content_Type='text/html')
        if self.path=='/lines':
            self.cookies=[('server=\u017elu\u0165; Path=/').encode().decode('latin-1'),'legacy=\xfc; Path=/']; self.near='near=1; Path=/'
            return self.say('''<!doctype html><meta charset="utf-8"><title>lines: ...</title><script>document.cookie = "line=1\\r\\nX-Planted: yes; Path=/"; document.cookie = "script=k\u016f\u0148; Path=/"; location.href = "/lined";</script>'''.encode(),Content_Type='text/html')
        if self.path=='/lined':
            came=(self.headers.get('Cookie') or 'nothing').encode('latin-1').decode('utf-8','replace'); planted='a line was planted' if self.headers.get('X-Planted') else 'nothing planted'
            return self.say(f'''<!doctype html><meta charset="utf-8"><title>lined: ...</title><script>const sorted = text => text.split("; ").sort().join(" "); document.title = "lined: {planted}, " + sorted({json.dumps(came)}) + ", script " + sorted(document.cookie);</script>'''.encode(),Content_Type='text/html')
        if self.path.startswith(('/crowd?','/part?')):
            what=self.path[1:].split('?')[0]; n=int(self.path.split('?')[1]); to=f'https://{"h%d" if what=="crowd" else "p%d.part"}.strict.test:{tls}/{what}?{n+1}'%(n+1); heads={'Strict_Transport_Security':'max-age=86400' if what=='crowd' else 'max-age=864000'}
            if n==69: return self.say(f'<!doctype html><title>{what}: done</title>'.encode(),Content_Type='text/html',**heads)
            if n%10<9: return self.say(b'',302,Location=to,**heads)
            return self.say(f'<!doctype html><title>crowd: ...</title><script>onload = () => setTimeout(() => {{ location.href = "{to}" }})</script>'.encode(),Content_Type='text/html',**heads)
        if self.path=='/logs?size': return self.say(str(os.path.getsize(os.environ['KEEPLOG'])).encode(),Content_Type='text/plain')
        if self.path.startswith('/logs?'):
            step=self.path[6:]; self.cookies={'secure':['s=1; Secure; Path=/; Max-Age=86400'],'plain':['s=2; Path=/; Max-Age=86400']}.get(step,[])
            next={'secure':f'http://strict.test:{port}/logs?plain','plain':f'https://strict.test:{tls}/logs?many'}.get(step)
            return self.say((f'<!doctype html><title>logs: ...</title><script>onload = () => setTimeout(() => {{ location.href = "{next}" }})</script>' if next else '''<!doctype html><title>logs: ...</title><script>
(async () => { for (let i = 0; i < 6000; ++i) document.cookie = "w=" + i + "; Max-Age=86400"; const size = Number(await (await fetch("/logs?size")).text()); document.title = "logs: " + (document.cookie.includes("w=5999") ? "" : "cookies lost, ") + (size < 8e6 ? "short" : size + " bytes"); })();
</script>''').encode(),Content_Type='text/html')
        if self.path=='/flood': return self.say(b'<!doctype html><script>for (let i = 0; i < 400; ++i) document.cookie = `f${i}=1; Max-Age=86400`; document.title = "flood: " + (document.cookie.includes("f399=1") ? "done" : "lost")</script>',Content_Type='text/html')
        if self.path=='/turn': return self.say(b'<!doctype html><title>turn: ...</title><style>@view-transition { navigation: auto }</style><script>onload = () => setTimeout(() => { location.href = "/turned" })</script>',Content_Type='text/html')
        if self.path=='/turned': return self.say(b'<!doctype html><title>turned: ...</title><style>@view-transition { navigation: auto }</style><script>addEventListener("pagereveal", event => { document.title = "turned: " + (event.viewTransition ? "moving" : "plain") })</script>',Content_Type='text/html')
        if self.path=='/frames': return self.say(b'''<!doctype html><title>frames: ...</title><script>
const sites = ["one", "two"].map(name => "http://" + name + ".localhost:" + location.port), said = []; let heard = {};
const frames = () => document.querySelectorAll("iframe");
const all = async start => { heard = {}; const done = new Promise(yes => { onmessage = event => { heard[event.origin] = event.data; if (sites.every(site => site in heard)) yes(); }; }); start(); await done; said.push(heard); };
const load = () => { for (const frame of frames()) frame.remove(); for (const site of sites) document.body.append(Object.assign(document.createElement("iframe"), { src: site + "/blobframe" })); };
const tell = step => () => { for (const frame of frames()) frame.contentWindow.postMessage(step, "*"); };
// Loaded anew in between: a page that wrote a Blob still has it, and would not look into the database's file.
onload = async () => { await all(load); await all(tell("write")); await all(load); await all(tell("read")); document.title = "frames: " + sites.map(site => heard[site]).join(" "); };
setTimeout(() => { if (document.title.endsWith("...")) document.title = "frames: not done, " + JSON.stringify(said); }, 20000);
</script><body>''',Content_Type='text/html')
        if self.path=='/worker.js': return self.say(b'onmessage = event => (0, eval)(event.data);',Content_Type='text/javascript')
        if self.path=='/blobframe': return self.say(b'''<!doctype html><script>
const tools = `const asked = request => new Promise((yes, no) => { request.onsuccess = () => yes(request.result); request.onerror = () => no(request.error); });
const opened = (() => { const request = indexedDB.open("frame", 1); request.onupgradeneeded = () => request.result.createObjectStore("blobs"); return asked(request); })();`;
(0, eval)(tools.replace(/const /g, "var "));
// A worker writes and is ended: whoever still holds the Blob it wrote is answered from memory, and not from the database's file.
const writer = `${tools} (async () => { const db = await opened, t = db.transaction("blobs", "readwrite"); t.objectStore("blobs").put(new Blob([location.hostname]), 1); await new Promise((yes, no) => { t.oncomplete = yes; t.onabort = () => no(t.error); }); db.close(); postMessage("written"); })().catch(error => postMessage("wrong: " + error.message));`;
const steps = {
    write: () => new Promise((yes, no) => { const worker = new Worker("/worker.js"); worker.onerror = event => no(new Error(event.message || "a worker's error")); worker.onmessage = event => { worker.terminate(); setTimeout(yes, 300, event.data); }; worker.postMessage(writer); }),
    read: async () => (await asked((await opened).transaction("blobs").objectStore("blobs").get(1))).text(),
};
onmessage = event => steps[event.data]().catch(error => "wrong: " + error.message).then(text => event.source.postMessage(text, "*"));
opened.then(() => "open", error => "wrong: " + error.message).then(text => parent.postMessage(text, "*"));
</script>''',Content_Type='text/html')
        if self.path=='/framed': return self.say(b'<!doctype html><script>parent.postMessage(document.cookie, "*")</script>',Content_Type='text/html')
        if self.path=='/moved': return self.say(b'',302,Location='/packed')
        if self.path=='/packed':
            assert 'gzip' in self.headers.get('Accept-Encoding',''), 'gzip was not asked for'
            return self.say(gzip.compress(b'packed '*2000),Content_Type='text/plain',Content_Encoding='gzip')
        super().do_GET()
    def do_OPTIONS(self):
        Answer.told=self.headers.get('Cookie') or ''
        self.say(b'',Access_Control_Allow_Headers='X-Custom')
    def do_POST(self):
        sent=self.rfile.read(int(self.headers.get('Content-Length') or 0)).decode()
        if self.path=='/posted':
            Answer.posts+=1; return self.say((f'<!doctype html><title>posted: {Answer.posts} times, {sent}</title>' if Answer.posts>1 else '<!doctype html><title>posted: ...</title><script>onload = () => setTimeout(() => { location.href = "/away" })</script>').encode(),Content_Type='text/html')
        if self.path=='/set': self.cookies=sent.split('\n'); return self.say(b'')
        self.say(b'',Set_Cookie='served=thylacine; Max-Age=86400; HttpOnly; Path=/')
    def log_message(self,f,*a): print('SERVED',f%a,flush=True)
class Serve(http.server.ThreadingHTTPServer):
    def server_bind(self): socketserver.TCPServer.server_bind(self); self.server_name,self.server_port=self.server_address # upstream asks for the address's name: seconds
d=tempfile.mkdtemp(); pem=d+'/own.pem'
subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-days','2','-subj','/CN=127.0.0.1','-addext','subjectAltName=IP:127.0.0.1,DNS:strict.test,DNS:*.strict.test,DNS:*.part.strict.test','-keyout',d+'/k','-out',d+'/c'],check=True,capture_output=True)
open(pem,'w').write(open(d+'/k').read()+open(d+'/c').read())
if len(sys.argv)>4: open(sys.argv[4],'w').write(open(d+'/c').read())
a=Serve(('127.0.0.1',port),Answer); b=Serve(('127.0.0.1',tls),Answer)
c=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); c.load_cert_chain(pem); b.socket=c.wrap_socket(b.socket,server_side=True)
threading.Thread(target=b.serve_forever,daemon=True).start(); print('SERVING',flush=True); a.serve_forever()
