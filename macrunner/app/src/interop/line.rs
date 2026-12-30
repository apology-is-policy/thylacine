// The app's end of the line (4.4): connect to QEMU's socket, take the driver's HELLO and answer
// with this end's, then run one 9P2000.L session per channel, each on its own thread so that one
// channel's slow host call never stalls another. When QEMU's end goes (the VM stopped, or the
// connection broke), every session ends with it, and the app connects again.
use std::collections::HashMap;
use std::io::{Read, Write};
use std::os::unix::net::UnixStream;
use std::sync::mpsc;
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;

use macline::{End, Event, Kind, Line, Parser};

use super::log::Log;
use super::meter::{Queue, Taken};
use super::snarf::Pasteboard;
use super::tree::{Answer, Session, Shared, CHANNELS_MAX};
use super::Config;

/// The largest frame this end accepts.
const MAXFRAME: u32 = 65536;
/// A channel whose queue toward its session passes this many bytes is closed (the driver's rule
/// for its own queues, 4.4: one channel never stalls another).
const QUEUE_MAX: usize = 16 << 20;
/// The ids of the line that are not free at most.
const IDS_MAX: usize = 2 * CHANNELS_MAX;
/// What a piece of data costs while it waits, beside its bytes: it can be empty.
const PIECE_COST: usize = 128;
const RETRY: Duration = Duration::from_millis(200);
/// Before the driver's HELLO, bytes followed by this long with none was a cut line: a device reset
/// with this connection already made can drop the rest of its first buffer, and the driver's HELLO
/// that follows can complete the cut frame as its last bytes (4.4).
const CUT_WAIT: Duration = Duration::from_secs(5);

/// Serve the line until the process ends (or, with `once`, until the first connection ends).
pub fn serve(cfg: Config, pasteboard: Arc<dyn Pasteboard>, log: Arc<Log>) -> Result<(), String> {
    let names: Vec<String> = cfg.shares.list().into_iter().map(|s| s.name).collect();
    let shared = Arc::new(Shared::new(cfg.shares, pasteboard, cfg.keymap, log.clone()));
    log.line(&format!(
        "start pid={} socket={} folders={}",
        std::process::id(),
        cfg.socket.display(),
        names.join(",")
    ));
    if let Some(from) = cfg.from {
        from.recv().ok();
    }
    loop {
        let stream = match UnixStream::connect(&cfg.socket) {
            Ok(s) => s,
            Err(_) => {
                thread::sleep(RETRY);
                continue;
            }
        };
        log.line("connected");
        match connection(stream, &shared, CUT_WAIT) {
            Ok(()) => log.line("line closed by QEMU"),
            Err(why) => log.line(&why),
        }
        if cfg.once {
            return Ok(());
        }
    }
}

/// The state the reader and the sessions share: the line's rules, and whether the connection
/// still stands. The stream's writing half has its own lock, taken first.
struct Wire {
    line: Line,
    live: bool,
}

struct Ends {
    out: Mutex<UnixStream>,
    wire: Mutex<Wire>,
    log: Arc<Log>,
}

impl Ends {
    fn lock_wire(&self) -> std::sync::MutexGuard<'_, Wire> {
        self.wire.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// A channel's bytes as DATA frames, while the channel may still carry them.
    fn send_data(&self, chan: u32, bytes: &[u8]) {
        let mut out = self.out.lock().unwrap_or_else(|e| e.into_inner());
        let peer_max = {
            let w = self.lock_wire();
            if !w.live || !w.line.sendable(chan) {
                return;
            }
            w.line
                .peer_max()
                .expect("a channel opens only after the HELLO")
        };
        let mut frames = Vec::with_capacity(bytes.len() + 64);
        macline::data_frames(&mut frames, chan, bytes, peer_max);
        // A failed write is the connection's end, which the reader sees.
        let _ = out.write_all(&frames);
    }

    /// This end's CLOSE for `chan`, when one is owed.
    fn send_close(&self, chan: u32) {
        let mut out = self.out.lock().unwrap_or_else(|e| e.into_inner());
        let owed = {
            let mut w = self.lock_wire();
            w.live && w.line.close(chan)
        };
        if owed {
            let mut f = Vec::with_capacity(macline::HEADER);
            macline::put(&mut f, Kind::Close, chan, &[]);
            let _ = out.write_all(&f);
        }
    }
}

