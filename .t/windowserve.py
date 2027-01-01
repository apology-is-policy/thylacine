#!/usr/bin/env python3
# windowserve.py DIR: the websites of windowtest.sh, one server under several names of this machine (evil.localhost, bank.localhost). It writes "port N" and
# serves DIR's files and:
#   /never      takes the question and never answers      /gone[?MS]   hangs up without an answer, at once or after MS
#   /half?N,MS  after MS sends a page's title and nothing that could be painted, and the rest N seconds later
#   /act?CODE   a page that runs CODE when it is clicked  /closes?MS   one that closes itself
#   /boxed?CODE the same without a name of its own: its server puts it into a box, and what it opens is free
#   /busy       asks for a load of nothing without a pause      /restless   one that loads itself again and again     /roams   one that goes to another site without a pause and never gets there     /late?MS   an answer after a while      /stream   a page that never ends
#   /homes      like /roams, but to its own site       /zip   a file that is no page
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
#   /sleeper?N  a long page with a field, whose title says where it stands and what is written there     /once?N   a page the first time, and then nothing
#   /form       a form, and its answer       /links      links to open beside the page             /find?q=WORDS   says WORDS
#   /told       says what the browser told of who leads there; /told?late not to the first who asks, /told?gone not to the second, /told?times how often it was asked as well
#   /page?TITLE,CODE   a page that runs CODE at once      /to?URL    sends whoever asks there      /frame?N   says "frame N" in the page around it; a click goes to the next
#   /again?HOW,NAME    a page whose click goes to second.html. Who asks for it once more gets no answer (gone; it comes again after that), or waits for ever (never)
#   /file?NAME  a file of 17,000 bytes that calls itself NAME       /files     links to files      /many   asks to save six of them
#   /slowfile   two of ten million bytes, and no more       /cutfile   breaks off after 5,000 of 100,000      /odd   a kind that nobody shows
#   /waits      never answers, and /waiting says how many still wait for that       /hoards   asks for five files of that kind when it is first touched, /hoards?alone by itself, /hoards?shuts too, and closes itself then; a long list is at its foot
#   /takes?N[,HOW]   asks six things that nobody answers of each of N servers; HOW: sockets, or deaf (these don't hear that they shall end), or both, or asks (each needs the leave of its server first, and no server gives it), or worker (its service worker asks). Its own server holds none of them, its title counts its visits, in a frame it tells the page around it when it has asked, and a click goes to second.html
#   /shared     may be asked for by pages of every website      /heavy?N   a file of N bytes as fast as it is taken      /counts?N   the same, and its bytes count
#   /shuts?U    a click asks for the file U, and the page closes itself a moment later
#   /slowly?MS,NAME   a file after MS      /apart   says what a shared worker told it that has to run in a process of its own      /goes?U   gives a file, and goes to U then
#   /secret?N   for "cat" with the password "right"   /secrets   six frames of it        /leaves     a page that wants its user to stay
# "tls N" is a port where the same is served with a certificate that nobody vouches for.
# "known N FILE" is another one, and FILE its certificate: known.localhost is vouched for where somebody adds that to the list.
# "stuck N" is a port that is listened at and takes nobody: who connects there waits.
import gzip, base64, collections, hashlib, html, http.server, json, re, socket, ssl, struct, subprocess, sys, tempfile, threading, time, urllib.parse, zlib, os
# Each page has a name of its own: another one of the same name would never be asked for.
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
        self.of = '' # /~RUN/PATH is PATH for that run alone: what it waits for is counted apart from what its neighbours wait for
        if self.path.startswith('/~'): self.of, _, rest = self.path[2:].partition('/'); self.path = '/' + rest
        path, _, query = self.path.partition('?')
        if path == '/never': time.sleep(300)
        elif path == '/gone': time.sleep(int(query or 0) / 1000)
        elif path in ('/waits', '/holds'): # /holds?NAME: a file of 100,000 bytes that stops after the first thousand
            if path == '/holds':
                self.send_response(200); self.send_header('Content-Type', 'text/plain'); self.send_header('Content-Length', '100000'); self.send_header('Content-Disposition', f'attachment; filename="{query}"'); self.end_headers()
                self.wfile.write(b'h' * 1000); self.wfile.flush()
            waiting.append(self)
            try:
                while self.connection.recv(1000): pass # until whoever asked hangs up
            except OSError: pass
            waiting.remove(self)
        elif path == '/socket': # a WebSocket that is taken and never says a word; it counts at /waiting as the others do. /socket?N says one message of N bytes (126 or more); on a secure line that is one record for each thousand, and they come together;
            # /socket?takes says how many bytes its first message had, when all of it is there. It hangs up when its page says that it ends, and /socket?deaf doesn't; /socket?late says the same back after two seconds;
            # /socket?bye ends first, with 4001, and somebody has asked for /now?echoed when the browser has said that back; /socket?slow takes the first 8 MB of a message in six seconds or more, /now?took says that all of it came, and the goodbye after it gets its answer;
            # /socket?slower takes all of it as slowly; /socket?dumb takes nothing; /socket?rude ends with 4001 too and hangs up at once, and /socket?ruder a second later, with all that its page has said still unread, so that the line is reset
            self.close_connection = True; says = base64.b64encode(hashlib.sha1((self.headers['Sec-WebSocket-Key'] + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest())
            def frame(slow=0): # the kind of the next one, how long it is and what it begins with
                head = self.rfile.read(2)
                if len(head) < 2: raise ConnectionError('the line has ended')
                size = head[1] & 127; size = struct.unpack('>H', self.rfile.read(2))[0] if size == 126 else struct.unpack('>Q', self.rfile.read(8))[0] if size == 127 else size
                mask, begins, left = self.rfile.read(4), b'', size
                while left:
                    part = self.rfile.read(min(left, 1 << 16))
                    if not part: raise ConnectionError('the line has ended')
                    begins = begins or part[:125]; left -= len(part)
                    if size - left < slow: time.sleep(.05)
                return head[0] & 15, size, bytes(one ^ mask[at % 4] for at, one in enumerate(begins))
            happened = lambda name: EVENTS.setdefault(name, threading.Event()).set()
            if query in ('slow', 'slower', 'dumb', 'ruder'): self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 16)
            together = query.isdigit() and getattr(socket, 'TCP_CORK', 0)
            if together: self.connection.setsockopt(socket.IPPROTO_TCP, together, 1)
            hello = b'HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ' + says + b'\r\n\r\n'
            if query.isdigit(): hello += (b'\x82\x7f' + struct.pack('>Q', int(query)) if int(query) > 65535 else b'\x82\x7e' + struct.pack('>H', int(query))) + b's' * int(query)
            for at in range(0, len(hello), 1000): self.wfile.write(hello[at:at + 1000])
            self.wfile.flush()
            if together: self.connection.setsockopt(socket.IPPROTO_TCP, together, 0)
            waiting.append(self)
            try:
                if query == 'dumb': EVENTS.setdefault('dumb', threading.Event()).wait(60)
                elif query == 'bye':
                    self.wfile.write(b'\x88\x05' + struct.pack('>H', 4001) + b'bye'); self.wfile.flush(); kind, _, code = frame()
                    if kind == 8 and code[:2] == struct.pack('>H', 4001): happened('echoed')
                elif query in ('rude', 'ruder'):
                    if query == 'ruder': time.sleep(1)
                    self.wfile.write(b'\x88\x05' + struct.pack('>H', 4001) + b'bye'); self.wfile.flush()
                    if query == 'ruder': self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0)); self.connection.close()
                elif query in ('late', 'slow', 'slower'):
                    kind, size, code = frame(1 << 40 if query == 'slower' else 8 << 20)
                    if query == 'slow' and kind == 2 and size == 1 << 24: happened('took'); kind, size, code = frame()
                    if query == 'late': time.sleep(2)
                    if kind == 8: self.wfile.write(bytes([0x88, len(code[:2])]) + code[:2]); self.wfile.flush()
                else:
                    if query == 'takes': took = b'%d' % frame()[1]; self.wfile.write(bytes([0x81, len(took)]) + took); self.wfile.flush()
                    while (kind := frame()[0]) != 8 or query == 'deaf': pass
            except (OSError, struct.error): pass
            waiting.remove(self)
        elif path == '/heavy': # a file of N bytes as fast as it is taken; /after?heavyN comes when the last of them has gone
            self.send_response(200); self.send_header('Content-Type', 'text/plain'); self.send_header('Content-Disposition', 'attachment; filename="heavy.txt"'); self.send_header('Content-Length', query); self.end_headers(); left = int(query)
            try:
                while left: left -= self.wfile.write(b'h' * min(left, 1 << 20))
            except OSError: return
            EVENTS.setdefault('heavy' + query, threading.Event()).set()
        elif path == '/counts': # as /heavy, but its bytes count from 0 to 250 and begin anew, so that it can be told whether all of it came, and in order; /counts?N,WHICH is a file of its own
            left = int(query.partition(',')[0]); self.send_response(200); self.send_header('Content-Type', 'text/plain'); self.send_header('Content-Disposition', 'attachment; filename="counts.txt"'); self.send_header('Content-Length', str(left)); self.end_headers(); part = bytes(range(251)) * 4096
            try:
                while left: now = part[:left]; self.wfile.write(now); left -= len(now)
            except OSError: return
        elif path == '/shared': self.say(PAGE % 'shared', ('Access-Control-Allow-Origin', '*'))
        elif path == '/takes.js':
            body = f'const names = {int(query)};'.encode() + b'''
oninstall = () => skipWaiting();
onactivate = event => { const all = []; for (let n = 1; n <= names; ++n) for (let i = 0; i < 6; ++i) all.push(fetch(`//take${n}.localhost:${location.port}${location.pathname.replace(/[^/]*$/, '')}waits?${i}`, { mode: 'no-cors' })); event.waitUntil(Promise.allSettled(all)); };'''
            self.send_response(200); self.send_header('Content-Type', 'text/javascript'); self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)
        elif path == '/takes':
            names, _, how = query.partition(','); ASKED[self.of + path] += 1; self.say(PAGE % 'asks' + f'<script>const names = {int(names)}, how = {json.dumps(how)}, visit = {ASKED[self.of + path]}, held = [];' + '''
const beside = location.pathname.replace(/[^/]*$/, '');
if (how === 'worker') navigator.serviceWorker.register(`takes.js?${names}`);
for (let n = 1; n <= names && how !== 'worker'; ++n) {
    for (let i = 0; i < 6; ++i) {
        if (how === 'asks') { fetch(`//take${n}.localhost:${location.port}${beside}waits?${i}`, { headers: { 'x-own': '1' } }).catch(() => { }); continue; }
        if (how !== 'sockets' && how !== 'deaf') fetch(`//take${n}.localhost:${location.port}${beside}waits?${i}`, { mode: 'no-cors' }).catch(() => { });
        if (how) held.push(new WebSocket(`ws://take${n}.localhost:${location.port}${beside}socket${how === 'deaf' ? '?deaf' : ''}`));
    }
}
if (parent !== window) (how === 'worker' ? navigator.serviceWorker.ready : Promise.resolve()).then(() => parent.postMessage('asked', '*'));
document.title = `takes ${visit}`; onclick = () => location = '/second.html';
</script>''')
        elif path in ('/after', '/now'): # /after?NAME answers once somebody has asked for /now?NAME
            event = EVENTS.setdefault(query, threading.Event()); event.set() if path == '/now' else event.wait(120); self.say('now')
        elif path == '/opens': # /opens?NAME: four pieces of a thousand bytes, one after the other, and the answer ends when somebody has asked for /now?NAME
            self.send_response(200); self.send_header('Content-Type', 'text/plain'); self.end_headers(); self.close_connection = True
            for _ in range(4): self.wfile.write(b'o' * 1000); self.wfile.flush(); time.sleep(0.05)
            EVENTS.setdefault(query, threading.Event()).wait(120)
        elif path == '/beat': BEATS[query] = time.monotonic(); self.say('beat')
        elif path == '/since': self.say(str(int(time.monotonic() - BEATS.get(query, 0)))) # how many seconds ago somebody asked for /beat?NAME
        elif path == '/waiting': self.say(str(sum(one.of == self.of for one in list(waiting))) if query else PAGE % 'waiting' + '<script>setInterval(async () => { document.title = `${await (await fetch("waiting?n")).text()} wait`; }, 200)</script>')
        elif path == '/hoards':
            self.say(PAGE % 'hoards' + '<select style="position:absolute;left:20px;top:530px;width:300px;height:30px">' + ''.join(f'<option>number {n}' for n in range(1, 201)) + '''</select><script>
addEventListener(location.search ? 'load' : 'mousedown', () => {
    for (let i = 1; i < 6; ++i)
        setTimeout(() => { const a = document.createElement('a'); a.href = `waits?${i}`; a.download = 'x'; a.click(); if (i === 5) document.title = 'asked' + location.search.replace(/[^0-9]+/, ' ').trimEnd(); }, 200 + i * 100);
}, { once: true });
if (location.search === '?shuts') setTimeout(() => close(), 6000);
</script>''')
        elif path == '/apart': self.say(PAGE % 'waits' + '<script>const w = new SharedWorker("/apart.js"); w.port.onmessage = event => document.title = event.data; w.onerror = () => document.title = "no worker";</script>')
        elif path == '/apart.js': # a page that does not ask for the same cannot have it in its own process
            body = b'let n = 0; onconnect = event => event.ports[0].postMessage(`works ${++n}`);'
            self.send_response(200); self.send_header('Content-Type', 'text/javascript'); self.send_header('Cross-Origin-Embedder-Policy', 'require-corp')
            self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)
        elif path == '/shuts': # /shuts?N,U: a click asks for the file U, and three seconds after the click number N the page closes itself
            times, _, wanted = query.partition(',')
            self.say(PAGE % 'shuts' + f'<script>let left = {int(times)}; onclick = () => {{ const a = document.createElement("a"); a.href = {json.dumps(urllib.parse.unquote(wanted))}; a.download = ""; a.click(); if (!--left) setTimeout(() => close(), 3000); }}</script>')
        elif path == '/offers': # /offers?Y: a list at the place Y that the page opens by itself, from a click on, again and again. A page can do that only where BOOSTY_OFFERS is set
            self.say(PAGE % 'offers' + f'<select id="s" style="position:absolute;left:20px;top:{int(query)}px;width:300px;height:30px">' + ''.join(f'<option>number {n}' for n in range(1, 101)) + '</select>'
                '<script>onclick = () => { const offer = () => { try { s.showPicker(); } catch (error) { if (error.name !== "NotAllowedError") document.title = error; } }; offer(); setInterval(offer, 300); }</script>')
        elif path == '/hands': # /hands?[MS;]WAIT:NAME,...[|U]: asks for a file NAME every 200 ms, whose server thinks for WAIT ms, or that lies in its own address (data); MS (700) after the last one it goes on to U (/second.html), or stays. All that at its first visit
            head, _, to = urllib.parse.unquote(query).partition('|'); ms, has, files = head.partition(';'); files, ms = (files, ms) if has else (head, '700')
            self.say(PAGE % 'hands' + f'<script>const files = {json.dumps([one.split(":") for one in files.split(",")])}, to = {json.dumps(to or "/second.html")}, ms = {int(ms)};' + '''
if (!sessionStorage[location.href]) {
    sessionStorage[location.href] = 1;
    files.forEach(([wait, name], i) => setTimeout(() => { const a = document.createElement('a'); a.href = wait === 'data' ? `data:text/plain,${'x'.repeat(17000)}` : `/slowly?${wait},${name}`; a.download = name; a.click(); }, i * 200));
    if (to !== 'stay') setTimeout(() => location = to, (files.length - 1) * 200 + ms);
} else document.title = 'hands again';</script>''')
        elif path == '/visits': # /visits?N: asks for a file that never comes and loads itself again, N - 1 times
            self.say(PAGE % 'visit' + f'''<script>const n = +(sessionStorage.n || 0) + 1; sessionStorage.n = n; document.title = `visit ${{n}}`;
if (n < {int(query)}) {{ const a = document.createElement('a'); a.href = `/waits?visit${{n}}`; a.download = ''; a.click(); setTimeout(() => location.reload(), 1200); }}</script>''')
        elif path == '/gives': # /gives?U: asks for the file U as soon as it is there, and closes itself two seconds later
            self.say(PAGE % 'gives' + f'<script>onload = () => {{ const a = document.createElement("a"); a.href = {json.dumps(urllib.parse.unquote(query))}; a.download = ""; a.click(); setTimeout(() => close(), 2000); }}</script>')
        elif path == '/chunked': # /chunked?NAME[,cut|,N]: 17,000 bytes in chunks; without the mark at their end; or with a length of N beside them that is not true
            name, _, how = query.partition(','); self.protocol_version = 'HTTP/1.1'; self.close_connection = True
            self.send_response(200); self.send_header('Content-Type', 'text/plain'); self.send_header('Transfer-Encoding', 'chunked'); self.send_header('Connection', 'close')
            if how.isdigit(): self.send_header('Content-Length', how)
            self.send_header('Content-Disposition', f'attachment; filename="{name}"'); self.end_headers()
            for part in (b'0123456789abcde\n' * 1000, b'0123456789abcde\n' * 62 + b'01234567'): self.wfile.write(b'%x\r\n%s\r\n' % (len(part), part)); self.wfile.flush(); time.sleep(.2)
            if how != 'cut': self.wfile.write(b'0\r\n\r\n')
        elif path == '/open': # /open?NAME[,reset|,harm]: 17,000 bytes without a length and without chunks, whose end is the end of the line; or a line that is reset in the middle; or, over https, a record in the middle that nobody can read
            name, _, how = query.partition(','); self.close_connection = True; self.send_response(200); self.send_header('Content-Type', 'text/plain')
            self.send_header('Content-Disposition', f'attachment; filename="{name}"'); self.end_headers(); self.wfile.write((b'0123456789abcde\n' * 1063)[:5000 if how else 17000]); self.wfile.flush(); time.sleep(.5)
            if how == 'harm': os.write(self.connection.fileno(), b'\x17\x03\x03\x00\x40' + os.urandom(64)); time.sleep(.5)
            elif how: self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0)); self.connection.close()
        elif path == '/made': # only a browser that asks ahead of the worker comes here; the answer is there at once, and its end three seconds later; where the worker does not wait for it (first) the answer comes when somebody has asked for /now?first, and /after?ahead says that the browser has asked
            if self.headers.get('Service-Worker-Navigation-Preload') == 'first': EVENTS.setdefault('ahead', threading.Event()).set(); EVENTS.setdefault('first', threading.Event()).wait(120)
            body = (PAGE % 'what the server has for it').encode(); self.send_response(200); self.send_header('Content-Type', 'text/html; charset=utf-8'); self.send_header('Content-Length', str(len(body) + 1)); self.end_headers()
            self.wfile.write(body); self.wfile.flush(); time.sleep(3); self.wfile.write(b'\n')
        elif path == '/packed': # the same 17,000 bytes, packed for the way
            body = gzip.compress((b'0123456789abcde\n' * 1063)[:17000]); self.send_response(200); self.send_header('Content-Type', 'text/plain'); self.send_header('Content-Encoding', 'gzip')
            self.send_header('Content-Length', str(len(body))); self.send_header('Content-Disposition', f'attachment; filename="{query}"'); self.end_headers(); self.wfile.write(body)
        elif path == '/keeps': # /keeps?NAME[,fresh]: a file that may be kept, and asked about before each use; or used as it is for ten minutes
            name, _, how = query.partition(','); known = self.headers.get('If-None-Match') == '"one"'; self.send_response(304 if known else 200); self.send_header('ETag', '"one"')
            self.send_header('Cache-Control', 'max-age=600' if how else 'no-cache'); self.send_header('Access-Control-Allow-Origin', '*')
            if not known: self.send_header('Content-Type', 'text/plain'); self.send_header('Content-Length', '17000'); self.send_header('Content-Disposition', f'attachment; filename="{name}"')
            self.end_headers()
            if not known: self.wfile.write((b'0123456789abcde\n' * 1063)[:17000])
        elif path == '/leads': # /leads?N,URL: as /to, also for a page of another website, and not before N have asked with this N (each run has its own): so that many are on their way at once
            count, _, to = query.partition(','); ASKED['leads' + count] += 1; every = EVENTS.setdefault('leads' + count, threading.Event()); ASKED['leads' + count] < int(count) or every.set(); every.wait(30)
            self.send_response(302); self.send_header('Location', urllib.parse.unquote(to)); self.send_header('Access-Control-Allow-Origin', '*'); self.send_header('Content-Length', '9'); self.end_headers(); self.wfile.write(b'elsewhere') # a transfer without a word ends by itself
        elif path == '/led': # /led?NAME: leads to /keeps?NAME for good, and gives another file to whoever asks once more
            ASKED[self.path] += 1; again = ASKED[self.path] > 1; self.send_response(200 if again else 301); self.send_header('Cache-Control', 'max-age=600'); self.send_header('Content-Length', '4' if again else '0')
            self.send_header(*(('Content-Disposition', 'attachment; filename="again.txt"') if again else ('Location', f'/keeps?{query},fresh'))); self.end_headers(); self.wfile.write(b'none' if again else b'')
        elif path == '/makes': # /makes?N[,SIZE[,U]]: its worker answers for /made with a file of SIZE (17,000) bytes, and says a length of N; or with what it gets from U, or got from it when it was asked first (once:U), or for a load of little weight that has to ask for leave first (asks:U); or never comes to an end (never); or sends a little every 5 ms (ever), or without a pause (flows); or has its server asked ahead, and waits for that answer first (ahead), or answers while its server still owes it (first);
            # or asks for /now?NAME when it has given all of it (tells:NAME); or sends a thousand bytes, and the rest in parts when somebody has asked for /now?NAME (after:NAME): what it sends before its user has answered is kept and comes as one piece;
            # or gives a thousand bytes at once and leaves much behind that nobody needs, for three seconds, and asks for /now?NAME then (plain:NAME, and bytes:NAME with a stream of bytes; rests:NAME is a stream of bytes too and leaves nothing behind in its three seconds);
            # or has all of it in one piece (whole); gives it in pieces of a thousand bytes, however long it is (fine); breaks off in the middle (breaks); asks for /now?NAME when nobody wants it any more (gone:NAME); over takes the place of the worker before it at once, and next:NAME waits for it as a new version does and asks for /now?NAME when it has it;
            # or never comes to an end, and asks for /beat?NAME twice a second while its worker lives (beats:NAME);
            # or answers for /made?SIZE,PART... with SIZE bytes in pieces of PART (of several lengths in turn), which count from 0 to 250 and begin anew (edges); or gives four pieces of a thousand bytes and ends when somebody has asked for /now?NAME (short:NAME)
            self.say(PAGE % 'makes' + f'<script>navigator.serviceWorker.register({json.dumps("/makes.js?" + urllib.parse.unquote(query))}).then(() => navigator.serviceWorker.ready).then(async one => {{ const [ahead] = /(?<=,)(ahead|first)$/.exec(location.search) ?? []; while (ahead && (await one.navigationPreload.getState()).headerValue !== ahead) await new Promise(done => setTimeout(done, 50)); document.title = "makes files"; }}).catch(error => document.title = error.name); onclick = () => location = "/made";</script>')
        elif path == '/makes.js':
            body = b'''const [told, size, lends] = location.search.slice(1).split(',');
onactivate = event => event.waitUntil(Promise.all([clients.claim(), ['ahead', 'first'].includes(lends) ? registration.navigationPreload.enable().then(() => registration.navigationPreload.setHeaderValue(lends)) : 0, next ? fetch(`/now?${next}`) : 0]));
const after = lends?.startsWith('after:') && lends.slice(6), tells = lends?.startsWith('tells:') && lends.slice(6), beats = lends?.startsWith('beats:') && lends.slice(6), [, kind, litters] = /^(bytes|plain|rests):(.+)$/.exec(lends) ?? [], gone = lends?.startsWith('gone:') && lends.slice(5), next = lends?.startsWith('next:') && lends.slice(5);
if (lends === 'over') oninstall = () => skipWaiting();
const own = after || tells || litters || beats || gone || next || ['never', 'ever', 'flows', 'first', 'over', 'breaks', 'fine'].includes(lends);
const litter = () => { const end = performance.now() + 3000, more = () => { if (kind === 'rests') return setTimeout(() => fetch(`/now?${litters}`), 3000); const heap = []; for (let i = 0; i < 1e5; ++i) heap.push({ i, next: [i] }); new Uint8Array(1 << 24); if (performance.now() < end) setTimeout(more, 10); else fetch(`/now?${litters}`); }; setTimeout(more, 10); };
const makes = () => { if (beats) setInterval(() => fetch(`/beat?${beats}`), 500); const turn = new MessageChannel; let next; turn.port1.onmessage = () => next(); let left = +(size || 17000), sent = 0; const part = left > 1e6 && lends !== 'fine' ? 1 << 20 : 1000; return new Response(new ReadableStream({ type: kind === 'bytes' || kind === 'rests' ? 'bytes' : undefined, start(stream) { if (litters) { stream.enqueue(new Uint8Array(1000).fill(119)); left -= 1000; litter(); } }, cancel() { if (gone) fetch(`/now?${gone}`); }, async pull(stream) { if (lends === 'breaks' && left < size / 2) return stream.error(new Error('broken')); if (after && !sent++) { stream.enqueue(new Uint8Array(1000)); left -= 1000; return; } if (after && sent === 2) await fetch(`/after?${after}`); if ((lends === 'never' || beats) && left < 5000) return new Promise(() => { }); if (lends === 'flows') return new Promise(done => { next = () => { for (let i = 0; i < 50; ++i) stream.enqueue(new Uint8Array(10)); done(); }; turn.port2.postMessage(0); }); if (lends === 'ever') return new Promise(done => setTimeout(() => { stream.enqueue(new Uint8Array(1000)); done(); }, 5)); const now = Math.min(left, part); stream.enqueue(new Uint8Array(now).fill(119)); left -= now; if (!left) { stream.close(); if (tells) fetch(`/now?${tells}`); } } }),
    { headers: { 'Content-Type': 'text/plain', 'Content-Disposition': 'attachment; filename="made.txt"', 'Content-Length': told } }); };
const edges = (size, ...parts) => { const all = self.all ??= new Uint8Array((1 << 20) + 251).map((_, i) => i % 251); let at = 0, turn = 0; return new Response(new ReadableStream({ pull(stream) { const now = Math.min(size - at, parts[turn++ % parts.length]); stream.enqueue(all.slice(at % 251, at % 251 + now)); at += now; if (at === size) stream.close(); } })); };
const short = (name, sent = 0) => new Response(new ReadableStream({ async pull(stream) { if (sent++ < 4) return stream.enqueue(new Uint8Array(1000)); await fetch(`/after?${name}`); stream.close(); } }));
onfetch = event => { if (new URL(event.request.url).pathname === '/made') event.respondWith(lends?.startsWith('short:') ? short(lends.slice(6)) : lends === 'edges' ? edges(...new URL(event.request.url).search.slice(1).split(',').map(Number)) : lends === 'whole' ? new Response(new Uint8Array(+size).fill(119), { headers: { 'Content-Type': 'text/plain', 'Content-Disposition': 'attachment; filename="made.txt"' } }) : lends === 'ahead' ? event.preloadResponse.then(makes) : lends?.startsWith('once:') ? (self.once ??= fetch(lends.slice(5))).then(answer => answer.clone()) : lends?.startsWith('asks:') ? fetch(lends.slice(5), { headers: { 'x-own': '1' }, priority: 'low' }) : lends && !own ? fetch(lends) : makes()); };'''
            self.send_response(200); self.send_header('Content-Type', 'text/javascript'); self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)
        elif path == '/twice': # as /offers: a press on a list opens it; when the button comes up the page takes that one away and asks for another by itself, with the leave that the press has given it
            self.say(PAGE % 'twice' + ''.join(f'<select id="{name}" style="position:absolute;left:20px;top:100px;width:300px;height:30px"><option>{name}<option>one<option>two</select>' for name in ('second', 'first'))
                + '<script>onmouseup = () => { const old = document.getElementById("first"); if (!old) return; old.remove(); try { second.showPicker(); document.title = "asked twice"; } catch (error) { document.title = error.name; } };</script>')
        elif path == '/large': # /large?N: a file of N bytes
            self.send_response(200); self.send_header('Content-Type', 'text/plain'); self.send_header('Content-Length', query); self.send_header('Content-Disposition', 'attachment; filename="large.bin"'); self.end_headers()
            for at in range(0, int(query), 1 << 20): self.wfile.write(b'l' * min(1 << 20, int(query) - at))
        elif path in ('/sends-frame', '/sends-frames'): # as /sends, and the answer comes into a frame below; with another one before it that goes when the file is chosen
            self.say(PAGE % 'sends' + ('<iframe id="first" srcdoc="here" style="position:absolute;left:0;top:560px;width:640px;height:40px"></iframe><script>addEventListener("change", () => first.remove())</script>' if path == '/sends-frames' else '') + f'<form method="post" target="up" enctype="multipart/form-data" action="{html.escape(urllib.parse.unquote(query))}"><input name="file" type="file" onchange="document.title = `has ${{this.files[0].name}}`" '
                'style="position:absolute;left:0;top:0;width:400px;height:30px;font:16px sans-serif"><input type="submit" style="position:absolute;left:0;top:100px;width:640px;height:300px"></form><iframe name="up" style="position:absolute;left:0;top:450px;width:640px;height:100px"></iframe>')
        elif path == '/goes': self.say(PAGE % 'goes' + f'<script>onclick = () => {{ location = "/file?left.txt"; setTimeout(() => location = "{urllib.parse.unquote(query)}", 700); }}</script>')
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
        elif path == '/clip': # /clip?KIND: five places to write in, and below them one to click on
            self.say(PAGE % 'clip' + '<style>input, body > div { position: absolute; left: 0; width: 900px; height: 40px; font: 30px sans-serif; border: 0; padding: 0; margin: 0 }</style>'
                '<input id="a" style="top:0"><div id="b" contenteditable style="top:60px"><b>bold</b> word</div>' + ''.join(f'<div id="{name}" contenteditable style="top:130px;left:{left}px;width:280px;background:#ddeedd"></div>' for name, left in (('c', 0), ('d', 300), ('e', 600))) + '''<script>
    const kind = location.search.slice(1).split('='), a = document.getElementById('a');
    // What was copied as markup, and what came of it: the test shows that when something is red.
    const tellsAll = ['all', 'sees', 'marks', 'strict', 'links', 'kept', 'rows'].includes(kind[0]), says = (place, words) => { fetch(`/said?${location.hostname} ${kind[0]} ${place}`, { method: 'POST', body: words }).catch(() => { }); };
    if (['all', 'marks', 'links'].includes(kind[0])) addEventListener('paste', event => says('clipboard', event.clipboardData.getData('text/html')));
    const isRich = place => [...place.querySelectorAll('*')].some(part => getComputedStyle(part).fontWeight > 500);
    oninput = ({ target }) => { const how = `${isRich(target) ? 'rich' : 'plain'}${target.querySelector('[href]') ? ' and links' : ''}`; if (tellsAll) says(target.id, target.innerHTML); document.title = target === a ? `a[${a.value}]` : kind[0] === 'all' ? `${target.id}: pasted` : kind[0] === 'rows' ? `${target.id}: ${target.innerText.trimEnd().replaceAll('\\n', '/').replaceAll('\\u00a0', ' ')}` : kind[0] === 'sees' ? `${target.id}: ${tells(target)}` : kind[0] === 'kept' ? `${target.id}: ${kinds(target)}` : marked ? `${target.id}: ${target.textContent.includes('bold') ? 'bold' : 'nothing'} ${how}${foreign(target)}` : `${target.id}[${target.textContent.replaceAll('\\u00a0', ' ')}] ${how}`; };
    // What another website's markup may not bring along: a frame, a form, a box over the page, and names.
    const marked = kind[0] === 'marks' || kind[0] === 'strict';
    const foreign = place => { const found = new Set; for (const part of place.querySelectorAll('*')) { if (['fixed', 'absolute'].includes(getComputedStyle(part).position)) found.add('box'); if (part.matches('label, dialog, button, input, select, textarea, svg')) found.add('control'); if (part.matches('iframe')) found.add('frame'); if (part.matches('form')) found.add('form'); if (part.id || Object.keys(part.dataset).length) found.add('name'); } return [...found].sort().map(word => ` ${word}`).join(''); };
    // /clip?all has some of everything, /clip?all=select a list of choices too, and /clip?sees tells what of it was lost on the way and what came along beyond the lists of elements, attributes and style.
    const list = words => new Set(words.split(' '));
    const elements = list('a abbr address article aside b bdi bdo blockquote br caption center cite code col colgroup dd del dfn div dl dt em figcaption figure font footer h1 h2 h3 h4 h5 h6 header hgroup hr i img ins kbd li main mark nav ol p pre q rp rt ruby s samp section small span strike strong sub sup table tbody td tfoot th thead time tr tt u ul var wbr');
    const attributes = list('title width height dir lang align valign bgcolor color face size border cellpadding cellspacing colspan rowspan span start reversed datetime scope nowrap style');
    const attributesOf = { a: list('href'), img: list('src srcset sizes alt'), li: list('value type'), ol: list('type'), ul: list('type') };
    const styles = list('color background-color font-family font-size font-weight font-style text-decoration-color text-decoration-line text-decoration-style text-align vertical-align list-style-position list-style-type white-space-collapse text-wrap-mode');
    const tells = place => {
        const lost = new Set, beyond = new Set;
        for (const [name, want] of Object.entries({ head: 'h3', em: 'p > em, p em', code: 'code', quote: 'blockquote', list: 'ul > li', start: 'ol[start="3"][type=a] > li', caption: 'table[border="1"] caption', scope: 'th[scope=col]', cell: 'td[colspan="2"]', picture: 'img[alt=dot][src^="data:image/"]', link: 'a[href^=http]' }))
            if (!place.querySelector(want)) lost.add(name);
        if (place.querySelector('td')?.style.paddingTop !== '3px') lost.add('padding');
        if (!place.querySelector('em')?.style.color) lost.add('colour');
        for (const word of ['bold', 'Title', 'within', 'Legend', 'Street', 'press', 'custom', 'large', 'inner', 'end']) if (!place.textContent.includes(word)) lost.add(word);
        if (place.querySelector(':is(h1, h2, h3, h4, h5, h6) :is(h1, h2, h3, h4, h5, h6)')) beyond.add('heading');
        if (/Titlewithin|LegendStreet/.test(place.innerText)) lost.add('line');
        if (place.textContent.includes('choice')) beyond.add('choice');
        // What stood side by side does not come in one block, as it would with the start of a list or of details in front of everything.
        if ([...place.querySelectorAll('div, details, summary, select')].some(part => part.textContent.includes('bold') && part.textContent.includes('end'))) beyond.add('around');
        for (const part of place.querySelectorAll('*')) {
            if (!elements.has(part.localName)) beyond.add(`<${part.localName}>`);
            for (const { name } of part.attributes) if (!attributes.has(name) && !attributesOf[part.localName]?.has(name)) beyond.add(name);
            const isTable = part.matches('table, thead, tbody, tfoot, tr, td, th, caption, col, colgroup');
            for (const name of part.style) if (!styles.has(name) && !(isTable && /^(border-(collapse|(top|right|bottom|left)-(width|style|color))|padding-(top|right|bottom|left))$/.test(name))) beyond.add(name);
            if (/["']/.test(part.style.listStyleType)) beyond.add('sign');
            if (/em|%|calc|larger|smaller/.test(part.style.fontSize) || parseFloat(getComputedStyle(part).fontSize) > 72) beyond.add('size');
            if (/[0-9]/.test(part.style.verticalAlign)) beyond.add('shift');
        }
        return [lost.size ? `lost ${[...lost].join(' ')}` : '', beyond.size ? `beyond ${[...beyond].sort().join(' ')}` : ''].filter(Boolean).join(' ') || 'as it should be';
    };
    // /clip?links has addresses of every kind, and /clip?kept tells which of them have come.
    const kinds = place => ['href', 'src', 'srcset'].map(name => `${name} ${[...new Set([...place.querySelectorAll(`[${name}]`)].flatMap(part => (name === 'srcset' ? part.srcset.split(', ') : [part.getAttribute(name)]).map(address => address.trim().split(':')[0])))].sort().join(' ') || 'none'}`).join(', ');
    const copies = text => { const t = document.createElement('textarea'); t.value = text; document.body.append(t); t.select(); const did = document.execCommand('copy'); t.remove(); document.title = `copied ${did}`; };
    const does = { much: () => copies('x'.repeat(kind[1] << 20)), control: () => copies('words'), behind: () => copies('words'), own: () => copies('words'), empty: () => copies('\\x01'), late: () => setTimeout(() => { copies('late'); document.title = 'late'; }, 6500), reads: async () => {
        a.focus(); document.execCommand('paste'); let read = 'refused'; try { read = await navigator.clipboard.readText(); } catch { } document.title = `${read} [${a.value}]`; } };
    // What a page does by itself a moment after its user went into the field.
    const later = { goes: () => location = '/clip?here', closes: () => close(), asks: () => { prompt('Which words?'); document.title = `asked [${a.value}]`; } }[kind[0]];
    if (later) a.addEventListener('click', () => setTimeout(later, 800), { once: true });
    if (kind[0] === 'here') { a.focus(); document.title = 'here'; }
    if (kind[0] === 'closes') document.title = 'closes';
    does.opens = () => { open('/clip?closes'); a.focus(); };
    onclick = ({ clientY }) => { if (clientY > 200) does[kind[0]]?.(); };
    const writes = pairs => oncopy = event => { for (const [type, data] of pairs) event.clipboardData.setData(type, data); event.preventDefault(); };
    if (kind[0] === 'marks') document.getElementById('b').innerHTML = '<a href=mailto:cat@bank.localhost id=own><b>bold</b></a> <span style="position:fixed;left:0;top:500px;z-index:9">word</span><form action=/none><i data-own=1>more</i></form><iframe srcdoc=here style="position:fixed;left:0;top:560px;width:60px;height:20px"></iframe><label for=a>less</label><dialog open style="font-size:9px;padding:0">said</dialog>';
    if (kind[0] === 'links') document.getElementById('b').innerHTML = `<b>bold</b> <a href="javascript:alert(1)">script</a> <a href="file:///etc/hostname">file</a> <a href="data:text/plain,x">data</a> <a href="ftp://bank.localhost/x">ftp</a> <a href="mailto:cat@bank.localhost">mail</a> <a href="tel:123">call</a> <a href="${location.origin}/none">web</a> ` +
        ['file:///etc/hostname', 'data:text/plain,x', 'data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7', `${location.origin}/none`].map(address => `<img width=9 height=9 src="${address}">`).join('') + `<img width=9 height=9 srcset="${location.origin}/none 1x, file:///etc/hostname 2x"><img width=9 height=9 srcset="${location.origin}/none 1x, ${location.origin}/none?2 2x">`;
    // /clip?part: a click chooses from the beginning to a place inside the details, and what stands after them is not chosen.
    if (kind[0] === 'part') { const b = document.getElementById('b'); b.innerHTML = '<b>bold</b> word<details open><summary>Title</summary>within<i>last</i></details><p>beyond</p>'; b.onclick = () => { getSelection().setBaseAndExtent(b, 0, b.querySelector('i').firstChild, 4); document.title = 'chosen'; }; }
    if (kind[0] === 'rows') document.getElementById('b').innerHTML = '<div>first row</div><div>second row</div>';
    if (kind[0] === 'all') document.getElementById('b').innerHTML = `<b>bold</b> word<h3 class=own>head</h3><p tabindex=0 accesskey=x role=note aria-label=own>with <em style="color:#aa0000;opacity:.5;position:relative;margin-left:3px;text-decoration:underline 9px">weight</em> and <code data-own=1>code</code></p><blockquote draggable=true>said</blockquote><ul style="list-style-type:'own '"><li>one</li></ul><ol start=3 type=a><li>three</li></ol><table border=1><caption>cap</caption><tr><th scope=col>th</th><td colspan=2 style="padding:3px;border:2px solid #00aa00;letter-spacing:2px">td</td></tr></table><p><img src="data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7" alt=dot width=4 usemap="#own"> <a href="http://bank.localhost/" target=own rel=own>link</a></p><details open><summary>Title</summary>within</details><fieldset><legend>Legend</legend><label>Street</label> <button>press</button></fieldset><big>large</big><p><span style="font-size:400px">x</span><span style="font-size:3em;vertical-align:9px">y</span></p><h4>outer<blockquote><h4>inner</h4></blockquote></h4><own-part>custom</own-part><svg width=60 height=9><text y=9>choice</text></svg>${kind[1] === 'select' ? '<select><option>choice</option></select>' : ''}<p>end</p>`;
    if (kind[0] === 'slow') oncopy = () => { const end = performance.now() + 500; while (performance.now() < end); };
    if (kind[0] === 'behind') writes([['text/plain', 'words'], ['text/html', '<i>' + 'x'.repeat(kind[1] << 20)]]);
    if (kind[0] === 'control') writes([['text/plain', 'a\\x1b[31mb\\r\\nc\\td\\x9b']]);
    if (kind[0] === 'own') { writes([['text/plain', 'words'], ['application/x-own', 'mine']]); onpaste = event => { document.title = `got ${event.clipboardData.getData('application/x-own') || 'nothing'}`; event.preventDefault(); }; }
</script>''')
        elif path == '/drag': # /drag?KIND: two fields, a card to drag, a place that takes it, and a link; clicks below 300 are counted
            self.say(PAGE % 'drag' + '<style>input, div, a { position: absolute; left: 0; width: 280px; height: 40px; font: 30px sans-serif; border: 0; padding: 0; margin: 0 }</style>'
                '<input id="a" value="words" style="top:40px"><input id="b" style="top:40px;left:400px"><div id="card" draggable="true" style="top:100px;background:#bb6644">card</div>'
                '<div id="taker" style="top:100px;left:400px;background:#446688">taker</div><a href="/never" style="top:160px">link</a>' + r'''<script>
    const kind = location.search.slice(1), says = []; let clicks = 0;
    const say = word => { says.push(word); document.title = says.join(' '); };
    card.ondragstart = ({ dataTransfer }) => {
        dataTransfer.setData('text/plain', 'words'); dataTransfer.setData('application/x-own', 'mine'); say('begins');
        if (kind === 'slow') { const end = performance.now() + 700; while (performance.now() < end); }
        if (kind === 'leaves') setTimeout(() => location.replace('/window.html'), 300);
    };
    ondragend = ({ dataTransfer }) => { say(`ends ${dataTransfer.dropEffect}`); if (b.value) say(`a[${a.value}] b[${b.value}]`); };
    ondragover = ({ clientY }) => { if (clientY < 0) say('outside'); };
    taker.ondragover = event => event.preventDefault();
    taker.ondragleave = () => say('leaves');
    taker.ondrop = event => { event.preventDefault(); say(`takes ${event.dataTransfer.getData('text/plain')} ${event.dataTransfer.getData('application/x-own')} ${event.dataTransfer.files.length}`); };
    onclick = ({ clientY }) => { if (clientY > 300) say(`click ${++clicks}`); };
</script>''')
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
        elif path == '/sleeper':
            self.say(PAGE % query + '<input id="field" style="position:absolute;left:0;top:0;width:200px;height:30px"><div style="height:4000px"></div>'
                '<script>setInterval(() => { document.title = `${location.search.slice(1)} at ${Math.round(scrollY)} says ${field.value || "-"}`; }, 100)</script>')
        elif path == '/once':
            if query not in seen: seen.add(query); self.say(PAGE % ('once ' + query))
        elif path == '/form': self.say(PAGE % 'form' + '<form method="post" action="' + self.path + '"><input type="submit" style="position:absolute;left:0;top:0;width:640px;height:400px"></form>')
        elif path == '/secret':
            words = base64.b64decode((self.headers.get('Authorization') or 'Basic ').split(' ')[1]).decode()
            if words == 'cat:right': self.say(PAGE % ('secret ' + words.split(':')[0]))
            else:
                body = (PAGE % ('refused ' + (words or 'nobody'))).encode(); self.send_response(401); self.send_header('WWW-Authenticate', 'Basic realm="Your bank%s"' % query)
                self.send_header('Content-Type', 'text/html'); self.send_header('Content-Length', str(len(body))); self.end_headers(); self.wfile.write(body)
        elif path == '/secrets': self.say(PAGE % 'secrets' + ''.join(f'<iframe src="/secret?{i}"></iframe>' for i in range(6)) + ('<script>setTimeout(() => { const a = document.createElement("a"); a.href = "/file?own.txt"; a.download = ""; a.click(); }, 2500)</script>' if query == 'file' else ''))
        elif path == '/stuck': self.say(PAGE % 'stuck' + '<script>onbeforeunload = () => { while (true); }</script>')
        elif path == '/leaves': self.say(PAGE % 'leaves' + '<script>onbeforeunload = event => { event.preventDefault(); return "Your bank says: stay"; }</script>')
        elif path == '/words': # "needle" at five places, two in sight and the last in a frame; the page says where it stands and which keys it got
            self.say(PAGE % 'words' + ''.join(f'<p style="position:absolute;margin:0;left:20px;top:{y}px">a {word} here</p>' for y, word in ((100, 'needle'), (130, 'Needle'), (900, 'needle'), (1700, 'needle')))
                + '<iframe style="position:absolute;border:0;left:20px;top:2500px;height:100px" srcdoc="<p>a needle here"></iframe><div style="height:3400px"></div>'
                '<script>all = ""; onscroll = () => document.title = `at ${Math.round(scrollY / 800)}`; onkeydown = event => document.title = `typed ${all += event.key}`</script>')
        elif path in ('/file', '/slowfile', '/cutfile', '/odd', '/slowly'):
            if path == '/slowly': before, _, query = query.partition(','); time.sleep(float(before) / 1000); path = '/file'
            name, size, sent = {'/file': (urllib.parse.unquote(query), 17000, 17000), '/slowfile': ('slow.bin', 10000000, 2000000), '/cutfile': ('cut.bin', 100000, 5000), '/odd': (None, 700, 700)}[path]
            self.send_response(200); self.send_header('Content-Type', 'application/x-odd' if name is None else 'text/plain'); self.send_header('Content-Length', str(size))
            if name is not None: self.send_header('Content-Disposition', 'attachment; filename="%s"' % name.replace('\\', '\\\\').replace('"', '\\"'))
            self.end_headers(); self.wfile.write((b'0123456789abcde\n' * (sent // 16 + 1))[:sent]); self.wfile.flush()
            if path == '/slowfile': time.sleep(300)
        elif path == '/files':
            style = 'style="position:absolute;left:20px;top:%dpx;width:300px;height:30px"'
            self.say(PAGE % 'files' + f'<a {style % 0} href="/file?report.txt">report</a><a {style % 40} download="note: all.txt" id="made">note</a><a {style % 80} target="_blank" href="/file?beside.txt">beside</a>'
                f'<a {style % 120} href="/slowfile">slow</a><a {style % 160} href="/cutfile">cut</a><a {style % 200} href="/odd">odd</a>'
                '<script>made.href = URL.createObjectURL(new Blob(["what the page made"], { type: "text/plain" }))</script>')
        elif path == '/many': self.say(PAGE % 'many' + '<script>if (location.search) onbeforeunload = event => event.preventDefault(); onclick = async () => { for (let i = 1; i < 7; ++i) { const a = document.createElement("a"); a.href = URL.createObjectURL(new Blob([`${i}`])); a.download = `f${i}`; a.click(); await new Promise(yes => setTimeout(yes, 300)); } document.title = "asked"; }</script>')
        elif path == '/wants': # /wants?KIND: a field for files that covers the page's top; what the page can read of them stands in the title, and then what the server got
            self.say(PAGE % 'wants' + f'<input id="field" type="file" {query} style="position:absolute;left:0;top:0;width:400px;height:30px;font:16px sans-serif">' + '''<script>
field.oncancel = () => document.title = "nothing given";
field.onchange = async () => {
    const files = [...field.files], words = [];
    for (const file of files) words.push(`${file.name} ${file.size} ${(await file.text()).slice(0, 20)}`);
    document.title = words.join(", ") + (field.value.includes("tmp") || files.some(file => file.webkitRelativePath) ? " and where" : "");
    onclick = async event => { if (event.clientY > 100) document.title = await (await fetch("/took", { method: "POST", body: files[0] })).text(); };
};</script>''')
        elif path == '/sends' or path == '/sends-tab': # /sends?WHERE: a form that takes a file there, a field for it at the top and a button below; the answer in a tab of its own
            self.say(PAGE % 'sends' + f'<form method="post" enctype="multipart/form-data" {'target="_blank" rel="noopener"' if path == '/sends-tab' else ''} action="{html.escape(urllib.parse.unquote(query))}"><input name="file" type="file" onchange="document.title = `has ${{this.files[0].name}}`" '
                'style="position:absolute;left:0;top:0;width:400px;height:30px;font:16px sans-serif"><input type="submit" style="position:absolute;left:0;top:100px;width:640px;height:300px"></form>')
        elif path == '/lists': # N options, or a few of every kind; the control stands at the place Y
            query, _, y = query.partition(','); many = ''.join(f'<option>number {n + 1}' for n in range(int(query or 0)))
            self.say(PAGE % 'lists' + f'<select style="position:absolute;left:20px;top:{y or 40}px;width:300px;height:30px" onchange="document.title = `took ${{value}}`">'
                + (many or '<option>one<option disabled>two<optgroup label="more"><option>three<option>four</optgroup><hr><option>five') + '</select><a style="position:absolute;left:500px;top:40px;width:300px;height:30px" href="/window.html">a link</a>')
        elif path == '/links':
            port = self.server.server_address[1]; style = 'style="position:absolute;left:20px;top:%dpx;width:300px;height:30px"'
            self.say(PAGE % 'links' + f'<a {style % 0} href="data:text/html,<title>bad</title>">data</a><a {style % 40} href="http://bank.localhost:{port}/cookies">bank</a>'
                f'<iframe {style % 80} sandbox="allow-top-navigation" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" target="_top" href="/window.html">out of the box</a>\'></iframe>'
                f'<iframe {style % 120} sandbox="allow-popups" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" href="/window.html">free of the box</a>\'></iframe>'
                f'<iframe {style % 160} sandbox="allow-popups allow-popups-to-escape-sandbox" srcdoc=\'<body style="margin:0"><a style="display:block;height:30px" href="/window.html">free as the page</a>\'></iframe>'
                f'<a {style % 200} href="http://bank.localhost:{port}/told">told</a><a {style % 240} href="/told">told at home</a><a {style % 280} href="http://bank.localhost:{port}/told?late">told late</a><a {style % 320} href="http://bank.localhost:{port}/told?times{query}">told how often</a>'
                f'<a {style % 360} href="/to?http://bank.localhost:{port}/to?http://evil.localhost:{port}/told?times{query}">told on the way round</a>')
        else: super().do_GET()
    def do_OPTIONS(self): # whether a page of another website may ask for it: /waits never says
        if '/waits' in self.path: return self.do_GET()
        self.send_response(204); [self.send_header(f'Access-Control-Allow-{name}', '*') for name in ('Origin', 'Headers', 'Methods')]; self.end_headers()
    def do_POST(self):
        if self.path.startswith('/said?'):
            words = self.rfile.read(int(self.headers.get('Content-Length') or 0)).decode('utf-8', 'replace')
            with open('said.txt', 'a') as file: file.write(f'{urllib.parse.unquote(self.path[6:])}: {json.dumps(words, ensure_ascii=False)}\n')
            return self.say('')
        if self.path == '/took': body = self.rfile.read(int(self.headers.get('Content-Length') or 0)); return self.say('%d bytes %08x' % (len(body), zlib.crc32(body)))
        if self.path.startswith('/on?'): # sends the form on, words and file and all
            self.rfile.read(int(self.headers.get('Content-Length') or 0)); self.send_response(307); self.send_header('Location', urllib.parse.unquote(self.path[4:])); self.send_header('Content-Length', '0'); return self.end_headers()
        if self.path.partition('?')[0] == '/got': # /got?CODE: how often it came, the file's name and its words; the page runs CODE
            got = re.search(rb'filename="([^"]*)"\r\n.*?\r\n\r\n(.*?)\r\n--', self.rfile.read(int(self.headers.get('Content-Length') or 0)), re.S); counted[self.path] = counted.get(self.path, 0) + 1
            return self.say(PAGE % ('got %d %s' % (counted[self.path], html.escape(b' '.join(got.groups()).decode('latin-1')[:60]) if got and got[1] else 'nothing')) + '<script>eval(decodeURIComponent(location.search.slice(1)))</script>')
        if self.path.startswith('/leads?'): # the first time an answer, and from then on somewhere else
            counted[self.path] = counted.get(self.path, 0) + 1
            if counted[self.path] == 1: self.rfile.read(int(self.headers.get('Content-Length') or 0)); return self.say(PAGE % 'accepted')
            self.rfile.read(int(self.headers.get('Content-Length') or 0)); self.send_response(302); self.send_header('Location', urllib.parse.unquote(self.path[7:])); self.send_header('Content-Length', '0'); return self.end_headers()
        if self.path.startswith('/field?'): self.rfile.read(int(self.headers.get('Content-Length') or 0)); return self.field('sent', 'slow')
        self.rfile.read(int(self.headers.get('Content-Length') or 0)); counted[self.path] = counted.get(self.path, 0) + 1; self.say(PAGE % ('answer %d' % counted[self.path] if '?' in self.path else 'answer'))
counted = { }
waiting = []
EVENTS = {}
BEATS = {}
seen = set()
class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True; request_queue_size = 256 # /takes asks for more at once than the five that wait otherwise
    def server_bind(self): self.socket.bind(self.server_address); self.server_address = self.socket.getsockname(); self.server_name = 'localhost'; self.server_port = self.server_address[1]
s = Server(('127.0.0.1', 0), Site); k = tempfile.mkdtemp() + '/k'
subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', k, '-out', k + 'c', '-days', '2', '-subj', '/CN=evil.localhost', '-addext', 'subjectAltName=DNS:evil.localhost'], check=True, stderr=subprocess.DEVNULL)
t = Server(('127.0.0.1', 0), Site); c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); c.load_cert_chain(k + 'c', k); t.socket = c.wrap_socket(t.socket, server_side=True)
subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-keyout', k + '2', '-out', k + '2c', '-days', '2', '-subj', '/CN=known.localhost', '-addext', 'subjectAltName=DNS:known.localhost'], check=True, stderr=subprocess.DEVNULL)
v = Server(('127.0.0.1', 0), Site); c2 = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); c2.load_cert_chain(k + '2c', k + '2'); v.socket = c2.wrap_socket(v.socket, server_side=True)
stuck = socket.socket(); stuck.bind(('127.0.0.1', 0)); stuck.listen(0); crowd = [socket.socket() for _ in range(8)]
for one in crowd: one.setblocking(False); one.connect_ex(stuck.getsockname())
print('stuck', stuck.getsockname()[1], flush=True)
threading.Thread(target=v.serve_forever, daemon=True).start(); print('known', v.server_address[1], k + '2c', flush=True)
threading.Thread(target=t.serve_forever, daemon=True).start(); print('tls', t.server_address[1], flush=True); print('port', s.server_address[1], flush=True); s.serve_forever()
