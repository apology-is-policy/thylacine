// httpd -- a tiny static HTTP/1.1 file server over the native /net stack. Serves
// files from a namespace subtree; the response body is STREAMED (chunked file
// reads + backpressure-aware sends), so it serves files far larger than the
// userspace heap -- which is the point for the throughput arc: a host
// `curl http://<guest>/big.bin` downloads a real file over the real NIC and the
// real protocol, giving the over-the-wire MB/s that netd's loopback micro-bench
// (netperf) cannot produce. It is also the first "Thylacine serves the web".
//
//   httpd [-p PORT] [--color[=WHEN]] [DIR]   -- serve DIR (default /) on PORT
//                                               (default 8080)
//
// Connections are served one at a time (the netd listener backlog is 1). HTTP/1.0
// semantics: one request per connection, Connection: close. GET + HEAD only.
// A file goes out with its date, and a client that names that date
// (If-Modified-Since) is told that it has the file already.
// netd owns the NIC (I-5); httpd touches no hardware and serves only files its
// territory grants + its identity may read (I-1/I-22/I-23/I-28) -- the namespace
// IS the sandbox, and `..` traversal is rejected on top of that.

#![no_std]
#![no_main]

extern crate alloc;
use alloc::format;
use alloc::string::String;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use coreutils::color::{self, ColorMode};
use coreutils::{boxd, palette};
use coreutils::stamp::http_date;
use libthyla_rs::env::{self, Args};
use libthyla_rs::fs::{self, OpenOptions};
use libthyla_rs::io::Read;
use libthyla_rs::net::{Ipv4Addr, SocketAddrV4, TcpListener, TcpStream};
use libthyla_rs::time::SystemTime;
use libthyla_rs::{eprintln, println};

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run(env::args())
}

const USAGE: &str = "\
usage: httpd [-p PORT] [--color[=WHEN]] [DIR]
  Serve files under DIR (default /) over HTTP/1.1 on PORT (default 8080).
  GET and HEAD only; one connection at a time; Connection: close.
  -p PORT         listen port (default 8080)
  --color[=WHEN]  colorize the access log: always | never | auto (default)
  --help          show this help

Examples:
  httpd                       # serve / on :8080
  httpd -p 80 /srv/www        # serve /srv/www on :80
  # throughput: httpd -p 9999 /srv/www, then host: curl http://<guest>/big.bin
";

// Request-line read cap + the body-streaming chunk size.
const REQ_CAP: usize = 2048;
const CHUNK: usize = 16 * 1024;

fn run(args: Args) -> i64 {
    if let Some(rc) = coreutils::usage::help_if_requested(args, USAGE) {
        return rc;
    }

    let mut mode = ColorMode::Auto; // color iff console (the H-1 SYS_FD_DEVCLASS unification)
    let mut port: u16 = 8080;
    let mut dir = "/";
    let mut got_dir = false;

    let mut i = 1;
    while let Some(a) = args.get_str(i) {
        i += 1;
        if a == "--color" {
            mode = ColorMode::Always;
            continue;
        }
        if let Some(w) = a.strip_prefix("--color=") {
            match ColorMode::parse_when(w) {
                Some(m) => mode = m,
                None => return coreutils::usage::die("httpd", &format!("invalid --color value -- '{}'", w)),
            }
            continue;
        }
        if a == "-p" {
            match args.get_str(i).and_then(parse_port) {
                Some(p) => {
                    port = p;
                    i += 1;
                }
                None => return coreutils::usage::die("httpd", "-p needs a port (1..=65535)"),
            }
            continue;
        }
        if a == "--" {
            continue;
        }
        if a.len() > 1 && a.as_bytes()[0] == b'-' {
            return coreutils::usage::die("httpd", &format!("invalid option -- '{}'", a));
        }
        if got_dir {
            return coreutils::usage::die("httpd", "too many operands");
        }
        dir = a;
        got_dir = true;
    }

    let on = mode.resolve(stdout_is_console);
    let dim = color::col(palette::DIM, on);
    let rst = color::reset(on);
    let gold = color::col(palette::GOLD, on);
    let emb = color::col(palette::EMBER, on);

    let listener = match TcpListener::bind(SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, port)) {
        Ok(l) => l,
        Err(_) => {
            eprintln!("{}httpd:{} cannot announce port {} (is netd running?)", emb, rst, port);
            return 1;
        }
    };
    println!("{}httpd:{} serving {}{}{} on {}*:{}{}", dim, rst, gold, boxd::shown(dir, true), rst, gold, port, rst);

    loop {
        let (mut stream, peer) = match listener.accept() {
            Ok(x) => x,
            Err(_) => {
                eprintln!("{}httpd:{} accept failed", emb, rst);
                return 1;
            }
        };
        handle(&mut stream, dir, &peer_str(peer), on);
        // stream drops here -> the connection closes (Connection: close).
    }
}

