#!/usr/bin/env python3
"""boosty-peer.py DIR -- the host's side of ls-halcyon-session-boosty.exp: a page over TLS that only our own authority vouches for.

Makes curl-peer.py's certificates in DIR (new each run) and prints "ports CA TLS FILE NUMBERS SILENT" when all listen. It ends with the process that started it.

  CA    whoever connects gets the authority's certificate, and the connection's end
  TLS   GET / answers with the page below; its certificate names 10.0.2.2. GET /sockets is a page with five WebSockets: one to SILENT, opened
        first, and four to /socket that get back what they say, the first of them 350,000 bytes. GET /makes is a page with a link over all of it, to a file of
        150,000,000 bytes that its service worker makes; GET /news is a page that reads /open, four pieces of 1,000 bytes that end only when it has asked for
        /told?read; /told?asked and /told?all come from that worker when it begins and when it has given everything
  FILE  what comes is written to DIR/taken, up to the connection's end
  NUMBERS  GET /N answers, without TLS, with a small page whose title is "number N"; GET /hold/MB/N with one that has this title only when it has taken so
           much memory, 16 MB five times a second, and keeps it
  SILENT  takes a connection and never says a word, not even TLS's first

stdout tells what a client did, one line each: "handed", "taken N" with the number of bytes, and "taken N counting" where they count from 0 to 250 and begin anew, as the
worker's file does, "left" when the line that got no answer has ended, "refused REASON" for a handshake that the client gave up, "asked VERSION LINE" for a request over TLS, "number N" for a page
with a number, of either kind.
"""
import base64
import hashlib
import http.server
import importlib.util
import os
import re
import ssl
import struct
import sys
import threading
import time

spec = importlib.util.spec_from_file_location("curl_peer", os.path.join(os.path.dirname(os.path.abspath(__file__)), "curl-peer.py"))
curl_peer = importlib.util.module_from_spec(spec)
spec.loader.exec_module(curl_peer)

PAGE = b"""<!DOCTYPE html><meta charset="utf-8"><title>the page over TLS</title>
<style>html { background: #5a2ca0; color: white; font: 20px sans-serif }</style><p>Our own authority vouches for this server.
"""


SOCKETS = b"""<!DOCTYPE html><title>opens its sockets</title>
<script>
const silent = new WebSocket(`wss://${location.hostname}:SILENT/`);
let answered = 0;
for (let i = 0; i < 4; ++i) {
    const line = new WebSocket(`wss://${location.host}/socket`), word = i ? `word ${i}` : "boosty ".repeat(50000);
    line.onopen = () => line.send(word);
    line.onmessage = event => {
        if (event.data === word)
            line.close(4000 + i, "enough");
        else
            document.title = `socket ${i} says something else`;
    };
    line.onclose = event => {
        if (event.code !== 4000 + i || !event.wasClean)
            document.title = `socket ${i} ended with ${event.code}`;
        else if (++answered === 4)
            document.title = "four sockets answered";
    };
}
</script>
"""


SIZE = 150000000
BLOCK = bytes(range(251)) * 4096


MAKES = b"""<!DOCTYPE html><title>waits for its worker</title><style>html { background: #a05a2c }</style><a href="/made" style="position: fixed; inset: 0"></a>
<script>
navigator.serviceWorker.register("/makes.js").then(() => navigator.serviceWorker.ready).then(async () => {
    while (!navigator.serviceWorker.controller)
        await new Promise(done => setTimeout(done, 50));
    document.title = "a worker is there";
}).catch(error => { document.title = `no worker: ${error}`; });
</script>
"""


WORKER = b"""const block = new Uint8Array(251 * 4096).map((_, i) => i %% 251);
onactivate = event => event.waitUntil(clients.claim());
onfetch = event => {
    if (new URL(event.request.url).pathname !== "/made")
        return;
    let left = %d;
    fetch("/told?asked");
    event.respondWith(new Response(new ReadableStream({
        async pull(stream) {
            const part = block.slice(0, left);
            left -= part.length;
            stream.enqueue(part);
            if (!left) {
                await fetch("/told?all");
                stream.close();
            }
        }
    }), { headers: { "Content-Type": "application/octet-stream", "Content-Disposition": 'attachment; filename="made.bin"', "Content-Length": "%d" } }));
};
""" % (SIZE, SIZE)


NEWS = b"""<!DOCTYPE html><meta charset="utf-8"><title>waits for news</title><p>It rests after the first piece, and then wants the others although no more comes.
<script>
(async () => {
    const reader = (await fetch("open")).body.getReader();
    let got = 0, rest = 1000;
    while (got < 4000) {
        got += (await reader.read()).value.length;
        document.title = `has ${got} bytes`;
        await new Promise(done => setTimeout(done, rest));
        rest = 0;
    }
    await fetch("told?read");
    const { done } = await reader.read();
    document.title = `${got} bytes came ${done ? "and their end" : "and more"}`;
})();
</script>
"""


HOLD = b"""<!DOCTYPE html><title>takes its memory</title><p>It keeps %d MB.
<script>
const kept = [];
function more() {
    if (kept.length * 16 >= %d) {
        document.title = "number %d";
        return;
    }
    try {
        kept.push(new Uint8Array(16 << 20).fill(1));
    } catch (error) {
        document.title = `was refused at ${kept.length * 16} MB`;
        return;
    }
    setTimeout(more, 200);
}
more();
</script>
"""


