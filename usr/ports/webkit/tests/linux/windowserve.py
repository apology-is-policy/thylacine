#!/usr/bin/env python3
# windowserve.py DIR: the websites of windowtest.sh, one server under several names of this machine (evil.localhost, bank.localhost). It writes "port N" and
# serves DIR's files and:
#   /never      takes the question and never answers      /gone   hangs up without an answer
#   /half?N,MS  after MS sends a page's title and nothing that could be painted, and the rest N seconds later
#   /act?CODE   a page that runs CODE when it is clicked  /closes?MS   one that closes itself
#   /boxed?CODE the same without a name of its own: its server puts it into a box, and what it opens is free
#   /busy       asks for a load of nothing without a pause      /restless   one that loads itself again and again     /roams   one that goes to another site without a pause and never gets there     /late?MS   an answer after a while      /stream   a page that never ends
#   /homes      like /roams, but to its own site       /form       one whose click sends a form (/answer)      /zip   a file that is no page
#   /marks?URL  is one link to URL, blue, and brown when that was visited
#   /talks      says what it hears from pages of its origin, and whether one of them holds its lock; a click says its own name to them
#   /thrice?NAME   one that says that it was clicked, and clicked again. The second time nobody answers and the third time for ever
#   /does?NAME  a page that does what DOES says for NAME
#   /framed?U   a page with http://U in a frame
#   /field?NAME a long page with a field. Its title says whether it is new, was kept or is loaded again, where it stands and what is written there. NAME,slow has words to read and a picture that never comes, NAME,stuck the picture alone, NAME,sheet a style sheet as well that comes after three seconds and changes nothing; NAME,swap and
#               NAME,hide empty the field when their user leaves, NAME,slowswap does both; NAME,goes goes on to second.html when it is clicked beside its field, and NAME,sends sends a form to its own address then, whose answer is the page "sent", with a picture that never comes; NAME,off does not want it remembered, and NAME,password asks for a password
#   /clears     a page whose site forgets what was kept of it: the one before cannot be put aside
#   /around?NAME   a page with /field?NAME in a frame, whose title says the frame's
#   /cookies    says which cookies came with the question, and gives one that no other site's page may use
#   /links      links to open beside the page             /find?q=WORDS   says WORDS      /told   says what the browser told of who leads there; /told?late not to the first who asks, /told?gone not to the second, /told?times how often it was asked as well
#   /page?TITLE,CODE   a page that runs CODE at once      /to?URL    sends whoever asks there      /frame?N   says "frame N" in the page around it; a click goes to the next
#   /again?HOW,NAME    a page whose click goes to second.html. Who asks for it once more gets no answer (gone; it comes again after that), or waits for ever (never)
import collections, html, http.server, sys, time, urllib.parse
# Each page has a name of its own: another one of the same name would never be asked for.
import re
NAMES = [name for places in re.findall(r"^        (?:el)?if path (?:==|in) (\(.*?\)|'.*?')", open(__file__, encoding='utf-8').read(), re.M) for name in re.findall(r"'(/.*?)'", places)]
assert len(NAMES) == len(set(NAMES)) > 20, sorted(name for name in NAMES if NAMES.count(name) > 1)
ASKED = collections.Counter()
PAGE = '<!doctype html><meta charset="utf-8"><title>%s</title><body style="margin:0;background:#eef4ee">'
MARKS = """<style>a { position: fixed; inset: 0; background-color: #3b5fa0; } a:visited { background-color: #7f3c0a; }</style><a href="%s"></a>
<script>document.title = `marks ${location.hostname || 'here'} ${document.links[0].href.split('/').pop()}`;</script>"""
TALKS = """<script>
const me = location.protocol === 'file:' ? location.pathname.split('/').at(-2) : location.hostname, heard = [], channel = new BroadcastChannel('talk');
const say = () => { document.title = `talks ${me}: ${heard.join(' ') || 'nothing'}`; };
channel.onmessage = event => { heard.push(`from ${event.data}`); say(); };
onclick = () => channel.postMessage(me);
navigator.locks.request('talk', { ifAvailable: true }, lock => { if (!lock) heard.push('locked'); say(); return new Promise(() => { }); });
</script>"""
DOES = {
    'pushes': "onclick = () => { history.pushState(1, '', '/a'); document.title = 'went'; }; onpopstate = () => { history.pushState(3, '', '/c'); document.title = 'popped'; };",
    'slow': "onclick = () => { if (document.title === 'went') location = 'http://bank.localhost:PORT/never'; else { history.pushState(1, '', '/a'); document.title = 'went'; } }; onpopstate = () => { document.title = 'popped'; };",
    'sleeps': "onclick = () => { const end = performance.now() + 1500; while (performance.now() < end); document.title = 'awake'; };",
    'twice': "onclick = () => { if (document.title === 'went') { const end = performance.now() + 1000; while (performance.now() < end); } else { history.pushState(1, '', '/a'); document.title = 'went'; } }; onpopstate = () => { document.title = `popped ${history.state || 0}`; };",
    'long': "onclick = () => { const end = performance.now() + 2500; while (performance.now() < end); };",
    'hash': "onclick = () => setTimeout(() => { location.hash = 'x'; }, 500);",
}
class Site(http.server.SimpleHTTPRequestHandler):
    protocol_version = 'HTTP/1.0'
    def __init__(self, *a): super().__init__(*a, directory=sys.argv[1])
    def do_POST(self):
        self.rfile.read(int(self.headers.get('Content-Length') or 0))
        if self.path.startswith('/field?'): return self.field('sent', 'slow')
        self.say(PAGE % 'answer')
    def say(self, text, *headers):
        body = text.encode(); self.send_response(200); self.send_header('Content-Type', 'text/html; charset=utf-8'); self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        for h in headers: self.send_header(*h)
        self.end_headers(); self.wfile.write(body)
    def field(self, name, how):
        self.say(PAGE % 'words' + '<input name="field"' + {'off': ' autocomplete="off"', 'password': ' type="password"'}.get(how, '') + ' style="position:absolute;left:0;top:0;width:200px;height:30px"><div style="height:4000px"></div>'
                '<script>let how = sessionStorage[location.search] ? "again" : "new"; sessionStorage[location.search] = 1; onpageshow = event => { if (event.persisted) how = "kept"; };'
                'setInterval(() => { document.title = `%s ${how} at ${Math.round(scrollY)} says ${document.querySelector("input").value || "-"}`; }, 100);' % name
                + (f'addEventListener("page{how[-4:]}", () => {{ document.querySelector("input").value = ""; }});' if how in ('swap', 'hide', 'slowswap') else '')
                + ('onclick = event => { if (event.target.name !== "field") ' + {'goes': 'location = "/second.html"', 'sends': 'document.forms[0].submit()'}[how] + '; };' if how in ('goes', 'sends') else '') + ('</script><form method="post"></form><script>' if how == 'sends' else '') + '</script>' + ('<p style="position:absolute;top:300px">' + 'some words to read ' * 30 + '</p>' if how.startswith('slow') else '') + ('<img src="/never">' if how.startswith(('slow', 'stuck', 'sheet')) else '') + ('<link rel="stylesheet" href="/sheet?3000">' if how == 'sheet' else ''))
    def do_GET(self):
        path, _, query = self.path.partition('?')
        if path == '/never': time.sleep(300)
        elif path == '/gone': pass
        elif path == '/half':
            query, _, before = query.partition(','); time.sleep(float(before or 0) / 1000)
            self.send_response(200); self.send_header('Content-Type', 'text/html; charset=utf-8'); self.end_headers()
            self.wfile.write(b'<!doctype html><title>half</title><script>onclick = () => document.title = "clicked unseen"</script>' + b'<!--' + b' ' * 4000 + b'-->'); self.wfile.flush(); time.sleep(float(query)); self.wfile.write(b'<body style="background:#123456">here')
        elif path in ('/act', '/boxed'): self.say(PAGE % 'ready' + '<script>onclick = () => eval(decodeURIComponent(location.search.slice(1)))</script>',
            *([('Content-Security-Policy', 'sandbox allow-scripts allow-popups allow-popups-to-escape-sandbox')] if path == '/boxed' else []))
        elif path == '/page':
            title, _, code = urllib.parse.unquote(query).partition(','); self.say(PAGE % title + f'<script>{code}</script>')
        elif path == '/to': self.send_response(302); self.send_header('Location', urllib.parse.unquote(query)); self.send_header('Content-Length', '0'); self.end_headers()
        elif path == '/frame': self.say(PAGE % 'frame' + f'<script>onpageshow = () => parent.document.title = "frame {int(query)}"; onclick = () => location = "/frame?{int(query) + 1}"</script>')
        elif path == '/again':
            ASKED[query] += 1
            if ASKED[query] > 1 and query.startswith('never'): time.sleep(300)
            elif ASKED[query] != 2: self.say(PAGE % 'again' + '<script>onclick = () => location = "/second.html"</script>')
        elif path == '/field': self.field(*query.partition(',')[::2])
        elif path == '/sheet':
            time.sleep(float(query) / 1000); self.send_response(200); self.send_header('Content-Type', 'text/css'); self.send_header('Content-Length', '18'); self.end_headers(); self.wfile.write(b'q { color: #000 }\n')
        elif path == '/clears': self.say(PAGE % 'cleared', ('Clear-Site-Data', '"cache"'))
        elif path == '/around': self.say(PAGE % 'around' + f'<iframe style="border:0;width:800px;height:500px" src="/field?{query}"></iframe><script>setInterval(() => {{ document.title = `around ${{frames[0].document.title}}`; }}, 100)</script>')
        elif path == '/nothing': self.send_response(204); self.end_headers()
        elif path == '/busy': self.say(PAGE % 'busy' + '<a href="/nothing">more</a><script>const a = document.querySelector("a"), c = new MessageChannel; let n = 0; c.port1.onmessage = () => { if (!(++n % 20)) a.click(); c.port2.postMessage(0) }; onload = () => c.port2.postMessage(0)</script>')
        elif path == '/restless': self.say(PAGE % 'restless' + '<script>setTimeout(() => location.reload(), 1)</script>')
        elif path == '/roams': self.say(PAGE % 'roams' + '<script>setInterval(() => location = "http://away.localhost:' + str(self.server.server_address[1]) + '/never", 50)</script>')
        elif path == '/does': self.say(PAGE % 'ready' + '<script>' + DOES[query].replace('PORT', str(self.server.server_address[1])) + '</script>')
        elif path == '/homes': self.say(PAGE % 'homes' + '<script>setInterval(() => location = "/never", 50)</script>')
        elif path == '/form': self.say(PAGE % 'form' + '<form method="post" action="/answer"></form><script>onclick = () => document.forms[0].submit()</script>')
        elif path == '/zip': self.send_response(200); self.send_header('Content-Type', 'application/zip'); self.send_header('Content-Length', '4'); self.end_headers(); self.wfile.write(b'PK\5\6')
        elif path == '/talks': self.say(PAGE % '...' + TALKS)
        elif path == '/marks': self.say(PAGE % '...' + MARKS % html.escape(urllib.parse.unquote(query)))
        elif path == '/thrice':
            ASKED[query] += 1
            if ASKED[query] == 1: self.say(PAGE % 'once' + '<script>onclick = () => document.title = document.title === "clicked" ? "clicked again" : "clicked"</script>')
            elif ASKED[query] > 2: time.sleep(300)
        elif path == '/late': time.sleep(float(query) / 1000); self.say('<!doctype html><title>late</title><body style="background:#123456">')
        elif path == '/stream': self.send_response(200); self.send_header('Content-Type', 'text/html'); self.end_headers(); self.wfile.write((PAGE % 'stream' + 'here ' * 1000).encode()); self.wfile.flush(); time.sleep(300)
        elif path == '/framed': self.say(PAGE % 'news' + f'<iframe style="border:0;width:800px;height:500px" src="http://{urllib.parse.unquote(query)}"></iframe>')
        elif path == '/closes': self.say(PAGE % 'closes' + '<script>setTimeout(() => window.close(), Number(location.search.slice(1)))</script>')
        elif path == '/cookies': self.say(PAGE % ('cookies: ' + (self.headers.get('Cookie') or 'none')), ('Set-Cookie', 'strict=1; SameSite=Strict; Path=/'))
        elif path == '/told':
            ASKED[query] += 1
            if query.startswith('late') and ASKED[query] == 1: time.sleep(300)
            if query.startswith('gone') and ASKED[query] == 2: return
            self.say(PAGE % ('told: ' + (self.headers.get('Sec-Fetch-Site') or 'nothing') + (f' {ASKED[query]}' if query.startswith('times') else '')))
        elif path == '/find': self.say(PAGE % ('found: ' + urllib.parse.parse_qs(query.replace('+', '%2B')).get('q', ['nothing'])[0].replace('&', '&amp;')))
        elif path == '/links':
            port = self.server.server_address[1]; style = 'style="position:absolute;left:20px;top:%dpx;width:300px;height:30px"'
            self.say(PAGE % 'links' + f'<a {style % 0} href="data:text/html,<title>bad</title>">data</a><a {style % 40} href="http://bank.localhost:{port}/cookies">bank</a>'
                f'<iframe {style % 80} sandbox="allow-top-navigation" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" target="_top" href="/window.html">out of the box</a>\'></iframe>'
                f'<iframe {style % 120} sandbox="allow-popups" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" href="/window.html">free of the box</a>\'></iframe>'
                f'<iframe {style % 160} sandbox="allow-popups allow-popups-to-escape-sandbox" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" href="/window.html">free as the page</a>\'></iframe>'
                f'<a {style % 200} href="http://bank.localhost:{port}/told">told</a><a {style % 240} href="/told">told at home</a><a {style % 280} href="http://bank.localhost:{port}/told?late">told late</a><a {style % 320} href="http://bank.localhost:{port}/told?times{query}">told how often</a>'
                f'<a {style % 360} href="/to?http://bank.localhost:{port}/to?http://evil.localhost:{port}/told?times{query}">told on the way round</a>')
        else: super().do_GET()
class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    def server_bind(self): self.socket.bind(self.server_address); self.server_address = self.socket.getsockname(); self.server_name = 'localhost'; self.server_port = self.server_address[1]
s = Server(('127.0.0.1', 0), Site); print('port', s.server_address[1], flush=True); s.serve_forever()
