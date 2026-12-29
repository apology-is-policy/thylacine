#!/usr/bin/env python3
# takenserve.py DIR: the website of takentest.sh and walktest.sh, on a port of its own that it says first.
#   /taken.html, /NAME.html   DIR/taken.html, DIR/plain.html     /none...  an answer without a page     /moved-N  sent on to /none and N letters
#   /slow...                  the same, after 30 seconds         /moved-N-slow  sent on there
#   /counted                  how often it was asked for, and whoever has the answer may keep it for ten minutes
#   /visit                    how often it was asked for         /once...html  a page the first time, then an answer without one, with "slow" in its name a late one
#   /moved-N-late             sent on to /late and N letters
#   /late...html              a page, after 0.6 seconds each time          /late-none  an answer without a page as late
#   /over/NAME                sent on to /NAME of the other name that this server has          /NAME.js   a worker's script that does nothing but keep what it hears
#   /waits.js                 a worker that is installed when it is told so, and takes the pages that are there
#   /breaks.js                a classic worker script that does not parse (a same-origin worker whose parse error the maker's own process reports)
#   everything else is one letter
import http.server, os, socketserver, sys, time
visits = 0; counted = 0; asked = set()
class Answer(http.server.BaseHTTPRequestHandler):
    def do_POST(self): self.send_response(204); self.end_headers()
    def do_GET(self):
        global visits, counted
        path = self.path.partition('?')[0]
        if path.startswith('/moved-'): self.send_response(302); self.send_header('Location', ('/slow' if path.endswith('-slow') else '/late' if path.endswith('-late') else '/none') + 'p' * int(path.split('-')[1])); self.send_header('Cache-Control', 'no-store'); self.end_headers(); return
        if path.startswith('/over/'):
            other = 'localhost' if self.headers.get('Host', '').startswith('127.') else '127.0.0.1'
            self.send_response(302); self.send_header('Location', f'http://{other}:{self.server.server_address[1]}{self.path[5:]}'); self.send_header('Content-Length', '0'); self.end_headers(); return
        isEmpty = path.startswith(('/none', '/slow', '/late-none')) or path in asked
        if path.startswith('/once'): asked.add(path)
        if isEmpty and 'slow' in path: time.sleep(30)
        if path.startswith('/late'): time.sleep(.6)
        body = open(os.path.join(sys.argv[1], path[1:] if path in ('/taken.html', '/stores.html', '/writes.html', '/fills.html', '/room.html') else 'plain.html'), 'rb').read() if path.endswith('.html') else b'x'
        if path == '/breaks.js': body = b'@ will not parse @'
        elif path == '/waits.js': body = b"let go; const told = new Promise(done => { go = done; }); oninstall = event => event.waitUntil(told); onmessage = () => go(); onactivate = event => event.waitUntil(clients.claim());"
        elif path.endswith('.js'): body = b"onmessage = event => event.waitUntil(caches.open('heard').then(cache => cache.put('/heard', new Response(event.data))));"
        if path == '/visit': visits += 1; body = b'%d' % visits
        if path == '/counted': counted += 1; body = b'%d' % counted
        self.send_response(204 if isEmpty else 200)
        self.send_header('Content-Type', 'text/html' if path.endswith('.html') else 'text/javascript' if path.endswith('.js') else 'text/plain'); self.send_header('Cache-Control', 'max-age=600' if path == '/counted' else 'no-store'); self.send_header('Access-Control-Allow-Origin', '*'); self.end_headers()
        if not isEmpty: self.wfile.write(body)
    def log_message(self, form, *words): print(self.path[:80], file=sys.stderr, flush=True)
class Server(socketserver.ThreadingTCPServer): allow_reuse_address = daemon_threads = True
with Server(('127.0.0.1', 0), Answer) as server:
    print(server.server_address[1], flush=True); server.serve_forever()
