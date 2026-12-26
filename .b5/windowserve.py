#!/usr/bin/env python3
# windowserve.py DIR: the websites of windowtest.sh, one server under several names of this machine (evil.localhost, bank.localhost). It writes "port N" and
# serves DIR's files and:
#   /never      takes the question and never answers      /gone   hangs up without an answer
#   /half?N     sends a page's title and nothing that could be painted, and the rest N seconds later
#   /act?CODE   a page that runs CODE when it is clicked  /closes?MS   one that closes itself
#   /restless   one that loads itself again and again     /late?MS   an answer after a while      /stream   a page that never ends
#   /framed?U   a page with http://U in a frame
#   /cookies    says which cookies came with the question, and gives one that no other site's page may use
#   /sleeper?N  a long page with a field, whose title says where it stands and what is written there     /once?N   a page the first time, and then nothing
#   /form       a form, and its answer       /links      links to open beside the page             /find?q=WORDS   says WORDS
import http.server, sys, time, urllib.parse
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
            self.send_response(200); self.send_header('Content-Type', 'text/html; charset=utf-8'); self.end_headers()
            self.wfile.write(b'<!doctype html><title>half</title><script>onclick = () => document.title = "clicked unseen"</script>' + b'<!--' + b' ' * 4000 + b'-->'); self.wfile.flush(); time.sleep(float(query)); self.wfile.write(b'<body style="background:#123456">here')
        elif path == '/act': self.say(PAGE % 'ready' + '<script>onclick = () => eval(decodeURIComponent(location.search.slice(1)))</script>')
        elif path == '/restless': self.say(PAGE % 'restless' + '<script>setTimeout(() => location.reload(), 50)</script>')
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
        elif path == '/form': self.say(PAGE % 'form' + '<form method="post" action="/form"><input type="submit" style="position:absolute;left:0;top:0;width:200px;height:30px"></form>')
        elif path == '/links':
            port = self.server.server_address[1]; style = 'style="position:absolute;left:20px;top:%dpx;width:300px;height:30px"'
            self.say(PAGE % 'links' + f'<a {style % 0} href="data:text/html,<title>bad</title>">data</a><a {style % 40} href="http://bank.localhost:{port}/cookies">bank</a>'
                f'<iframe {style % 80} sandbox="allow-top-navigation" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" target="_top" href="/window.html">out of the box</a>\'></iframe>'
                f'<iframe {style % 120} sandbox="allow-popups" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" href="/window.html">free of the box</a>\'></iframe>'
                f'<iframe {style % 160} sandbox="allow-popups allow-popups-to-escape-sandbox" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" href="/window.html">free as the page</a>\'></iframe>')
        else: super().do_GET()
    def do_POST(self): self.rfile.read(int(self.headers.get('Content-Length') or 0)); self.say(PAGE % 'answer')
seen = set()
class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    def server_bind(self): self.socket.bind(self.server_address); self.server_address = self.socket.getsockname(); self.server_name = 'localhost'; self.server_port = self.server_address[1]
s = Server(('127.0.0.1', 0), Site); print('port', s.server_address[1], flush=True); s.serve_forever()
