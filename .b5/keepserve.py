#!/usr/bin/env python3
# keepserve.py DIR PORT TLSPORT [CERTFILE]: serves DIR for keep.html: a cookie that no script can read, a request that is moved, an answer that is packed; for sites.html
# what a page of another site needs (its answers name the asking page's origin), and /saw, whose title names the cookies that came;
# on TLSPORT the same with a certificate nobody vouches for (made here, a copy to CERTFILE): a browser that shows a page from it checks nothing.
# /how says in its title which way the request came; ?set asks for https from now on, ?short for 100 seconds, ?forget takes that back.
# /frames holds two frames of other sites; each puts its name into a Blob in a database of the same name, and says what it finds there when both have.
# /guard names the cookies that came; ?secure sets one for https alone, ?plain tries to stand three beside it. /flood leaves 400 cookies. /turn goes on to /turned, both ask for a moving change.
import gzip, http.server, os, socketserver, ssl, subprocess, sys, tempfile, threading
root,port,tls=sys.argv[1],int(sys.argv[2]),int(sys.argv[3])
class Answer(http.server.SimpleHTTPRequestHandler):
    protocol_version='HTTP/1.1'
    def __init__(self,*a): super().__init__(*a,directory=root)
    def say(self,body,status=200,**heads):
        self.send_response(status)
        for c in getattr(self,'cookies',[]): self.send_header('Set-Cookie',c)
        self.cookies=[]
        for k,v in heads.items(): self.send_header(k.replace('_','-'),v)
        if self.headers.get('Origin'): self.send_header('Access-Control-Allow-Origin',self.headers['Origin']); self.send_header('Access-Control-Allow-Credentials','true')
        self.send_header('Content-Length',str(len(body))); self.send_header('Cache-Control','no-store'); self.end_headers(); self.wfile.write(body)
    def do_GET(self):
        if self.path=='/cookie': return self.say((self.headers.get('Cookie') or '').encode(),Content_Type='text/plain')
        if self.path.startswith('/hop?'): return self.say(b'',302,Location=self.path[5:])
        if self.path.startswith('/how'):
            tls=isinstance(self.connection,ssl.SSLSocket); h={'?set':'max-age=86400; includeSubDomains','?short':'max-age=100','?forget':'max-age=0'}.get(self.path[4:])
            return self.say(('<!doctype html><title>how: %s</title>'%('https' if tls else 'http')).encode(),Content_Type='text/html',**({'Strict_Transport_Security':h} if h else {}))
        if self.path=='/saw':
            n=' '.join(sorted(c.split('=')[0] for c in (self.headers.get('Cookie') or '').split('; ') if c)) or 'nothing'
            return self.say(('<!doctype html><title>saw: %s</title>'%n).encode(),Content_Type='text/html')
        if self.path.startswith('/guard'):
            self.cookies={'?secure':['guard=1; Secure; Domain=strict.test; Path=/; Max-Age=86400'],'?plain':['guard=2; Domain=strict.test; Path=/; Max-Age=86400','guard=3; Path=/; Max-Age=86400','guard=4; Path=/guard; Max-Age=86400']}.get(self.path[6:],[])
            return self.say(('<!doctype html><title>guard: %s</title>'%(self.headers.get('Cookie') or 'nothing')).encode(),Content_Type='text/html')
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
    def do_POST(self):
        sent=self.rfile.read(int(self.headers.get('Content-Length') or 0)).decode()
        if self.path=='/set': self.cookies=sent.split('\n'); return self.say(b'')
        self.say(b'',Set_Cookie='served=thylacine; Max-Age=86400; HttpOnly; Path=/')
    def log_message(self,f,*a): print('SERVED',f%a,flush=True)
class Serve(http.server.ThreadingHTTPServer):
    def server_bind(self): socketserver.TCPServer.server_bind(self); self.server_name,self.server_port=self.server_address # upstream asks for the address's name: seconds
d=tempfile.mkdtemp(); pem=d+'/own.pem'
subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-days','2','-subj','/CN=127.0.0.1','-addext','subjectAltName=IP:127.0.0.1,DNS:strict.test,DNS:*.strict.test','-keyout',d+'/k','-out',d+'/c'],check=True,capture_output=True)
open(pem,'w').write(open(d+'/k').read()+open(d+'/c').read())
if len(sys.argv)>4: open(sys.argv[4],'w').write(open(d+'/c').read())
a=Serve(('127.0.0.1',port),Answer); b=Serve(('127.0.0.1',tls),Answer)
c=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); c.load_cert_chain(pem); b.socket=c.wrap_socket(b.socket,server_side=True)
threading.Thread(target=b.serve_forever,daemon=True).start(); print('SERVING',flush=True); a.serve_forever()