/// What a session is told.
enum In {
    Bytes(Vec<u8>, Taken),
    /// The answer to one of its questions.
    Text(Answer),
    /// Nothing more of the channel comes.
    End,
}

struct Channel {
    tx: mpsc::Sender<In>,
    queue: Queue,
}

// The session has a sender of its own, for the pasteboard's answers, so the end of this one says nothing.
impl Drop for Channel {
    fn drop(&mut self) {
        let _ = self.tx.send(In::End);
    }
}

/// One connection, from its first byte to its end: Ok when QEMU closed it, Err with the record's
/// line when the line was malformed or cut, or the driver reset it.
fn connection(mut stream: UnixStream, shared: &Arc<Shared>, cut_wait: Duration) -> Result<(), String> {
    let out = stream.try_clone().map_err(|e| format!("line error: {e}"))?;
    // Until the driver's HELLO a read waits at most `cut_wait`; past it, for as long as it takes.
    stream
        .set_read_timeout(Some(cut_wait))
        .map_err(|e| format!("line error: {e}"))?;
    let ends = Arc::new(Ends {
        out: Mutex::new(out),
        wire: Mutex::new(Wire {
            line: Line::new(End::App),
            live: true,
        }),
        log: shared.log.clone(),
    });
    let mut parser = Parser::new(MAXFRAME);
    let mut chans: HashMap<u32, Channel> = HashMap::new();
    let mut buf = vec![0u8; 65536];
    let mut seen = 0usize;
    let result = 'conn: loop {
        let n = match stream.read(&mut buf) {
            Ok(0) => break Ok(()),
            Ok(n) => n,
            Err(e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
            Err(e)
                if matches!(
                    e.kind(),
                    std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut
                ) =>
            {
                // Nothing yet is a VM not up. Bytes and then nothing, with no HELLO, is a cut line,
                // which only a new connection mends: the HELLO may have gone as a cut frame's tail.
                if seen == 0 {
                    continue;
                }
                break Err(format!(
                    "line cut: {seen} byte(s) before the driver's HELLO, {} of an unfinished frame",
                    parser.pending()
                ));
            }
            Err(e) => break Err(format!("line error: {e}")),
        };
        seen += n;
        parser.push(&buf[..n]);
        loop {
            let (kind, chan, data) = match parser.next() {
                Ok(Some(f)) => f,
                Ok(None) => break,
                Err(m) => break 'conn Err(format!("line malformed: {m:?}")),
            };
            let event = ends.lock_wire().line.receive(kind, chan, data);
            match event {
                Err(m) => break 'conn Err(format!("line malformed: {m:?}")),
                Ok(Event::Hello(max)) => {
                    shared.log.line(&format!("hello maxframe={max}"));
                    let mut f = Vec::new();
                    macline::put_hello(&mut f, MAXFRAME);
                    let mut out = ends.out.lock().unwrap_or_else(|e| e.into_inner());
                    if let Err(e) = out.write_all(&f) {
                        break 'conn Err(format!("line error: {e}"));
                    }
                    if let Err(e) = stream.set_read_timeout(None) {
                        break 'conn Err(format!("line error: {e}"));
                    }
                }
                Ok(Event::Discarded) => {
                    shared.log.line(&format!(
                        "discarded {} on chan {chan} before the driver's HELLO",
                        kind as u8
                    ));
                }
                Ok(Event::Opened(c)) => {
                    shared.log.line(&format!("open chan {c}"));
                    // A session has its id until it has ended, and one that this end closed has it
                    // until the guest closes it too: as many again.
                    if ends.lock_wire().line.taken() > IDS_MAX {
                        break 'conn Err(format!("line error: {IDS_MAX} channels are not closed"));
                    }
                    let Some(one) = shared.channel() else {
                        shared
                            .log
                            .line(&format!("chan {c} closed: no room for its session"));
                        ends.send_close(c);
                        continue;
                    };
                    let (tx, rx) = mpsc::channel();
                    let queue = shared.queue(QUEUE_MAX);
                    let answers = tx.clone();
                    chans.insert(c, Channel { tx, queue });
                    let (to, of) = (ends.clone(), shared.clone());
                    let thread = thread::Builder::new()
                        .name(format!("mac line chan {c}"))
                        .stack_size(shared.stack)
                        .spawn(move || session(c, answers, rx, to, of, one));
                    if let Err(e) = thread {
                        shared
                            .log
                            .line(&format!("chan {c} closed: no thread for its session: {e}"));
                        chans.remove(&c);
                        ends.send_close(c);
                    }
                }
                Ok(Event::Data(c, d)) => {
                    if let Some(ch) = chans.get(&c) {
                        let Some(held) = ch.queue.take(PIECE_COST + d.len()) else {
                            shared.log.line(&format!(
                                "chan {c} closed: no room for what it sent and was not read"
                            ));
                            // Its session ends, and sends this end's CLOSE.
                            chans.remove(&c);
                            continue;
                        };
                        if ch.tx.send(In::Bytes(d, held)).is_err() {
                            // The session ended on its own (its stream was not 9P) and closed.
                            chans.remove(&c);
                        }
                    }
                }
                Ok(Event::Closed { chan: c, .. }) => {
                    // The session drains what it has, answers it, and sends this end's CLOSE.
                    chans.remove(&c);
                    shared.log.line(&format!("close chan {c}"));
                }
                Ok(Event::Reset) => {
                    shared.log.line("reset by the driver");
                    break 'conn Err("line malformed: reset".to_string());
                }
            }
        }
    };
    // Every session's writes from here fall on a dead connection, and its queue's end stops it.
    ends.lock_wire().live = false;
    drop(chans);
    let _ = stream.shutdown(std::net::Shutdown::Both);
    result
}

