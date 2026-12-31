#!/usr/bin/env python3
# takenserve.py DIR: the website of takentest.sh and walktest.sh, on a port of its own that it says first.
#   /taken.html, /NAME.html   DIR/taken.html, DIR/plain.html     /none...  an answer without a page     /moved-N  sent on to /none and N letters
#   /slow...                  the same, after 30 seconds         /moved-N-slow  sent on there
#   /counted                  how often it was asked for, and whoever has the answer may keep it for ten minutes
#   /filler                   one letter that may be kept as long
#   /visit                    how often it was asked for         /once...html  a page the first time, then an answer without one, with "slow" in its name a late one
#   /moved-N-late             sent on to /late and N letters
#   /late...html              a page, after 0.6 seconds each time          /late-none  an answer without a page as late
#   /over/NAME                sent on to /NAME of the other name that this server has          /NAME.js   a worker's script that does nothing but keep what it hears
#   /waits.js                 a worker that is installed when it is told so, and takes the pages that are there
#   /answers.js?NAME          a worker that asks for its own update when it is told to, and says what its registration holds; after /start-update?NAME another script
#   /forget-storage           what its website keeps goes, but not what it has loaded      /forget-cache?clear=...   four of them are answered at once     /v.html?after-worker=N  N ms after /counter-corp.js?N (1, 15, 40)
#   /signal?NAME  /wait-signal?NAME   the second one is answered when the first one has come, with "heard", or with "nothing" after ten seconds
#   /after-worker?N           N ms after /counter-corp.js?N      /count-NAME   how often it was asked for, and may be kept for ten minutes
#   /cached.js                a worker that answers /cached from its cache      /reader.html   a frame that reads from its cache when it is told to
#   /seen.html?NAME           names the marks that came along, and leaves NAME (Lax) and NAME-strict (Strict)
#   /ahead.html                says whether it was loaded ahead for a worker, and how often it was asked for      /ahead.js   the worker that has it loaded ahead; a message keeps it busy for that many milliseconds
#   /breaks.js                a classic worker script that does not parse (a same-origin worker whose parse error the maker's own process reports)
#   everything else is one letter
import http.server, os, socketserver, sys, threading, time
visits = 0; counted = 0; batched = 0; pages = 0; asked = set(); four = threading.Barrier(4); scripts = {str(n): threading.Event() for n in (1, 15, 40)}
starting = threading.Event(); proceed = threading.Event(); signals = {}; asked_for = {}
class Answer(http.server.BaseHTTPRequestHandler):
    def do_POST(self): self.send_response(204); self.end_headers()
    def do_GET(self):
        global visits, counted, batched, pages
        path = self.path.partition('?')[0]
        if path.startswith('/moved-'): self.send_response(302); self.send_header('Location', ('/slow' if path.endswith('-slow') else '/late' if path.endswith('-late') else '/none') + 'p' * int(path.split('-')[1])); self.send_header('Cache-Control', 'no-store'); self.end_headers(); return
        if path.startswith('/over/'):
            other = 'localhost' if self.headers.get('Host', '').startswith('127.') else '127.0.0.1'
            self.send_response(302); self.send_header('Location', f'http://{other}:{self.server.server_address[1]}{self.path[5:]}'); self.send_header('Content-Length', '0'); self.end_headers(); return
        isEmpty = path.startswith(('/none', '/slow', '/late-none')) or path in asked
        if path.startswith('/once'): asked.add(path)
        if isEmpty and 'slow' in path: time.sleep(30)
        if path.startswith('/late'): time.sleep(.6)
        if self.path.startswith('/forget-cache?clear='):
            try: four.wait(10)
            except threading.BrokenBarrierError: pass
        # The next page comes N milliseconds after the worker's script: its host is on the way then, and nobody waits for it any more.
        moment = self.path.partition('?')[2].removeprefix('after-worker=')
        if path == '/v.html' and moment in scripts: scripts[moment].wait(10); time.sleep(int(moment) / 1000)
        if path == '/after-worker' and self.path.partition('?')[2] in scripts: scripts[self.path.partition('?')[2]].wait(10); time.sleep(int(self.path.partition('?')[2]) / 1000)
        body = open(os.path.join(sys.argv[1], path[1:] if path in ('/taken.html', '/stores.html', '/writes.html', '/fills.html', '/room.html', '/fills-cache.html') else 'plain.html'), 'rb').read() if path.endswith('.html') else b'x'
        if path == '/sandbox.html': body = b'<!doctype html><title>sandbox</title>'
        if path == '/counted-page.html':
            pages += 1
            body = b'<!doctype html><title>page %d</title>' % pages
        if path == '/breaks.js': body = b'@ will not parse @'
        elif path == '/waits.js': body = b"let go; const told = new Promise(done => { go = done; }); oninstall = event => event.waitUntil(told); onmessage = () => go(); onactivate = event => event.waitUntil(clients.claim());"
        elif path == '/start-update':
            asked.add(self.path)
        elif path == '/updates.js':
            if '/start-update?' + self.path.partition('?')[2] in asked:
                body = b"""oninstall = event => event.waitUntil(new Promise(done => setTimeout(done, 17000)));
onactivate = event => event.waitUntil(clients.claim());
onfetch = event => { if (new URL(event.request.url).pathname === '/which-update') event.respondWith(new Response('second active')); };"""
            else:
                body = b"""onactivate = event => event.waitUntil(clients.claim());
onmessage = event => event.waitUntil((async () => {
    await fetch('/start-update' + location.search);
    const r = await registration.update();
    // The answer and the new worker's state come to this one by two ways.
    for (let i = 0; i < 100 && !r.installing; ++i) await new Promise(done => setTimeout(done, 20));
    event.source.postMessage(r.installing ? 'updating' : 'unchanged');
})());"""
        elif path == '/answers.js':
            if '/start-update?' + self.path.partition('?')[2] in asked: body = b"// the new one"
            else:
                body = b"""onactivate = event => event.waitUntil(clients.claim());
onmessage = event => event.waitUntil((async () => {
    await fetch('/start-update' + location.search);
    const r = await registration.update(), w = r.installing;
    for (let i = 0; i < 200 && (r.installing || !r.waiting); ++i) await new Promise(done => setTimeout(done, 20));
    event.source.postMessage((w ? 'installing at once' : 'nothing yet') + ', then ' + (r.installing ? 'still installing' : !r.waiting ? 'nothing' : w && r.waiting !== w ? 'another waiting' : 'waiting'));
})());"""
        elif path == '/start-worker.js':
            body = b"importScripts('/startup-step.js');" if self.path.endswith('?start') else b""
            body += b"oninstall = event => event.waitUntil(skipWaiting()); onactivate = event => event.waitUntil(clients.claim());"
        elif path == '/startup-step.js':
            starting.set()
            body = b"// startup complete" if proceed.wait(12) else b"throw Error('startup timed out')"
        elif path == '/startup-observed':
            body = b'starting' if starting.wait(8) else b'no startup'
        elif path in ('/signal', '/wait-signal'):
            signal = signals.setdefault(self.path.partition('?')[2], threading.Event())
            if path == '/signal': signal.set()
            body = b'heard' if signal.wait(10) else b'nothing'
        elif path == '/varies': body = self.headers.get('X-Kind', 'none').encode()
        elif path == '/seen.html': body = b'<!doctype html><title>seen %s</title>' % (' '.join(sorted(part.split('=')[0] for part in self.headers.get('Cookie', 'nothing').split('; '))).encode())
        elif path == '/ahead.js':
            body = b"""oninstall = event => event.waitUntil(skipWaiting());
onactivate = event => event.waitUntil(registration.navigationPreload.enable().then(() => clients.claim()));
onmessage = event => { for (const end = Date.now() + event.data; Date.now() < end;); };
onfetch = event => {
    if (new URL(event.request.url).pathname === '/ahead.html') event.respondWith(event.preloadResponse.then(async answer => new Response(answer ? await answer.text() : '<title>nothing came ahead</title>', { headers: { 'Content-Type': 'text/html' } })));
};"""
        elif path == '/ahead.html':
            asked_for[self.path] = asked_for.get(self.path, 0) + 1
            body = b'<!doctype html><title>ahead %s, asked %d</title>' % (self.headers.get('Service-Worker-Navigation-Preload', 'without a word').encode(), asked_for[self.path])
        elif path == '/cached.js':
            body = b"""oninstall = event => event.waitUntil(skipWaiting());
onactivate = event => event.waitUntil((async () => {
    await (await caches.open('answers')).put('/cached', new Response('cached'));
    await clients.claim();
})());
onfetch = event => {
    if (new URL(event.request.url).pathname === '/cached') event.respondWith(caches.open('answers').then(cache => cache.match('/cached')).then(answer => answer ?? new Response('gone')));
};"""
        elif path == '/reader.html':
            body = b"""<!doctype html><title>reader</title><script>
let kept;
const say = word => parent.postMessage(word, '*'), read = async () => (await kept.match('/part?slow=900')).text();
let more;
const openMore = async () => { more = await caches.open('more'); say('opened'); };
const measure = async () => {
    const saved = more.put('/new', new Response('new'));
    say('begun');
    await saved;
    say('read');
};
onmessage = async event => {
    if (event.data === 'open') return openMore().catch(error => say(error.name));
    if (event.data === 'measure') return measure().catch(error => say(error.name));
    const first = read();
    say('begun');
    try { await first; for (let i = 0; i < 3; ++i) await read(); say('read'); } catch (error) { say(error.name); }
};
caches.open('frame').then(async cache => { kept = cache; await cache.put('/part?slow=900', new Response('frame')); say('ready'); }).catch(error => say(error.name));
</script>"""
        elif path == '/startup-go':
            proceed.set()
        elif path == '/first.js': body = b"onactivate = event => event.waitUntil(clients.claim());"
        elif path in ('/counter.js', '/counter-corp.js'):
            body = b"let count = 0; onconnect = event => event.ports[0].postMessage(++count)"
        elif path == '/greeting.js':
            # Send to the reserved client before answering its navigation.
            body = b"""onfetch = event => {
    if (new URL(event.request.url).pathname !== '/greeted.html') return;
    let finish;
    event.waitUntil(new Promise(done => { finish = done; }));
    event.respondWith((async () => {
        const client = await clients.get(event.resultingClientId);
        if (!client) { finish(); return new Response('no client'); }
        const { port1, port2 } = new MessageChannel();
        port1.onmessage = event => {
            port1.postMessage('worker heard ' + event.data);
            finish();
        };
        client.postMessage('hello', [port2]);
        return new Response(`<!doctype html><title>...</title><script>
            navigator.serviceWorker.onmessage = event => {
                const port = event.ports[0];
                port.onmessage = reply => { document.title = reply.data; port.close(); };
                port.postMessage(event.data + ' from page');
            };
        </script>`, { headers: { 'Content-Type': 'text/html' } });
    })());
};"""
        elif path.endswith('.js'): body = b"onmessage = event => event.waitUntil(caches.open('heard').then(cache => cache.put('/heard', new Response(event.data))));"
        if self.path == '/waits.js?continue':
            body += b"oninstall = event => event.waitUntil(told.then(() => skipWaiting()));"
        if self.path == '/waits.js?second':
            body += b"onactivate = event => event.waitUntil(Promise.all([clients.claim(), caches.open('activation').then(c => c.put('/active-check', new Response('second active')))]));"
            body += b"onfetch = event => { if (new URL(event.request.url).pathname === '/active-check') event.respondWith(caches.match('/active-check')); };"
        if path == '/visit': visits += 1; body = b'%d' % visits
        if path == '/counted': counted += 1; body = b'%d' % counted
        if path == '/batch-counted': batched += 1; body = b'%d' % batched
        if path.startswith('/count-'): asked_for[path] = asked_for.get(path, 0) + 1; body = b'%d' % asked_for[path]
        self.send_response(204 if isEmpty else 200)
        if self.path == '/waits.js?alone' or path == '/updates.js': self.send_header('Cross-Origin-Embedder-Policy', 'require-corp')
        if path == '/sandbox.html': self.send_header('Content-Security-Policy', 'sandbox allow-scripts')
        if path == '/counter-corp.js': self.send_header('Cross-Origin-Embedder-Policy', 'require-corp')
        if path == '/forget-cache': self.send_header('Clear-Site-Data', '"cache"')
        if path == '/varies': self.send_header('Vary', 'X-Kind')
        if path == '/seen.html':
            for mark, rule in (('', 'Lax'), ('-strict', 'Strict')): self.send_header('Set-Cookie', f"{self.path.partition('?')[2] or 'plain'}{mark}=1; SameSite={rule}; Path=/seen.html")
        if path == '/forget-storage': self.send_header('Clear-Site-Data', '"storage"')
        self.send_header('Content-Type', 'text/html' if path.endswith('.html') else 'text/javascript' if path.endswith('.js') else 'text/plain'); self.send_header('Cache-Control', 'max-age=600' if path in ('/counted', '/batch-counted', '/filler', '/counted-page.html') or path.startswith('/count-') else 'no-store'); self.send_header('Access-Control-Allow-Origin', '*'); self.end_headers()
        if not isEmpty: self.wfile.write(body)
        if path == '/counter-corp.js' and moment in scripts: self.wfile.flush(); scripts[moment].set()
    def log_message(self, form, *words): print(self.path[:80], file=sys.stderr, flush=True)
class Server(socketserver.ThreadingTCPServer): allow_reuse_address = daemon_threads = True
with Server(('127.0.0.1', 0), Answer) as server:
    print(server.server_address[1], flush=True); server.serve_forever()
