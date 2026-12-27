#!/usr/bin/env python3
# windowserve.py DIR: the websites of windowtest.sh, one server under several names of this machine (evil.localhost, bank.localhost). It writes "port N" and
# serves DIR's files and:
#   /never      takes the question and never answers      /gone   hangs up without an answer
#   /half?N,MS  after MS sends a page's title and nothing that could be painted, and the rest N seconds later
#   /act?CODE   a page that runs CODE when it is clicked  /closes?MS   one that closes itself
#   /restless   one that loads itself again and again     /late?MS   an answer after a while      /stream   a page that never ends
#   /framed?U   a page with http://U in a frame
#   /cookies    says which cookies came with the question, and gives one that no other site's page may use
#   /sleeper?N  a long page with a field, whose title says where it stands and what is written there     /once?N   a page the first time, and then nothing
#   /form       a form, and its answer       /links      links to open beside the page             /find?q=WORDS   says WORDS
#   /secret?N   for "cat" with the password "right"   /secrets   six frames of it        /leaves     a page that wants its user to stay
# "tls N" is a port where the same is served with a certificate that nobody vouches for.
import base64, http.server, ssl, subprocess, sys, tempfile, threading, time, urllib.parse
PAGE = '<!doctype html><meta charset="utf-8"><title>%s</title><body style="margin:0;background:#eef4ee">'
class Site(http.server.SimpleHTTPRequestHandler):
    protocol_version = 'HTTP/1.0'
    def __init__(self, *a): super().__init__(*a, directory=sys.argv[1])
    def say(self, text, *headers):
        body = text.encode(); self.send_response(200); self.send_header('Content-Type', 'text/html; charset=utf-8'); self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        for h in headers: self.send_header(*h)
        self.end_headers(); self.wfile.write(body)
    def do_GET(self):
        path, _, query = self.path.partition('?')
        if path == '/never': time.sleep(300)
        elif path == '/gone': pass
        elif path == '/half':
            query, _, before = query.partition(','); time.sleep(float(before or 0) / 1000)
            self.send_response(200); self.send_header('Content-Type', 'text/html; charset=utf-8'); self.end_headers()
            self.wfile.write(b'<!doctype html><title>half</title><script>onclick = () => document.title = "clicked unseen"</script>' + b'<!--' + b' ' * 4000 + b'-->'); self.wfile.flush(); time.sleep(float(query)); self.wfile.write(b'<body style="background:#123456">here')
        elif path == '/act': self.say(PAGE % 'ready' + '<script>onclick = () => eval(decodeURIComponent(location.search.slice(1)))</script>')
        elif path == '/restless': self.say(PAGE % 'restless' + '<script>setTimeout(() => location.reload(), 1)</script>')
        elif path == '/late': time.sleep(float(query) / 1000); self.say('<!doctype html><title>late</title><body style="background:#123456">')
        elif path == '/stream': self.send_response(200); self.send_header('Content-Type', 'text/html'); self.end_headers(); self.wfile.write((PAGE % 'stream' + 'here ' * 1000).encode()); self.wfile.flush(); time.sleep(300)
        elif path == '/framed': self.say(PAGE % 'news' + f'<iframe style="border:0;width:800px;height:500px" src="http://{urllib.parse.unquote(query)}"></iframe>')
        elif path == '/closes': self.say(PAGE % 'closes' + '<script>setTimeout(() => window.close(), Number(location.search.slice(1)))</script>')
        elif path == '/cookies': self.say(PAGE % ('cookies: ' + (self.headers.get('Cookie') or 'none')), ('Set-Cookie', 'strict=1; SameSite=Strict; Path=/'))
        elif path == '/find': self.say(PAGE % ('found: ' + urllib.parse.parse_qs(query.replace('+', '%2B')).get('q', ['nothing'])[0].replace('&', '&amp;')))
        elif path == '/sleeper':
            self.say(PAGE % query + '<input id="field" style="position:absolute;left:0;top:0;width:200px;height:30px"><div style="height:4000px"></div>'
                '<script>setInterval(() => { document.title = `${location.search.slice(1)} at ${Math.round(scrollY)} says ${field.value || "-"}`; }, 100)</script>')
        elif path == '/once':
            if query not in seen: seen.add(query); self.say(PAGE % ('once ' + query))
        elif path == '/form': self.say(PAGE % 'form' + '<form method="post" action="' + self.path + '"><input type="submit" style="position:absolute;left:0;top:0;width:200px;height:30px"></form>')
        elif path == '/secret':
            words = base64.b64decode((self.headers.get('Authorization') or 'Basic ').split(' ')[1]).decode()
            if words == 'cat:right': self.say(PAGE % ('secret ' + words.split(':')[0]))
            else:
                body = (PAGE % ('refused ' + (words or 'nobody'))).encode(); self.send_response(401); self.send_header('WWW-Authenticate', 'Basic realm="Your bank%s"' % query)
                self.send_header('Content-Type', 'text/html'); self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)
        elif path == '/secrets': self.say(PAGE % 'secrets' + ''.join(f'<iframe src="/secret?{i}"></iframe>' for i in range(6)))
        elif path == '/stuck': self.say(PAGE % 'stuck' + '<script>onbeforeunload = () => { while (true); }</script>')
        elif path == '/leaves': self.say(PAGE % 'leaves' + '<script>onbeforeunload = event => { event.preventDefault(); return "Your bank says: stay"; }</script>')
        elif path == '/words': # "needle" at five places, two in sight and the last in a frame; the page says where it stands and which keys it got
            self.say(PAGE % 'words' + ''.join(f'<p style="position:absolute;margin:0;left:20px;top:{y}px">a {word} here</p>' for y, word in ((100, 'needle'), (130, 'Needle'), (900, 'needle'), (1700, 'needle')))
                + '<iframe style="position:absolute;border:0;left:20px;top:2500px;height:100px" srcdoc="<p>a needle here"></iframe><div style="height:3400px"></div>'
                '<script>all = ""; onscroll = () => document.title = `at ${Math.round(scrollY / 800)}`; onkeydown = event => document.title = `typed ${all += event.key}`</script>')
        elif path == '/lists': # N options, or a few of every kind; the control stands at the place Y
            query, _, y = query.partition(','); many = ''.join(f'<option>number {n + 1}' for n in range(int(query or 0)))
            self.say(PAGE % 'lists' + f'<select style="position:absolute;left:20px;top:{y or 40}px;width:300px;height:30px" onchange="document.title = `took ${value}`">'
                + (many or '<option>one<option disabled>two<optgroup label="more"><option>three<option>four</optgroup><hr><option>five') + '</select><a style="position:absolute;left:500px;top:40px;width:300px;height:30px" href="/window.html">a link</a>')
        elif path == '/links':
            port = self.server.server_address[1]; style = 'style="position:absolute;left:20px;top:%dpx;width:300px;height:30px"'
            self.say(PAGE % 'links' + f'<a {style % 0} href="data:text/html,<title>bad</title>">data</a><a {style % 40} href="http://bank.localhost:{port}/cookies">bank</a>'
                f'<iframe {style % 80} sandbox="allow-top-navigation" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" target="_top" href="/window.html">out of the box</a>\'></iframe>'
                f'<iframe {style % 120} sandbox="allow-popups" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" href="/window.html">free of the box</a>\'></iframe>'
                f'<iframe {style % 160} sandbox="allow-popups allow-popups-to-escape-sandbox" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" href="/window.html">free as the page</a>\'></iframe>')
        else: super().do_GET()
    def do_POST(self): self.rfile.read(int(self.headers.get('Content-Length') or 0)); counted[self.path] = counted.get(self.path, 0) + 1; self.say(PAGE % ('answer %d' % counted[self.path] if '?' in self.path else 'answer'))
counted = { }
seen = set()
class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    def server_bind(self): self.socket.bind(self.server_address); self.server_address = self.socket.getsockname(); self.server_name = 'localhost'; self.server_port = self.server_address[1]
s = Server(('127.0.0.1', 0), Site); k = tempfile.mkdtemp() + '/k'
subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', k, '-out', k + 'c', '-days', '2', '-subj', '/CN=evil.localhost', '-addext', 'subjectAltName=DNS:evil.localhost'], check=True, stderr=subprocess.DEVNULL)
t = Server(('127.0.0.1', 0), Site); c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); c.load_cert_chain(k + 'c', k); t.socket = c.wrap_socket(t.socket, server_side=True)
threading.Thread(target=t.serve_forever, daemon=True).start(); print('tls', t.server_address[1], flush=True); print('port', s.server_address[1], flush=True); s.serve_forever()
