#!/usr/bin/env python3
"""boosty-peer.py DIR -- the host's side of ls-halcyon-session-boosty.exp: a page over TLS that only our own authority vouches for.

Makes curl-peer.py's certificates in DIR (new each run) and prints "ports CA TLS FILE NUMBERS" when all listen. It ends with the process that started it.

  CA    whoever connects gets the authority's certificate, and the connection's end
  TLS   GET / answers with the page below; its certificate names 10.0.2.2
  FILE  what comes is written to DIR/taken, up to the connection's end
  NUMBERS  GET /N answers, without TLS, with a small page whose title is "number N"; GET /hold/MB/N with one that has this title only when it has taken so
           much memory, 16 MB five times a second, and keeps it

stdout tells what a client did, one line each: "handed", "taken N" with the number of bytes, "refused REASON" for a handshake that the client gave up, "asked VERSION LINE" for a request over TLS, "number N" for a page
with a number, of either kind.
"""
import http.server
import importlib.util
import os
import re
import ssl
import sys
import threading

spec = importlib.util.spec_from_file_location("curl_peer", os.path.join(os.path.dirname(os.path.abspath(__file__)), "curl-peer.py"))
curl_peer = importlib.util.module_from_spec(spec)
spec.loader.exec_module(curl_peer)

PAGE = b"""<!DOCTYPE html><meta charset="utf-8"><title>the page over TLS</title>
<style>html { background: #5a2ca0; color: white; font: 20px sans-serif }</style><p>Our own authority vouches for this server.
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
        with open(f"{sys.argv[1]}/taken", "wb") as f:
            while part := self.request.recv(65536):
                f.write(part)
            size = f.tell()
        say("taken", size)


class Page(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        say("asked", self.connection.version(), self.requestline)
        found = self.path == "/"
        body = PAGE if found else b""
        self.send_response(200 if found else 404)
        for name, value in (("Content-Type", "text/html"), ("Content-Length", str(len(body))), ("Cache-Control", "no-store")):
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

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
    authority, taker, numbers = (curl_peer.Server(("127.0.0.1", 0), handler) for handler in (Authority, Taker, Number))
    page = Secure(("127.0.0.1", 0), Page)
    page.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    page.context.load_cert_chain(f"{d}/peer.pem", f"{d}/peer.key")
    for server in (authority, taker, numbers):
        threading.Thread(target=server.serve_forever, daemon=True).start()
    say("ports", *(server.server_address[1] for server in (authority, page, taker, numbers)))
    page.serve_forever()


if __name__ == "__main__":
    main()
