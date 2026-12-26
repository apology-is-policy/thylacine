#!/usr/bin/env python3
# keepserve.py DIR PORT TLSPORT: serves DIR for keep.html: a cookie that no script can read, a request that is moved, an answer that is packed;
# on TLSPORT the same with a certificate nobody vouches for (made here): a browser that shows a page from it checks nothing.
import gzip, http.server, os, ssl, subprocess, sys, tempfile, threading
root,port,tls=sys.argv[1],int(sys.argv[2]),int(sys.argv[3])
class Answer(http.server.SimpleHTTPRequestHandler):
    protocol_version='HTTP/1.1'
    def __init__(self,*a): super().__init__(*a,directory=root)
    def say(self,body,status=200,**heads):
        self.send_response(status)
        for k,v in heads.items(): self.send_header(k.replace('_','-'),v)
        self.send_header('Content-Length',str(len(body))); self.send_header('Cache-Control','no-store'); self.end_headers(); self.wfile.write(body)
    def do_GET(self):
        if self.path=='/cookie': return self.say((self.headers.get('Cookie') or '').encode(),Content_Type='text/plain')
        if self.path=='/moved': return self.say(b'',302,Location='/packed')
        if self.path=='/packed':
            assert 'gzip' in self.headers.get('Accept-Encoding',''), 'gzip was not asked for'
            return self.say(gzip.compress(b'packed '*2000),Content_Type='text/plain',Content_Encoding='gzip')
        super().do_GET()
    def do_POST(self):
        self.rfile.read(int(self.headers.get('Content-Length') or 0)); self.say(b'',Set_Cookie='served=thylacine; Max-Age=86400; HttpOnly; Path=/')
    def log_message(self,f,*a): print('SERVED',f%a,flush=True)
d=tempfile.mkdtemp(); pem=d+'/own.pem'
subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-days','2','-subj','/CN=127.0.0.1','-addext','subjectAltName=IP:127.0.0.1','-keyout',d+'/k','-out',d+'/c'],check=True,capture_output=True)
open(pem,'w').write(open(d+'/k').read()+open(d+'/c').read())
a=http.server.ThreadingHTTPServer(('127.0.0.1',port),Answer); b=http.server.ThreadingHTTPServer(('127.0.0.1',tls),Answer)
c=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); c.load_cert_chain(pem); b.socket=c.wrap_socket(b.socket,server_side=True)
threading.Thread(target=b.serve_forever,daemon=True).start(); print('SERVING',flush=True); a.serve_forever()