def say(*words):
    print(*words, flush=True)


class Authority(curl_peer.socketserver.BaseRequestHandler):
    def handle(self):
        with open(f"{sys.argv[1]}/ca.pem", "rb") as f:
            self.request.sendall(f.read())
        say("handed")


class Taker(curl_peer.socketserver.BaseRequestHandler):
    def handle(self):
        counting = True
        with open(f"{sys.argv[1]}/taken", "wb") as f:
            while part := self.request.recv(65536):
                begin = f.tell() % 251
                counting = counting and part == BLOCK[begin : begin + len(part)]
                f.write(part)
            size = f.tell()
        say("taken", size, *(["counting"] if counting else []))


class Silent(curl_peer.socketserver.BaseRequestHandler):
    def handle(self):
        try:
            while self.request.recv(65536):
                pass
        except OSError:
            pass
        say("left")


class Page(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        say("asked", self.connection.version(), self.requestline)
        path = self.path.partition("?")[0]
        if path == "/socket":
            return self.socket()
        if path == "/open":
            return self.open()
        if self.path == "/told?read":
            self.server.read.set()
        kind, body = {
            "/": ("text/html", PAGE),
            "/sockets": ("text/html", SOCKETS.replace(b"SILENT", b"%d" % self.server.silent)),
            "/makes": ("text/html", MAKES),
            "/news": ("text/html", NEWS),
            "/makes.js": ("text/javascript", WORKER),
            "/told": ("text/plain", b""),
        }.get(path, (None, b""))
        self.send_response(200 if kind else 404)
        for name, value in (("Content-Type", kind or "text/html"), ("Content-Length", str(len(body))), ("Cache-Control", "no-store")):
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def open(self):
        self.server.read.clear()
        self.send_response(200)
        for header, value in (("Content-Type", "text/plain"), ("Transfer-Encoding", "chunked"), ("Cache-Control", "no-store")):
            self.send_header(header, value)
        self.end_headers()
        for _ in range(4):
            self.wfile.write(b"3e8\r\n" + BLOCK[:1000] + b"\r\n")
            time.sleep(0.05)
        self.server.read.wait(120)
        self.wfile.write(b"0\r\n\r\n")

    def socket(self):
        self.close_connection = True
        word = base64.b64encode(hashlib.sha1((self.headers["Sec-WebSocket-Key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        self.send_response(101)
        for header, value in (("Upgrade", "websocket"), ("Connection", "Upgrade"), ("Sec-WebSocket-Accept", word)):
            self.send_header(header, value)
        self.end_headers()
        kind = None
        said = b""
        while kind != 8:
            first, size = self.exactly(2)
            size &= 127
            if size > 125:
                size = struct.unpack(*((">H", self.exactly(2)) if size == 126 else (">Q", self.exactly(8))))[0]
            mask = self.exactly(4) * (size // 4 + 1)
            part = (int.from_bytes(self.exactly(size), "big") ^ int.from_bytes(mask[:size], "big")).to_bytes(size, "big")
            kind = first & 15 or kind
            said += part
            if first & 128:
                size = len(said)
                self.wfile.write(bytes([128 | kind]) + (bytes([size]) if size < 126 else b"\x7e" + struct.pack(">H", size) if size < 65536 else b"\x7f" + struct.pack(">Q", size)) + said)
                said = b""

    def exactly(self, size):
        got = self.rfile.read(size)
        if len(got) < size:
            raise ConnectionError("a WebSocket has ended without a goodbye")
        return got

    def log_message(self, *_):
        pass


class Number(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        found = re.fullmatch("/(?:hold/([0-9]+)/)?([0-9]+)", self.path)
        body = b""
        if found:
            size, number = (int(part or 0) for part in found.groups())
            say("number", number)
            body = HOLD % (size, size, number) if size else b"<!DOCTYPE html><title>number %d</title><p>One of many." % number
        self.send_response(200 if found else 404)
        for name, value in (("Content-Type", "text/html"), ("Content-Length", str(len(body))), ("Cache-Control", "no-store")):
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


class Secure(curl_peer.Server):
    def finish_request(self, request, client):
        try:
            super().finish_request(request, client)
        except ssl.SSLError as e:
            say("refused", e.reason)


def main():
    d = sys.argv[1]
    threading.Thread(target=curl_peer.with_parent, args=(os.getppid(),), daemon=True).start()
    curl_peer.certificates(d)
    authority, taker, numbers, silent = (curl_peer.Server(("127.0.0.1", 0), handler) for handler in (Authority, Taker, Number, Silent))
    page = Secure(("127.0.0.1", 0), Page)
    page.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    page.context.load_cert_chain(f"{d}/peer.pem", f"{d}/peer.key")
    page.silent = silent.server_address[1]
    page.read = threading.Event()
    for server in (authority, taker, numbers, silent):
        threading.Thread(target=server.serve_forever, daemon=True).start()
    say("ports", *(server.server_address[1] for server in (authority, page, taker, numbers, silent)))
    page.serve_forever()


if __name__ == "__main__":
    main()