fn session(
    chan: u32,
    answers: mpsc::Sender<In>,
    rx: mpsc::Receiver<In>,
    ends: Arc<Ends>,
    shared: Arc<Shared>,
    _one: Taken,
) {
    let tell = move |answer| {
        let _ = answers.send(In::Text(answer));
    };
    let mut s = Session::new(chan, shared, Arc::new(tell));
    let mut send = |replies: &[u8]| ends.send_data(chan, replies);
    for what in rx {
        match what {
            In::Bytes(data, _held) => {
                if let Err(why) = s.feed(&data, &mut send) {
                    ends.log.line(&format!("chan {chan} closed: {why}"));
                    break;
                }
            }
            In::Text(answer) => s.told(answer, &mut send),
            // A question that stands still is answered to nobody.
            In::End => break,
        }
    }
    // The session's fids are clunked, their effects run, and its files and locks go before its
    // CLOSE says it is gone.
    s.hangup();
    drop(s);
    ends.send_close(chan);
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::interop::snarf::MemoryPasteboard;
    use crate::interop::Shares;
    use std::sync::mpsc::RecvTimeoutError;

    fn nothing_shared() -> Shared {
        let pb = Arc::new(MemoryPasteboard::new(""));
        let shares = Arc::new(Shares::new(Vec::new(), None).unwrap());
        Shared::new(shares, pb, Arc::default(), Arc::new(Log::open(None).unwrap()))
    }

    /// The app's end of a connection over one half of a socket pair; the other half is QEMU's.
    fn app_end(cut_wait: Duration) -> (UnixStream, mpsc::Receiver<Result<(), String>>) {
        app_end_of(nothing_shared(), cut_wait)
    }

    fn app_end_of(
        shared: Shared,
        cut_wait: Duration,
    ) -> (UnixStream, mpsc::Receiver<Result<(), String>>) {
        let shared = Arc::new(shared);
        let (qemu, app) = UnixStream::pair().unwrap();
        let (tx, rx) = mpsc::channel();
        thread::spawn(move || {
            let _ = tx.send(connection(app, &shared, cut_wait));
        });
        (qemu, rx)
    }

    fn driver_hello() -> Vec<u8> {
        let mut f = Vec::new();
        macline::put_hello(&mut f, 16384);
        f
    }

    fn ended(done: &mpsc::Receiver<Result<(), String>>) -> Result<(), String> {
        match done.recv_timeout(Duration::from_secs(5)) {
            Ok(r) => r,
            Err(RecvTimeoutError::Timeout) => panic!("the connection did not end"),
            Err(e) => panic!("{e}"),
        }
    }

    #[test]
    fn a_line_that_waits_for_its_machine_does_not_connect_before() {
        let socket = std::env::temp_dir().join(format!("line.{}", std::process::id()));
        let qemu = std::os::unix::net::UnixListener::bind(&socket).unwrap();
        qemu.set_nonblocking(true).unwrap();
        let (begins, from) = mpsc::channel();
        let cfg = Config {
            socket: socket.clone(),
            shares: Arc::new(Shares::new(Vec::new(), None).unwrap()),
            keymap: Arc::default(),
            once: true,
            from: Some(from),
        };
        let log = Arc::new(Log::open(None).unwrap());
        let served = thread::spawn(move || serve(cfg, Arc::new(MemoryPasteboard::new("")), log));
        thread::sleep(3 * RETRY);
        assert!(qemu.accept().is_err(), "it has connected");
        drop(begins);
        let came = (0..50).any(|_| {
            thread::sleep(RETRY / 2);
            qemu.accept().is_ok()
        });
        std::fs::remove_file(&socket).ok();
        assert!(came, "and now it does");
        // The connection was let go of at once, which with `once` is the end.
        assert_eq!(served.join().unwrap(), Ok(()));
    }

    #[test]
    fn a_first_frame_cut_short_ends_the_connection() {
        let (mut qemu, done) = app_end(Duration::from_millis(200));
        // The first bytes of a 4096-byte frame, then the driver's HELLO, which the cut frame
        // takes for its own bytes.
        let mut cut = Vec::new();
        cut.extend_from_slice(&4096u32.to_le_bytes());
        cut.push(Kind::Data as u8);
        cut.extend_from_slice(&3u32.to_le_bytes());
        cut.extend_from_slice(&[0u8; 100]);
        qemu.write_all(&cut).unwrap();
        qemu.write_all(&driver_hello()).unwrap();
        let why = ended(&done).unwrap_err();
        let held = cut.len() + driver_hello().len();
        assert_eq!(
            why,
            format!("line cut: {held} byte(s) before the driver's HELLO, {held} of an unfinished frame")
        );
    }

    /// A cut frame `size` bytes long whose first `size - 19` bytes came: the driver's HELLO is
    /// its last 19.
    fn cut_frame(size: u32) -> Vec<u8> {
        let mut cut = Vec::new();
        cut.extend_from_slice(&size.to_le_bytes());
        cut.push(Kind::Data as u8);
        cut.extend_from_slice(&3u32.to_le_bytes());
        cut.resize(size as usize - driver_hello().len(), 0);
        cut
    }

    #[test]
    fn a_hello_that_completes_a_cut_frame_ends_the_connection() {
        let (mut qemu, done) = app_end(Duration::from_millis(200));
        // The cut frame takes the HELLO for its last bytes and is whole: nothing is unfinished,
        // and no HELLO came.
        qemu.write_all(&cut_frame(128)).unwrap();
        qemu.write_all(&driver_hello()).unwrap();
        assert_eq!(
            ended(&done).unwrap_err(),
            "line cut: 128 byte(s) before the driver's HELLO, 0 of an unfinished frame"
        );
    }

    #[test]
    fn a_whole_old_frame_then_the_hello_is_answered() {
        let (mut qemu, done) = app_end(Duration::from_millis(200));
        // The same frame whole, then the HELLO on its own: the line comes up.
        let mut old = cut_frame(128);
        old.resize(128, 0);
        qemu.write_all(&old).unwrap();
        qemu.write_all(&driver_hello()).unwrap();
        let mut answer = [0u8; macline::HEADER];
        qemu.read_exact(&mut answer).unwrap();
        assert_eq!(answer[4], Kind::Hello as u8, "the app answers the HELLO");
        thread::sleep(Duration::from_millis(400));
        assert!(matches!(done.try_recv(), Err(mpsc::TryRecvError::Empty)), "the line stands");
        drop(qemu);
        assert_eq!(ended(&done), Ok(()));
    }

    fn frame(kind: Kind, chan: u32, data: &[u8]) -> Vec<u8> {
        let mut f = Vec::new();
        macline::put(&mut f, kind, chan, data);
        f
    }

    /// The app's frames up to its CLOSE for `chan`: that is not in them.
    fn until_close(qemu: &mut UnixStream, chan: u32) -> usize {
        let (mut parser, mut buf, mut frames) = (Parser::new(MAXFRAME), vec![0; 65536], 0);
        qemu.set_read_timeout(Some(Duration::from_secs(20)))
            .unwrap();
        loop {
            while let Some((kind, c, _)) = parser.next().unwrap() {
                if kind == Kind::Close && c == chan {
                    return frames;
                }
                frames += 1;
            }
            let n = qemu.read(&mut buf).expect("no CLOSE came");
            assert!(n > 0, "the line ended without a CLOSE");
            parser.push(&buf[..n]);
        }
    }

    /// A Tversion, which a session answers with as many bytes whatever it has room for.
    fn version() -> Vec<u8> {
        let mut m = 21u32.to_le_bytes().to_vec();
        m.extend_from_slice(&[100, 0xFF, 0xFF]);
        m.extend_from_slice(&8192u32.to_le_bytes());
        m.extend_from_slice(&8u16.to_le_bytes());
        m.extend_from_slice(b"9P2000.L");
        m
    }

    /// The next `n` frames of the app's, each its kind, its channel and the type of its 9P message.
    fn next_frames(qemu: &mut UnixStream, n: usize) -> Vec<(Kind, u32, Option<u8>)> {
        qemu.set_read_timeout(Some(Duration::from_secs(20)))
            .unwrap();
        (0..n)
            .map(|_| {
                let mut head = [0u8; macline::HEADER];
                qemu.read_exact(&mut head).expect("no frame came");
                let mut data =
                    vec![0; u32::from_le_bytes(head[..4].try_into().unwrap()) as usize - 9];
                qemu.read_exact(&mut data).unwrap();
                let kind = [Kind::Hello, Kind::Open, Kind::Data, Kind::Close][head[4] as usize];
                let chan = u32::from_le_bytes(head[5..].try_into().unwrap());
                (kind, chan, data.get(4).copied())
            })
            .collect()
    }

    /// A pasteboard that answers when its test says so.
    struct Slow(Mutex<mpsc::Receiver<()>>);

    impl Pasteboard for Slow {
        fn text(&self, _: usize, _: u64) -> Result<Vec<u8>, u32> {
            let _ = self.0.lock().unwrap().recv();
            Ok(b"at last".to_vec())
        }
        fn set_text(&self, _: &[u8]) -> bool {
            true
        }
    }

    fn message(t: u8, body: &[u8]) -> Vec<u8> {
        let mut m = (7 + body.len() as u32).to_le_bytes().to_vec();
        m.extend_from_slice(&[t, 1, 0]);
        m.extend_from_slice(body);
        m
    }

    #[test]
    fn a_read_that_waits_for_the_pasteboard_is_answered_and_a_channel_closes_with_one_waiting() {
        let (hold, held) = mpsc::channel();
        let shares = Arc::new(Shares::new(Vec::new(), None).unwrap());
        let log = Arc::new(Log::open(None).unwrap());
        let shared = Shared::new(shares, Arc::new(Slow(Mutex::new(held))), Arc::default(), log);
        let (mut qemu, done) = app_end_of(shared, Duration::from_secs(5));
        qemu.write_all(&driver_hello()).unwrap();
        qemu.write_all(&frame(Kind::Open, 1, &[])).unwrap();
        // Tattach fid 1; Twalk 1 to `snarf` as 2; Tlopen 2 for reading; Tread, and a Tclunk of 1.
        let mut attach = [1u32.to_le_bytes(), [0xFF; 4]].concat();
        attach.extend_from_slice(&[0, 0, 0, 0, 0xE8, 3, 0, 0]);
        let mut walk = [1u32.to_le_bytes(), 2u32.to_le_bytes()].concat();
        walk.extend_from_slice(b"\x01\0\x05\0snarf");
        let open = [2u32.to_le_bytes(), [0; 4]].concat();
        let mut read = 2u32.to_le_bytes().to_vec();
        read.extend_from_slice(&[0, 0, 0, 0, 0, 0, 0, 0, 100, 0, 0, 0]);
        let clunk = 1u32.to_le_bytes();
        let all = [
            version(),
            message(104, &attach),
            message(110, &walk),
            message(12, &open),
            message(116, &read),
            message(120, &clunk),
        ];
        for m in &all {
            qemu.write_all(&frame(Kind::Data, 1, m)).unwrap();
        }
        assert_eq!(next_frames(&mut qemu, 1)[0].0, Kind::Hello);
        let types: Vec<_> = next_frames(&mut qemu, 5).into_iter().map(|f| f.2).collect();
        assert_eq!(
            types,
            [Some(101), Some(105), Some(111), Some(13), Some(121)],
            "every answer but the read's"
        );
        hold.send(()).unwrap();
        assert_eq!(next_frames(&mut qemu, 1)[0].2, Some(117), "and that one when it comes");
        qemu.write_all(&frame(Kind::Data, 1, &message(116, &read))).unwrap();
        qemu.write_all(&frame(Kind::Close, 1, &[])).unwrap();
        assert_eq!(until_close(&mut qemu, 1), 0, "the CLOSE, and no answer before it");
        drop(qemu);
        assert_eq!(ended(&done), Ok(()));
        drop(hold);
    }

    #[test]
    fn a_session_too_many_is_refused_alone() {
        let (mut qemu, done) = app_end_of(nothing_shared(), Duration::from_secs(5));
        qemu.write_all(&driver_hello()).unwrap();
        next_frames(&mut qemu, 1);
        // All of them this line's own, so each has its id too.
        let last = CHANNELS_MAX as u32;
        for chan in 1..=last + 1 {
            qemu.write_all(&frame(Kind::Open, chan, &[])).unwrap();
        }
        assert_eq!(next_frames(&mut qemu, 1), [(Kind::Close, last + 1, None)]);
        for chan in [1, last] {
            qemu.write_all(&frame(Kind::Data, chan, &version()))
                .unwrap();
            assert_eq!(next_frames(&mut qemu, 1), [(Kind::Data, chan, Some(101))]);
        }
        // Those that are refused and that the guest never closes are bounded too.
        for chan in last + 2..=IDS_MAX as u32 {
            qemu.write_all(&frame(Kind::Open, chan, &[])).unwrap();
            assert_eq!(next_frames(&mut qemu, 1), [(Kind::Close, chan, None)]);
        }
        assert!(done.try_recv().is_err(), "the line stands");
        qemu.write_all(&frame(Kind::Open, IDS_MAX as u32 + 1, &[]))
            .unwrap();
        assert!(ended(&done).unwrap_err().contains("are not closed"));
    }

    #[test]
    fn a_session_without_a_thread_is_refused_alone() {
        let mut shared = nothing_shared();
        shared.stack = 1 << 50;
        let (mut qemu, done) = app_end_of(shared, Duration::from_secs(5));
        qemu.write_all(&driver_hello()).unwrap();
        for chan in [1, 2] {
            qemu.write_all(&frame(Kind::Open, chan, &[])).unwrap();
        }
        let closed = [(Kind::Close, 1, None), (Kind::Close, 2, None)];
        assert_eq!(next_frames(&mut qemu, 3)[1..], closed);
        drop(qemu);
        assert_eq!(ended(&done), Ok(()));
    }

    #[test]
    fn a_channel_has_room_of_its_own_whatever_the_others_hold() {
        let shared = nothing_shared();
        let _theirs = shared.all_taken();
        let (mut qemu, done) = app_end_of(shared, Duration::from_secs(5));
        qemu.write_all(&driver_hello()).unwrap();
        qemu.write_all(&frame(Kind::Open, 1, &[])).unwrap();
        next_frames(&mut qemu, 1);
        // The largest frame there is, all of it requests, and more of them after it.
        let most = MAXFRAME as usize - macline::HEADER;
        for asks in [1, most / version().len(), 1] {
            let data = version().repeat(asks);
            qemu.write_all(&frame(Kind::Data, 1, &data)).unwrap();
            take_answers(&mut qemu, data.len());
        }
        // Then one whose answers nobody takes, so that its session stands, and a hundred of 8 KB behind it.
        let first = request(7).repeat(most / 7);
        qemu.write_all(&frame(Kind::Data, 1, &first)).unwrap();
        for _ in 0..100 {
            for piece in request(8000).chunks(4000) {
                qemu.write_all(&frame(Kind::Data, 1, piece)).unwrap();
            }
        }
        take_answers(&mut qemu, 11 * (most / 7 + 100));
        drop(qemu);
        assert_eq!(ended(&done), Ok(()));
    }

    /// The next `bytes` of answers, all on channel 1.
    fn take_answers(qemu: &mut UnixStream, bytes: usize) {
        qemu.set_read_timeout(Some(Duration::from_secs(20)))
            .unwrap();
        let mut answered = 0;
        while answered < bytes {
            let mut head = [0u8; macline::HEADER];
            qemu.read_exact(&mut head).expect("no answer came");
            assert_eq!(
                (head[4], head[5]),
                (Kind::Data as u8, 1),
                "after {answered} bytes"
            );
            let size = u32::from_le_bytes(head[..4].try_into().unwrap()) as usize - 9;
            qemu.read_exact(&mut vec![0; size]).unwrap();
            answered += size;
        }
        assert_eq!(answered, bytes);
    }

    /// A request of `size` bytes that is answered with an error, which is of eleven.
    fn request(size: usize) -> Vec<u8> {
        let mut ask = (size as u32).to_le_bytes().to_vec();
        ask.push(140);
        ask.resize(size, 0);
        ask
    }

    #[test]
    fn what_programs_keep_takes_nothing_from_what_waits() {
        let shared = nothing_shared();
        let [kept, waits] = shared.all_taken();
        let queue = shared.queue(QUEUE_MAX);
        assert!(queue.take(2 << 20).is_none(), "control: none is left");
        drop(waits);
        let mut held: Vec<_> = (0..8).map(|_| queue.take(2 << 20)).collect();
        assert!(held.iter().all(Option::is_some));
        assert!(queue.take(2 << 20).is_none(), "past its own bound");
        assert!(queue.take(1 << 10).is_some(), "its own part is apart");
        held.clear();
        assert!(queue.take(QUEUE_MAX).is_some(), "given back");
        drop(kept);
    }

    /// A channel that sends `count` requests of `size` bytes in a piece each and takes none of the answers,
    /// which are of eleven bytes: its session waits for that, and it is closed long before the last.
    fn closed_for_what_waits(size: usize, count: usize) {
        let mut shared = nothing_shared();
        shared.queues_hold(1 << 20);
        let (mut qemu, done) = app_end_of(shared, Duration::from_secs(5));
        qemu.write_all(&driver_hello()).unwrap();
        qemu.write_all(&frame(Kind::Open, 1, &[])).unwrap();
        for _ in 0..count {
            qemu.write_all(&frame(Kind::Data, 1, &request(size)))
                .unwrap();
        }
        let answers = until_close(&mut qemu, 1);
        assert!(
            (2..count * 3 / 5).contains(&answers),
            "{answers} answered of {count}"
        );
        drop(qemu);
        assert_eq!(ended(&done), Ok(()));
    }

    #[test]
    fn what_a_channel_has_waiting_counts_with_the_rest() {
        closed_for_what_waits(8000, 2500);
    }

    #[test]
    fn a_piece_of_a_few_bytes_counts_for_what_it_costs() {
        closed_for_what_waits(7, 30000);
    }

    #[test]
    fn a_quiet_line_before_the_hello_is_not_cut() {
        let (mut qemu, done) = app_end(Duration::from_millis(50));
        thread::sleep(Duration::from_millis(300));
        qemu.write_all(&driver_hello()).unwrap();
        let mut answer = [0u8; macline::HEADER];
        qemu.read_exact(&mut answer).unwrap();
        assert_eq!(answer[4], Kind::Hello as u8, "the app answers the HELLO");
        drop(qemu);
        assert_eq!(ended(&done), Ok(()));
    }

    #[test]
    fn past_the_hello_a_slow_frame_is_not_cut() {
        let (mut qemu, done) = app_end(Duration::from_millis(50));
        qemu.write_all(&driver_hello()).unwrap();
        let mut answer = [0u8; macline::HEADER];
        qemu.read_exact(&mut answer).unwrap();
        // Half a frame, then nothing for six times the wait: only QEMU's close ends the line.
        qemu.write_all(&[64, 0, 0, 0, Kind::Data as u8]).unwrap();
        thread::sleep(Duration::from_millis(300));
        assert!(matches!(done.try_recv(), Err(mpsc::TryRecvError::Empty)), "the line stands");
        drop(qemu);
        assert_eq!(ended(&done), Ok(()));
    }
}
