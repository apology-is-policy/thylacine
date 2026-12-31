#!/usr/bin/env python3
"""curl-peer.py DIR -- the host's side of ls-curl.exp and ls-halcyon-boosty.exp: one server for http and one for https.

Makes a CA, a certificate it signs for 10.0.2.2 and peer.test, and a second CA that signs nothing, in DIR (new
each run, with the openssl tool), and prints "ports HTTP HTTPS" when both servers listen. It ends with
the process that started it.

  GET /ca.pem, /other.pem   the CA's certificate, and the other one
  GET /bytes/N              N bytes, the k-th being k * 7 mod 251
  GET /gzip/N               the same, gzip-encoded when the client says it takes that
  GET /slow                 1000 bytes of a million, then nothing until the client goes
  GET /cookies              sets one cookie for the domain asked for in ?domain=, and one for the host
  GET /echo                 the request's Cookie line
  GET /pages/NAME           window.html or second.html of the browser's tests on Linux
  POST /same/N              "same N" when the body is what /bytes/N answers, else where it first differs
"""
import gzip
import http.server
import os
import socketserver
import ssl
import subprocess
import sys
import threading
import time
import urllib.parse


def certificates(d):
    def run(*a):
        subprocess.run(["openssl", *a], check=True, cwd=d, capture_output=True)
    key = ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes"]
    for name in ("ca", "other"):
        run("req", "-x509", *key, "-keyout", f"{name}.key", "-out", f"{name}.pem", "-days", "3650", "-subj", f"/CN=ls-curl {name}")
    with open(f"{d}/ext", "w") as f:
        f.write("subjectAltName=DNS:peer.test,DNS:*.peer.test,IP:10.0.2.2,IP:127.0.0.1\nbasicConstraints=CA:FALSE\n")
    run("req", *key, "-keyout", "peer.key", "-out", "peer.csr", "-subj", "/CN=peer.test")
    run("x509", "-req", "-in", "peer.csr", "-CA", "ca.pem", "-CAkey", "ca.key", "-CAcreateserial", "-days", "3650",
        "-extfile", "ext", "-out", "peer.pem")


def pattern(n):
    unit = bytes(k * 7 % 251 for k in range(251))
    return (unit * (n // 251 + 1))[:n]


PAGES = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../usr/ports/webkit/tests/linux")


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def answer(self, body, *headers):
        self.send_response(200)
        for k, v in (("Content-Length", str(len(body))), *headers):
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urllib.parse.urlsplit(self.path)
        word = url.path.split("/")[1:]
        if word[0] in ("ca.pem", "other.pem"):
            self.answer(open(f"{sys.argv[1]}/{word[0]}", "rb").read())
        elif word[0] == "bytes":
            self.answer(pattern(int(word[1])))
        elif word[0] == "gzip" and "gzip" in self.headers.get("Accept-Encoding", ""):
            self.answer(gzip.compress(pattern(int(word[1]))), ("Content-Encoding", "gzip"))
        elif word[0] == "slow":
            self.send_response(200)
            self.send_header("Content-Length", "1000000")
            self.end_headers()
            self.wfile.write(pattern(1000))
            self.wfile.flush()
            self.rfile.read(1)
            self.close_connection = True
        elif word[0] == "cookies":
            domain = urllib.parse.parse_qs(url.query)["domain"][0]
            self.answer(b"set\n", ("Set-Cookie", f"wide=1; Domain={domain}; Path=/"), ("Set-Cookie", "own=1; Path=/"))
        elif word[0] == "pages" and word[1] in ("window.html", "second.html"):
            self.answer(open(f"{PAGES}/{word[1]}", "rb").read(), ("Content-Type", "text/html"))
        elif word[0] == "echo":
            self.answer(f"cookies: {self.headers.get('Cookie', 'none')}\n".encode())
        else:
            self.send_error(404)

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        n = int(self.path.split("/")[2])
        want = pattern(n)
        at = next((k for k, (a, b) in enumerate(zip(body, want)) if a != b), min(len(body), n))
        self.answer((f"same {n}\n" if body == want else f"differs at {at}: {len(body)} bytes of {n}\n").encode())

    def log_message(self, form, *args):
        sys.stderr.write(f"{self.client_address[1]} {form % args}\n")


class Server(socketserver.ThreadingTCPServer):      # HTTPServer asks the resolver for this host's name first
    allow_reuse_address = True
    daemon_threads = True
    request_queue_size = 64
    context = None

    def finish_request(self, request, client):
        # The handshake in the connection's own thread: a client that leaves in it holds up nobody.
        if self.context:
            request = self.context.wrap_socket(request, server_side=True)
        try:
            super().finish_request(request, client)
        finally:
            if self.context:
                try:
                    request.unwrap()
                except (OSError, ValueError):
                    pass
                request.close()

    def handle_error(self, request, client):
        sys.stderr.write(f"{client[1]} {sys.exc_info()[1]!r}\n")


def with_parent(parent):
    while os.getppid() == parent:
        time.sleep(1)
    os._exit(0)


def main():
    d = sys.argv[1]
    threading.Thread(target=with_parent, args=(os.getppid(),), daemon=True).start()
    certificates(d)
    plain, tls = Server(("127.0.0.1", 0), Handler), Server(("127.0.0.1", 0), Handler)
    tls.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.context.load_cert_chain(f"{d}/peer.pem", f"{d}/peer.key")
    threading.Thread(target=plain.serve_forever, daemon=True).start()
    print("ports", plain.server_address[1], tls.server_address[1], flush=True)
    tls.serve_forever()


if __name__ == "__main__":
    main()