/// Serve one connection: read the request line, dispatch GET/HEAD, log the
/// result. Best-effort -- any read/write error just drops the connection.
fn handle(stream: &mut TcpStream, dir: &str, peer: &str, on: bool) {
    // Read up to the request line terminator (CRLF) or the cap.
    let mut buf = [0u8; REQ_CAP];
    let mut got = 0usize;
    let line_end = loop {
        if let Some(p) = find(&buf[..got], b"\r\n") {
            break p;
        }
        if got == buf.len() {
            respond_error(stream, 400, "Bad Request");
            log(stream_log("?", "?", 400, 0, peer, on));
            return;
        }
        match stream.read(&mut buf[got..]) {
            Ok(0) => return, // client closed before sending a request
            Ok(n) => got += n,
            Err(_) => return,
        }
    };

    // The fields behind the line, of a client that says it sends some. A head
    // that is longer than the cap is no error: it asked for the whole file.
    let mut end = find(&buf[..got], b"\r\n\r\n");
    let version = buf[..line_end].split(|&c| c == b' ').nth(2);
    if version.is_some_and(|v| v.starts_with(b"HTTP/")) {
        while end.is_none() && got < buf.len() {
            match stream.read(&mut buf[got..]) {
                Ok(0) | Err(_) => break,
                Ok(n) => got += n,
            }
            end = find(&buf[..got], b"\r\n\r\n");
        }
    }

    let line = core::str::from_utf8(&buf[..line_end]).unwrap_or("");
    let mut parts = line.split(' ');
    let method = parts.next().unwrap_or("");
    let path = parts.next().unwrap_or("/");

    let since = end.and_then(|end| field(&buf[line_end..end], b"if-modified-since"));

    let (code, sent) = match method {
        "GET" => serve(stream, dir, path, false, since),
        "HEAD" => serve(stream, dir, path, true, since),
        _ => {
            respond_error(stream, 405, "Method Not Allowed");
            (405, 0)
        }
    };
    log(stream_log(method, path, code, sent, peer, on));
}

/// Serve a GET/HEAD for `path` under `dir`. Returns `(status, body_bytes_sent)`.
/// Streams the body in CHUNK-sized reads so an arbitrarily large file never has
/// to be resident. The status line is committed before the body, so a mid-stream
/// error cannot change the status (best-effort, like any HTTP/1.0 server).
/// `since` is the date of the copy that the client has: the file's own date is
/// answered with 304 and no body, any other with the file.
fn serve(stream: &mut TcpStream, dir: &str, path: &str, head_only: bool, since: Option<&[u8]>) -> (u16, u64) {
    let full = match sanitize(dir, path) {
        Some(f) => f,
        None => {
            respond_error(stream, 400, "Bad Request");
            return (400, 0);
        }
    };
    let md = match fs::metadata(&full) {
        Ok(m) => m,
        Err(_) => {
            respond_error(stream, 404, "Not Found");
            return (404, 0);
        }
    };
    if md.is_dir() {
        // No directory listing at v1.0; a directory is a 404 unless it has an
        // index (sanitize already mapped "/" -> "/index.html").
        respond_error(stream, 404, "Not Found");
        return (404, 0);
    }

    // Dates have whole seconds: a file of this very second may change once more
    // without another date, so it has none yet, and neither has one of a Dev
    // that keeps no times (0) or from a clock that was ahead.
    let now = SystemTime::now().since_epoch().as_secs();
    let mut dates = String::new();
    if let Some(d) = http_date(now) {
        dates.push_str(&format!("Date: {}\r\n", text(&d)));
    }
    if let Some(d) = http_date(md.mtime_sec()).filter(|_| (1..now).contains(&md.mtime_sec())) {
        dates.push_str(&format!("Last-Modified: {}\r\n", text(&d)));
        if since == Some(&d[..]) {
            let _ = stream.write_all(format!("HTTP/1.0 304 Not Modified\r\n{}Connection: close\r\n\r\n", dates).as_bytes());
            return (304, 0);
        }
    }
    let hdr = format!(
        "HTTP/1.0 200 OK\r\nContent-Length: {}\r\nContent-Type: {}\r\n{}Connection: close\r\n\r\n",
        md.len(),
        content_type(&full),
        dates
    );
    if stream.write_all(hdr.as_bytes()).is_err() {
        return (200, 0);
    }
    if head_only {
        return (200, 0);
    }

    let mut file = match OpenOptions::new().read(true).open(&full) {
        Ok(f) => f,
        Err(_) => return (200, 0), // header already committed; nothing more to do
    };
    let mut chunk = [0u8; CHUNK];
    let mut sent = 0u64;
    loop {
        match file.read(&mut chunk) {
            Ok(0) => break,
            Ok(n) => {
                if stream.write_all(&chunk[..n]).is_err() {
                    break;
                }
                sent += n as u64;
            }
            Err(_) => break,
        }
    }
    (200, sent)
}

/// Send a minimal `text/plain` error response.
fn respond_error(stream: &mut TcpStream, code: u16, reason: &str) {
    let body = format!("{} {}\n", code, reason);
    let hdr = format!(
        "HTTP/1.0 {} {}\r\nContent-Length: {}\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n",
        code,
        reason,
        body.len()
    );
    let _ = stream.write_all(hdr.as_bytes());
    let _ = stream.write_all(body.as_bytes());
}

/// Map a request path under `dir` to a namespace path, rejecting traversal.
/// Strips the query string, requires a leading `/`, refuses any `..` component,
/// and maps `/` to `/index.html`. Returns `None` for a path to reject (400).
fn sanitize(dir: &str, raw: &str) -> Option<String> {
    if !raw.starts_with('/') {
        return None;
    }
    let path = raw.split('?').next().unwrap_or(raw);
    if path.split('/').any(|c| c == "..") {
        return None;
    }
    let path = if path == "/" { "/index.html" } else { path };
    let base = dir.trim_end_matches('/');
    Some(format!("{}{}", base, path))
}

/// Guess a Content-Type from the file's extension (basename's last dot).
fn content_type(p: &str) -> &'static str {
    let name = p.rsplit('/').next().unwrap_or(p);
    match name.rsplit('.').next().unwrap_or("") {
        "html" | "htm" => "text/html; charset=utf-8",
        "txt" | "md" | "log" => "text/plain; charset=utf-8",
        "css" => "text/css",
        "js" => "application/javascript",
        "json" => "application/json",
        "png" => "image/png",
        "jpg" | "jpeg" => "image/jpeg",
        "gif" => "image/gif",
        "svg" => "image/svg+xml",
        "wasm" => "application/wasm",
        _ => "application/octet-stream",
    }
}

/// A TCP port is 1..=65535.
fn parse_port(s: &str) -> Option<u16> {
    match s.parse::<u16>() {
        Ok(p) if p > 0 => Some(p),
        _ => None,
    }
}

/// `peer` as `ip:port` text (a small heap string for the log line).
fn peer_str(peer: SocketAddrV4) -> String {
    format!("{}", peer)
}

/// Where `what` begins in `b`.
fn find(b: &[u8], what: &[u8]) -> Option<usize> {
    b.windows(what.len()).position(|w| w == what)
}

/// The value of the field `name` (lower case) in `head`, the lines between the
/// request line and the empty one.
fn field<'a>(head: &'a [u8], name: &[u8]) -> Option<&'a [u8]> {
    head.split(|&c| c == b'\n').find_map(|line| {
        let colon = line.iter().position(|&c| c == b':')?;
        line[..colon].eq_ignore_ascii_case(name).then(|| line[colon + 1..].trim_ascii())
    })
}

/// A date that this program wrote is ASCII.
fn text(date: &[u8]) -> &str {
    core::str::from_utf8(date).unwrap_or("")
}

/// Build the colored access-log line for one request. The method and the path are the client's
/// words: they neither drive the terminal nor begin a line of their own in a log.
fn stream_log(method: &str, path: &str, code: u16, sent: u64, peer: &str, on: bool) -> String {
    let method = &*boxd::shown(method, true);
    let path = &*boxd::shown(path, true);
    let dim = color::col(palette::DIM, on);
    let rst = color::reset(on);
    let fg = color::col(palette::FG, on);
    let gold = color::col(palette::GOLD, on);
    let code_color = if code == 200 || code == 304 {
        color::col(palette::GREEN, on)
    } else {
        color::col(palette::EMBER, on)
    };
    format!(
        "{}httpd:{} {}{} {}{} {}->{} {}{}{} {}({} B){} {}{}{}",
        dim, rst, fg, method, fg, path, dim, rst, code_color, code, rst, dim, sent, rst, gold, peer, rst
    )
}

/// Emit a prebuilt log line to stdout.
fn log(line: String) {
    println!("{}", line);
}

/// `--color=auto`: stdout is the interactive console iff its Dev class is
/// `'c'` (`SYS_FD_DEVCLASS`; H-1 closed the long-parked `true` stub).
fn stdout_is_console() -> bool {
    libthyla_rs::stdout_is_terminal()
}
