// One channel's 9P2000.L session over the tree version 1 (docs/MAC-RUNNER.md 4.4):
//
//   /           folders, keymap, snarf
//   snarf       the Mac pasteboard's text
//   keymap      what the keys type in the Mac's keyboard layout
//   folders/    one directory per shared folder, each that host folder's tree
//
// Every file is reported as owned by the attaching user (the attach's n_uname): the owner bits
// are the host file's, without write in a read-only folder, and group and other have none.
use std::collections::HashMap;
use std::os::fd::{AsRawFd, OwnedFd};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{SystemTime, UNIX_EPOCH};

use ninep::*;

use super::folder::{self, name_ok, FileId, Rel, Target};
use super::keys::Keymap;
use super::locks::{Ask, Locks, Owner, Through};
use super::log::{latin1, repr, Log};
use super::meter::{Meter, Queue, Taken};
use super::numbers::Numbers;
use super::shares::{OpenRoot, Opened, Shares};
use super::board::{Board, Counts, Said};
use super::snarf::Pasteboard;
use super::Share;

/// Past this a write to `snarf` answers EFBIG, and so does a read of a larger pasteboard text.
pub const SNARF_MAX: usize = 16 << 20;
/// The files the line has open at most, and the bytes that the app holds for the guest: fids and the paths
/// they name, texts and listings that are being read or written, and the buffers of its sessions. A session
/// gets half of each.
const FILES_MAX: usize = 4096;
const BYTES_MAX: usize = 256 << 20;
/// What waits for its session has a bound of its own. Where nothing is left of the bytes above the answer
/// is an errno, and here it is the end of the channel: so a channel has `QUEUE_OWN` whatever the others do,
/// and only what is above it comes from all. That is thirty of the largest requests that this kernel sends
/// (32 KiB, in nine pieces), one for each program of a login that asks at the same moment.
const QUEUES_MAX: usize = 64 << 20;
const QUEUE_OWN: usize = 1 << 20;
/// The stack of a session's thread.
const STACK: usize = 2 << 20;
const FID_COST: usize = 256;
const NAME_COST: usize = 48;
/// The sessions there are at most. The guest's driver has 32 channels; a session outlives its own for as
/// long as the Mac takes to answer what it asked last.
pub const CHANNELS_MAX: usize = 256;
/// The questions of a session that have no answer yet, for each of the texts.
const ASKS_OWN: usize = 16;
/// The reads of a session that wait for an answer.
const LATER_MAX: usize = 256;
/// The longest name of a lock's owner: this kernel's have ten bytes.
const CLIENT_MAX: usize = 256;
/// Replies are sent when they are so many bytes, whatever else was asked for with them.
const REPLIES: usize = 65536;
/// The largest msize this server agrees to.
const MSIZE_MAX: u32 = 1 << 20;
/// The smallest: a walk's reply of sixteen qids must fit.
const MSIZE_MIN: u32 = 4096;
/// Requests before a Tversion are held to this.
const MSIZE_FIRST: u32 = 8192;
/// Rread's header and count.
const IOHDR: usize = P9_HDR_LEN + 4;
const V9FS_MAGIC: u32 = 0x0102_1997;

const S_IFMT: u32 = 0o170000;
const S_IFDIR: u32 = 0o040000;
const S_IFREG: u32 = 0o100000;

// The synthetic nodes' qid paths have the top bit set; a host file's never does (qpath).
const SYNTH: u64 = 1 << 63;
const Q_ROOT: u64 = SYNTH | 1;
const Q_SNARF: u64 = SYNTH | 2;
const Q_FOLDERS: u64 = SYNTH | 3;
const Q_KEYMAP: u64 = SYNTH | 4;
// A share whose folder cannot be opened is still listed, under this qid path plus its place.
const Q_ABSENT_SHARE: u64 = SYNTH | 0x100;
// A host file's qid path: its device's index + 1 among the devices seen, in bits 56..62, over the
// inode, when the inode fits and a slot is free; otherwise one of `numbers`, under the top byte REMAP. Never the share: two shares can reach one file (one inside the other), and the
// guest knows a file by its qid.
const REMAP: u64 = 0x7F << 56;
const DEV_SLOTS: usize = 126;

/// What every session of the line shares.
pub struct Shared {
    shares: Arc<Shares>,
    pasteboard: Arc<dyn Pasteboard>,
    board: Board,
    counts: Counts,
    keymap: Arc<Keymap>,
    pub log: Arc<Log>,
    locks: Locks,
    sessions: AtomicU64,
    remap: Mutex<Numbers>,
    devs: Mutex<Vec<u64>>,
    started: (u64, u64),
    files: Arc<Meter>,
    bytes: Arc<Meter>,
    queues: Arc<Meter>,
    channels: Arc<Meter>,
    pub stack: usize,
}

// Half of what this process may have open: the rest is the app's own.
fn files_max() -> usize {
    let mut have = libc::rlimit {
        rlim_cur: 0,
        rlim_max: 0,
    };
    // SAFETY: a limit's number and a struct of the right type.
    unsafe { libc::getrlimit(libc::RLIMIT_NOFILE, &mut have) };
    FILES_MAX.min((have.rlim_cur / 2) as usize)
}

impl Shared {
    pub fn new(
        shares: Arc<Shares>,
        pasteboard: Arc<dyn Pasteboard>,
        keymap: Arc<Keymap>,
        log: Arc<Log>,
    ) -> Shared {
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default();
        Shared {
            shares,
            board: Board::new(pasteboard.clone(), SNARF_MAX),
            counts: Counts::new(pasteboard.clone()),
            pasteboard,
            keymap,
            log,
            locks: Locks::default(),
            sessions: AtomicU64::new(0),
            remap: Mutex::new(Numbers::new()),
            devs: Mutex::new(Vec::new()),
            started: (now.as_secs(), now.subsec_nanos() as u64),
            files: Meter::new(files_max(), None),
            bytes: Meter::new(BYTES_MAX, None),
            queues: Meter::new(QUEUES_MAX, None),
            channels: Meter::new(CHANNELS_MAX, None),
            stack: STACK,
        }
    }

    /// Room for one more channel's session, until that has ended.
    pub fn channel(&self) -> Option<Taken> {
        self.channels.take(1)
    }

    /// What a channel sent and its session has not read yet: its own part, and `max` bytes of what all have.
    pub fn queue(&self, max: usize) -> Queue {
        Queue::new(QUEUE_OWN, Meter::new(max, Some(self.queues.clone())))
    }

    #[cfg(test)]
    pub fn queues_hold(&mut self, bytes: usize) {
        self.queues = Meter::new(bytes, None);
    }

    /// Everything that the sessions share is another's.
    #[cfg(test)]
    pub fn all_taken(&self) -> [Taken; 2] {
        [&self.bytes, &self.queues].map(|m| m.take(m.max()).unwrap())
    }

    fn root(&self, share: usize) -> Result<OpenRoot, u32> {
        self.shares.root(share)
    }

    /// Nobody waits any more. True when the question was not answered yet, and it never will be.
    fn forget(&self, of: Text, who: u64, ask: u64) -> bool {
        match of {
            Text::Snarf => self.board.forget(who, ask),
            Text::Keymap => self.keymap.forget(who, ask),
        }
    }

    fn qpath(&self, dev: u64, ino: u64) -> u64 {
        if ino < 1 << 56 {
            let mut d = self.devs.lock().unwrap_or_else(|e| e.into_inner());
            let slot = match d.iter().position(|&x| x == dev) {
                Some(i) => Some(i),
                None if d.len() < DEV_SLOTS => {
                    d.push(dev);
                    Some(d.len() - 1)
                }
                None => None,
            };
            if let Some(i) = slot {
                return ((i as u64 + 1) << 56) | ino;
            }
        }
        let mut t = self.remap.lock().unwrap_or_else(|e| e.into_inner());
        REMAP | t.of((dev, ino))
    }
}

/// The files that are a text of the Mac's.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Text {
    Snarf,
    Keymap,
}

impl Text {
    fn name(self) -> &'static str {
        match self {
            Text::Snarf => "snarf",
            Text::Keymap => "keymap",
        }
    }

    fn qid(self) -> Qid {
        let path = match self {
            Text::Snarf => Q_SNARF,
            Text::Keymap => Q_KEYMAP,
        };
        synth_qid(path, false)
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
enum Node {
    Root,
    Text(Text),
    Folders,
    Host { share: usize, rel: Rel },
}

struct Dirent {
    name: Vec<u8>,
    dtype: u8,
    qid: Qid,
}

enum Open {
    No,
    /// A directory: the host one's descriptor (none for a synthetic one), and the listing taken
    /// at the read from offset 0.
    Dir {
        fd: Option<HostFile>,
        list: Option<(Vec<Dirent>, Taken)>,
    },
    /// A text for reading: the one taken at the read from offset 0, and the question for the next that
    /// has no answer yet. Of `snarf`, which can be long, never both.
    TextRead {
        of: Text,
        snap: Option<(Arc<Vec<u8>>, Taken)>,
        asked: Option<u64>,
    },
    /// `snarf` for writing: what is written, set on the pasteboard at the clunk. Once a write was
    /// refused, why: a part of a text is never set, and what had arrived is let go at once.
    SnarfWrite(Result<(Vec<u8>, Taken), u32>),
    File {
        fd: HostFile,
        read: bool,
        write: bool,
        append: bool,
    },
}

/// A host file or directory that a fid has open, counted.
struct HostFile {
    open: Opened,
    _one: Taken,
}

/// What a path costs the app: its names, and what each takes beside its bytes.
fn cost(rel: &[Vec<u8>]) -> usize {
    rel.iter().map(|name| NAME_COST + name.len()).sum()
}

struct Fid {
    node: Node,
    /// At least FID_COST and the cost of the node's path.
    room: Taken,
    /// The attach's n_uname: the owner every file reports.
    uid: u32,
    open: Open,
    /// The file, if this was made from a fid that had it open: whatever has its name by now.
    of: Option<FileId>,
}

impl Fid {
    /// The file that this has open, or else the one it was made from; None where only its name says.
    fn file(&self) -> Result<Option<FileId>, u32> {
        Ok(match &self.open {
            Open::File { fd, .. } | Open::Dir { fd: Some(fd), .. } => {
                Some(folder::id(&folder::fstat(fd.open.fd()?.as_raw_fd())?))
            }
            _ => self.of,
        })
    }

    /// The path from `dir` to what this names, if that is `dir` or below it.
    fn below(&self, share: usize, dir: &[Vec<u8>]) -> Option<&[Vec<u8>]> {
        match &self.node {
            Node::Host { share: s, rel } if *s == share => rel.strip_prefix(dir),
            _ => None,
        }
    }
}

/// A read of a text whose reply waits for the answer to `ask`.
struct Later {
    ask: u64,
    tag: u16,
    offset: u64,
    room: usize,
}

/// The answer to the question `ask`: a text, counted for the session that asked, or an errno.
pub struct Answer {
    ask: u64,
    text: Result<(Arc<Vec<u8>>, Taken), u32>,
}

/// Where an answer goes: to the session that asked, which is `told` it.
pub type Tell = Arc<dyn Fn(Answer) + Send + Sync>;

/// The part of a text that a read gets.
fn part(text: &[u8], offset: u64, room: usize) -> &[u8] {
    let at = offset.min(text.len() as u64) as usize;
    &text[at..(at + room).min(text.len())]
}

pub struct Session {
    shared: Arc<Shared>,
    tell: Tell,
    /// The number of the last question.
    asks: u64,
    /// The questions that have no answer yet, and which text each is for.
    asking: Vec<(u64, Text)>,
    later: Vec<Later>,
    chan: u32,
    id: u64,
    msize: u32,
    fids: HashMap<u32, Fid>,
    files: Arc<Meter>,
    bytes: Arc<Meter>,
    buf: Vec<u8>,
    reply: Vec<u8>,
    /// For `buf`, `reply` and the replies that are being sent, if they are larger than every session's are
    /// at first.
    room: Option<Taken>,
}

impl Drop for Session {
    fn drop(&mut self) {
        self.shared.locks.release_session(self.id);
        for &(ask, of) in &self.asking {
            self.shared.forget(of, self.id, ask);
        }
    }
}

fn host_mode(st: &libc::stat, read_only: bool) -> u32 {
    let m = st.st_mode as u32;
    let mut owner = m & 0o700;
    if read_only {
        owner &= !0o200;
    }
    (m & S_IFMT) | owner
}

impl Session {
    pub fn new(chan: u32, shared: Arc<Shared>, tell: Tell) -> Session {
        let id = shared.sessions.fetch_add(1, Ordering::Relaxed) + 1;
        let half = |of: &Arc<Meter>| Meter::new(of.max() / 2, Some(of.clone()));
        Session {
            files: half(&shared.files),
            bytes: half(&shared.bytes),
            asking: Vec::new(),
            shared,
            tell,
            asks: 0,
            later: Vec::new(),
            chan,
            id,
            msize: MSIZE_FIRST,
            fids: HashMap::new(),
            buf: Vec::new(),
            reply: vec![0; MSIZE_FIRST as usize],
            room: None,
        }
    }

    fn log(&self, what: &str) {
        self.shared.log.line(&format!("chan {} {what}", self.chan));
    }

    /// Bytes of the channel's stream in; every whole request answered, in order, through `send`, but
    /// for a read that waits for a text (`told`). An error is a stream that is not 9P, and the
    /// caller closes the channel.
    pub fn feed(&mut self, data: &[u8], send: &mut dyn FnMut(&[u8])) -> Result<(), String> {
        self.buf.extend_from_slice(data);
        let buf = std::mem::take(&mut self.buf);
        let mut out = Vec::new();
        let mut at = 0;
        let mut result = Ok(());
        while buf.len() - at >= 4 {
            let size = u32::from_le_bytes([buf[at], buf[at + 1], buf[at + 2], buf[at + 3]]);
            if (size as usize) < P9_HDR_LEN || size > self.msize.max(MSIZE_FIRST) {
                result = Err(format!("9P size {size}"));
                break;
            }
            if buf.len() - at < size as usize {
                break;
            }
            self.answer(&buf[at..at + size as usize], &mut out);
            at += size as usize;
            // A few bytes can ask for as much as a reply holds, and many such requests come at once.
            if out.len() >= REPLIES {
                send(&out);
                out.clear();
            }
        }
        if !out.is_empty() {
            send(&out);
        }
        self.buf = buf;
        self.buf.drain(..at);
        // What it grew to is held for as long as there is room for it, and no longer.
        self.buf.shrink_to(self.msize.max(MSIZE_FIRST) as usize);
        result
    }

    fn answer(&mut self, msg: &[u8], out: &mut Vec<u8>) {
        let (t, tag) = (msg[4], u16::from_le_bytes([msg[5], msg[6]]));
        let n = match self.handle(t, tag, msg) {
            Ok(n) => n,
            Err(e) => {
                build_rlerror(&mut self.reply, tag, e).expect("an Rlerror fits any reply buffer")
            }
        };
        out.extend_from_slice(&self.reply[..n]);
    }

    // A fid in a folder that is not shared any more names nothing, whatever it has open: each request
    // but the clunk begins here.
    fn fid(&self, fid: u32) -> Result<&Fid, u32> {
        let f = self.fids.get(&fid).ok_or(E_BADF)?;
        if let Node::Host { share, .. } = &f.node {
            self.shared.shares.stands(*share)?;
        }
        Ok(f)
    }

    fn fid_mut(&mut self, fid: u32) -> Result<&mut Fid, u32> {
        self.fid(fid)?;
        self.fids.get_mut(&fid).ok_or(E_BADF)
    }

    /// The length of the reply; 0 where it comes later.
    fn handle(&mut self, t: u8, tag: u16, msg: &[u8]) -> Result<usize, u32> {
        let proto = |_| E_PROTO;
        match t {
            P9_TVERSION => self.version(tag, parse_tversion(msg).map_err(proto)?),
            P9_TATTACH => self.attach(tag, parse_tattach(msg).map_err(proto)?),
            P9_TWALK => self.walk(tag, parse_twalk(msg).map_err(proto)?),
            P9_TLOPEN => self.lopen(tag, parse_tlopen(msg).map_err(proto)?),
            P9_TREAD => self.read(tag, parse_tread(msg).map_err(proto)?),
            P9_TWRITE => self.write(tag, parse_twrite(msg).map_err(proto)?),
            P9_TCLUNK => self.clunk(tag, parse_tclunk(msg).map_err(proto)?.fid),
            P9_TGETATTR => self.getattr(tag, parse_tgetattr(msg).map_err(proto)?),
            P9_TSETATTR => self.setattr(tag, parse_tsetattr(msg).map_err(proto)?),
            P9_TREADDIR => self.readdir(tag, parse_treaddir(msg).map_err(proto)?),
            P9_TSTATFS => self.statfs(tag, parse_tfid_only(msg).map_err(proto)?),
            P9_TFSYNC => self.fsync(tag, parse_tfsync(msg).map_err(proto)?.fid),
            P9_TREADLINK => self.readlink(tag, parse_tfid_only(msg).map_err(proto)?),
            P9_TLCREATE => self.lcreate(tag, parse_tlcreate(msg).map_err(proto)?),
            P9_TMKDIR => self.mkdir(tag, parse_tmkdir(msg).map_err(proto)?),
            P9_TSYMLINK => self.symlink(tag, parse_tsymlink(msg).map_err(proto)?),
            P9_TMKNOD => self.no_new_kind(parse_tmknod(msg).map_err(proto)?.dfid),
            P9_TLINK => self.no_new_kind(parse_tlink(msg).map_err(proto)?.dfid),
            P9_TRENAME => {
                let a = parse_trename(msg).map_err(proto)?;
                self.rename(tag, P9_RRENAME, Moved::Fid(a.fid), a.dfid, a.name)
            }
            P9_TRENAMEAT => {
                let a = parse_trenameat(msg).map_err(proto)?;
                self.rename(
                    tag,
                    P9_RRENAMEAT,
                    Moved::Name(a.olddirfid, a.oldname),
                    a.newdirfid,
                    a.newname,
                )
            }
            P9_TUNLINKAT => self.unlinkat(tag, parse_tunlinkat(msg).map_err(proto)?),
            P9_TLOCK => self.lock(tag, parse_tlock(msg).map_err(proto)?),
            P9_TGETLOCK => self.getlock(tag, parse_tgetlock(msg).map_err(proto)?),
            // Requests are answered in order, so the one flushed was answered before this, or it
            // waits for a text and has no answer any more.
            P9_TFLUSH => {
                let old = parse_tflush(msg).map_err(proto)?.oldtag;
                self.later.retain(|l| l.tag != old);
                self.forget();
                build_rflush(&mut self.reply, tag).map_err(|_| E_IO)
            }
            _ => {
                self.log(&format!("unanswered T{t}"));
                Err(E_OPNOTSUPP)
            }
        }
    }

    fn version(&mut self, tag: u16, a: TversionArgs<'_>) -> Result<usize, u32> {
        // A Tversion begins the session again: every fid is clunked and each clunk's effects
        // run, as version(5)'s "clunked automatically" and lib9p's fid teardown have it -- the
        // hangup's rule, so a write to snarf the guest never clunked sets the pasteboard.
        self.clunk_all("version: ");
        self.later.clear();
        self.forget();
        self.shared.locks.release_session(self.id);
        self.log(&format!(
            "version msize={} {}",
            a.msize,
            repr(&latin1(a.version))
        ));
        let ok = a.version == b"9P2000.L" && a.msize >= MSIZE_MIN;
        self.msize = a.msize.clamp(MSIZE_MIN, MSIZE_MAX);
        self.room = None;
        if self.msize > MSIZE_FIRST {
            self.room = self.bytes.take(3 * self.msize as usize);
            if self.room.is_none() {
                self.msize = MSIZE_FIRST;
            }
        }
        self.reply = vec![0; self.msize.max(MSIZE_FIRST) as usize];
        let version: &[u8] = if ok { b"9P2000.L" } else { b"unknown" };
        build_rversion(&mut self.reply, tag, self.msize, version).map_err(|_| E_IO)
    }

    fn attach(&mut self, tag: u16, a: TattachArgs<'_>) -> Result<usize, u32> {
        self.log(&format!(
            "attach n_uname={} uname={} aname={}",
            a.n_uname,
            repr(&latin1(a.uname)),
            repr(&latin1(a.aname))
        ));
        // Other anames are reserved for later trees.
        if !a.aname.is_empty() {
            return Err(E_NOENT);
        }
        // Every file is the attacher's: an attach that names no one has no one to report.
        if a.n_uname == P9_NOFID {
            return Err(E_INVAL);
        }
        if self.fids.contains_key(&a.fid) {
            return Err(E_EXIST);
        }
        let room = self.bytes.take(FID_COST).ok_or(E_NOMEM)?;
        self.fids.insert(
            a.fid,
            Fid {
                node: Node::Root,
                room,
                uid: a.n_uname,
                open: Open::No,
                of: None,
            },
        );
        build_rattach(&mut self.reply, tag, &synth_qid(Q_ROOT, true)).map_err(|_| E_IO)
    }

    // ------------------------------------------------------------------------------------------
    // Nodes: a qid, a step of a walk, an attribute set.

    fn host_qid(&self, st: &libc::stat) -> Qid {
        let kind = if folder::is_dir(st) {
            P9_QTDIR
        } else if folder::is_link(st) {
            P9_QTSYMLINK
        } else {
            P9_QTFILE
        };
        Qid {
            kind,
            version: qid_version(st),
            path: self.shared.qpath(st.st_dev as u32 as u64, st.st_ino),
        }
    }

    // Counted before it is opened: the last descriptors are the app's own.
    fn open_one(&self) -> Result<Taken, u32> {
        self.files.take(1).ok_or(E_NFILE)
    }

    fn keep(&self, share: usize, fd: OwnedFd, one: Taken) -> Result<HostFile, u32> {
        let open = self.shared.shares.opened(share, fd)?;
        Ok(HostFile { open, _one: one })
    }

    /// The version of `snarf` is the pasteboard's change count (operator vote, 2026-12-29), its low 32 bits,
    /// and 0 where that is not known. A listing says 0, as of any file.
    fn text_qid(&self, of: Text) -> Qid {
        let version = match of {
            Text::Snarf => self.shared.counts.count() as u32,
            Text::Keymap => 0,
        };
        Qid { version, ..of.qid() }
    }

    fn share_qid(&self, share: usize) -> Qid {
        match self.shared.shares.look(share).and_then(|r| r.lstat(&[])) {
            Ok(st) => self.host_qid(&st),
            Err(_) => synth_qid(Q_ABSENT_SHARE + share as u64, true),
        }
    }

    fn step(&self, node: &Node, name: &[u8]) -> Result<(Node, Qid), u32> {
        if name == b".." {
            return Ok(match node {
                Node::Root | Node::Folders => (Node::Root, synth_qid(Q_ROOT, true)),
                Node::Text(_) => return Err(E_NOTDIR),
                Node::Host { rel, .. } if rel.is_empty() => {
                    (Node::Folders, synth_qid(Q_FOLDERS, true))
                }
                Node::Host { share, rel } => {
                    let up = rel[..rel.len() - 1].to_vec();
                    let r = self.shared.root(*share)?;
                    let q = self.host_qid(&r.lstat(&up)?);
                    (
                        Node::Host {
                            share: *share,
                            rel: up,
                        },
                        q,
                    )
                }
            });
        }
        if !name_ok(name) {
            return Err(E_NOENT);
        }
        match node {
            Node::Root => match name {
                b"snarf" => Ok((Node::Text(Text::Snarf), self.text_qid(Text::Snarf))),
                b"keymap" => Ok((Node::Text(Text::Keymap), Text::Keymap.qid())),
                b"folders" => Ok((Node::Folders, synth_qid(Q_FOLDERS, true))),
                _ => Err(E_NOENT),
            },
            Node::Text(_) => Err(E_NOTDIR),
            Node::Folders => {
                let i = self.shared.shares.find(name).ok_or(E_NOENT)?;
                let r = self.shared.shares.look(i)?;
                let q = self.host_qid(&r.lstat(&[])?);
                Ok((
                    Node::Host {
                        share: i,
                        rel: Vec::new(),
                    },
                    q,
                ))
            }
            Node::Host { share, rel } => {
                let r = self.shared.root(*share)?;
                // A link is never walked through, and the guest reads it and resolves it itself:
                // the lstat opens `rel` with O_DIRECTORY | O_NOFOLLOW_ANY, so a step past a link
                // is ELOOP and one past a file ENOTDIR.
                let mut next = rel.clone();
                next.push(name.to_vec());
                let q = self.host_qid(&r.lstat(&next)?);
                Ok((
                    Node::Host {
                        share: *share,
                        rel: next,
                    },
                    q,
                ))
            }
        }
    }

    fn synth_attr(&self, node: &Node, uid: u32) -> Attr {
        let (qid, mode) = match node {
            // Nothing is created in / or folders/ from here: what is shared is the person's to say.
            Node::Root => (synth_qid(Q_ROOT, true), S_IFDIR | 0o500),
            Node::Folders => (synth_qid(Q_FOLDERS, true), S_IFDIR | 0o500),
            Node::Text(Text::Keymap) => (Text::Keymap.qid(), S_IFREG | 0o400),
            _ => (self.text_qid(Text::Snarf), S_IFREG | 0o600),
        };
        let t = match node {
            Node::Folders => self.shared.shares.changed(),
            _ => self.shared.started,
        };
        Attr {
            valid: P9_GETATTR_BASIC | P9_GETATTR_BTIME,
            qid,
            mode,
            uid,
            gid: uid,
            nlink: if mode & S_IFDIR != 0 { 2 } else { 1 },
            blksize: 4096,
            atime: t,
            mtime: t,
            ctime: t,
            btime: t,
            ..Attr::default()
        }
    }

    fn host_attr(&self, st: &libc::stat, uid: u32, read_only: bool) -> Attr {
        Attr {
            valid: P9_GETATTR_BASIC | P9_GETATTR_BTIME,
            qid: self.host_qid(st),
            mode: host_mode(st, read_only),
            uid,
            gid: uid,
            nlink: st.st_nlink as u64,
            rdev: 0,
            size: st.st_size.max(0) as u64,
            blksize: st.st_blksize.max(0) as u64,
            blocks: st.st_blocks.max(0) as u64,
            atime: folder::time(st.st_atime, st.st_atime_nsec),
            mtime: folder::time(st.st_mtime, st.st_mtime_nsec),
            ctime: folder::time(st.st_ctime, st.st_ctime_nsec),
            btime: folder::time(st.st_birthtime, st.st_birthtime_nsec),
            gen: 0,
            data_version: 0,
        }
    }

    // ------------------------------------------------------------------------------------------
    // Walk, open, read, write, clunk.

    fn walk(&mut self, tag: u16, a: TwalkArgs<'_>) -> Result<usize, u32> {
        let names = &a.names[..a.nwname as usize];
        let from = self.fids.get(&a.fid).map(|f| self.node_name(&f.node));
        let walked = self.walk_from(a.fid, a.newfid, names);
        // Where each walk began: one from a fid held below a directory the Mac replaced reads
        // apart from one that came down from the root again.
        self.log(&format!(
            "walk {} [{}] -> {}",
            from.as_deref().map_or_else(|| String::from("no fid"), repr),
            names
                .iter()
                .map(|n| repr(&latin1(n)))
                .collect::<Vec<_>>()
                .join(", "),
            match &walked {
                Ok(qids) => format!("{} of {}", qids.len(), names.len()),
                Err(e) => format!("errno {e}"),
            }
        ));
        build_rwalk(&mut self.reply, tag, &walked?).map_err(|_| E_IO)
    }

    fn walk_from(&mut self, fid: u32, newfid: u32, names: &[&[u8]]) -> Result<Vec<Qid>, u32> {
        let f = self.fid(fid)?;
        // An open fid goes nowhere, but another may be made of it: the guest's kernel takes the locks
        // that are a process's own through one (ARCHITECTURE 9.6.11).
        if !matches!(f.open, Open::No) && (!names.is_empty() || newfid == fid) {
            return Err(E_BADF);
        }
        if newfid != fid && self.fids.contains_key(&newfid) {
            return Err(E_EXIST);
        }
        let of = if names.is_empty() { f.file()? } else { None };
        let (mut node, uid) = (f.node.clone(), f.uid);
        let mut qids = Vec::with_capacity(names.len());
        for name in names {
            match self.step(&node, name) {
                Ok((n, q)) => {
                    node = n;
                    qids.push(q);
                }
                // The first step's failure is the walk's; a later one ends it with the prefix.
                Err(e) if qids.is_empty() => return Err(e),
                Err(_) => break,
            }
        }
        if qids.len() == names.len() {
            let path = match &node {
                Node::Host { rel, .. } => cost(rel),
                _ => 0,
            };
            let room = self.bytes.take(FID_COST + path).ok_or(E_NOMEM)?;
            self.fids.insert(
                newfid,
                Fid {
                    node,
                    room,
                    uid,
                    open: Open::No,
                    of,
                },
            );
        }
        Ok(qids)
    }

    /// The node's path in the tree, as the record names it.
    fn node_name(&self, node: &Node) -> String {
        match node {
            Node::Root => String::from("/"),
            Node::Text(of) => String::from(of.name()),
            Node::Folders => String::from("folders"),
            Node::Host { share, rel } => {
                let mut s = format!("folders/{}", self.shared.shares.name(*share));
                for c in rel {
                    s.push('/');
                    s.push_str(&latin1(c));
                }
                s
            }
        }
    }

    fn lopen(&mut self, tag: u16, a: TlopenArgs) -> Result<usize, u32> {
        let f = self.fid(a.fid)?;
        if !matches!(f.open, Open::No) {
            return Err(E_BADF);
        }
        let acc = a.flags & 3;
        let node = f.node.clone();
        let (open, qid) = match &node {
            Node::Root | Node::Folders => {
                if acc != 0 {
                    return Err(E_ISDIR);
                }
                let q = synth_qid(
                    if node == Node::Root {
                        Q_ROOT
                    } else {
                        Q_FOLDERS
                    },
                    true,
                );
                (
                    Open::Dir {
                        fd: None,
                        list: None,
                    },
                    q,
                )
            }
            Node::Text(of) => {
                let of = *of;
                let open = match acc {
                    0 => Open::TextRead { of, snap: None, asked: None },
                    1 if of == Text::Keymap => return Err(E_ACCES),
                    1 => {
                        let (buf, held) = (Vec::new(), self.bytes.take(0).ok_or(E_NOMEM)?);
                        if !self.shared.pasteboard.can_set() {
                            return Err(E_IO);
                        }
                        Open::SnarfWrite(Ok((buf, held)))
                    }
                    // A file that is an offer in each direction is never both at once.
                    2 => return Err(E_ACCES),
                    _ => return Err(E_INVAL),
                };
                (open, self.text_qid(of))
            }
            Node::Host { share, rel } => {
                let r = self.shared.root(*share)?;
                let st = r.lstat(rel)?;
                if folder::is_link(&st) {
                    return Err(E_LOOP);
                }
                if folder::is_dir(&st) {
                    if acc != 0 {
                        return Err(E_ISDIR);
                    }
                    let one = self.open_one()?;
                    let fd = r.dir(rel)?;
                    let q = self.host_qid(&folder::fstat(fd.as_raw_fd())?);
                    let fd = self.keep(*share, fd, one)?;
                    (
                        Open::Dir {
                            fd: Some(fd),
                            list: None,
                        },
                        q,
                    )
                } else if folder::is_reg(&st) {
                    let flags = folder::mac_open_flags(a.flags)?;
                    if r.read_only && (acc != 0 || flags & libc::O_TRUNC != 0) {
                        return Err(E_ROFS);
                    }
                    let one = self.open_one()?;
                    let fd = r.open_at(rel, flags)?;
                    let st = folder::fstat(fd.as_raw_fd())?;
                    // The name may have changed under the walk: only a regular file is opened.
                    if !folder::is_reg(&st) {
                        return Err(E_PERM);
                    }
                    let q = self.host_qid(&st);
                    let open = Open::File {
                        fd: self.keep(*share, fd, one)?,
                        read: acc != 1,
                        write: acc != 0,
                        append: flags & libc::O_APPEND != 0,
                    };
                    (open, q)
                } else {
                    // A fifo, socket or device: opening it would hand the guest the host's.
                    return Err(E_PERM);
                }
            }
        };
        self.fid_mut(a.fid)?.open = open;
        build_rlopen(&mut self.reply, tag, &qid, 0).map_err(|_| E_IO)
    }

    fn read(&mut self, tag: u16, a: TreadArgs) -> Result<usize, u32> {
        let room = (a.count as usize).min(self.msize as usize - IOHDR);
        let f = self.fid_mut(a.fid)?;
        let data: Vec<u8> = match &mut f.open {
            Open::No | Open::SnarfWrite(_) => return Err(E_BADF),
            Open::Dir { .. } => return Err(E_ISDIR),
            Open::TextRead { of, snap, asked } => match snap {
                Some((text, _)) if a.offset != 0 && asked.is_none() => part(text, a.offset, room).to_vec(),
                _ => {
                    let (of, standing) = (*of, *asked);
                    let had = match of {
                        Text::Snarf => {
                            *snap = None;
                            None
                        }
                        // The next is one that is not this. It is kept for the read after a flush too.
                        Text::Keymap => snap.as_ref().map(|(text, _)| text.clone()),
                    };
                    return self.read_later(of, standing, had, tag, &a, room);
                }
            },
            Open::File { fd, read, .. } => {
                if !*read {
                    return Err(E_BADF);
                }
                let fd = fd.open.fd()?;
                let mut b = vec![0u8; room];
                let n = folder::pread(fd.as_raw_fd(), &mut b, a.offset)?;
                b.truncate(n);
                b
            }
        };
        build_rread(&mut self.reply, tag, &data).map_err(|_| E_IO)
    }

    /// An answer may be long in coming, and this session has other requests meanwhile. A fid has one
    /// question at a time, and what is read from it until the answer comes waits for that one: so it gets
    /// one text.
    fn read_later(
        &mut self,
        of: Text,
        standing: Option<u64>,
        had: Option<Arc<Vec<u8>>>,
        tag: u16,
        a: &TreadArgs,
        room: usize,
    ) -> Result<usize, u32> {
        if self.later.len() >= LATER_MAX {
            return Err(E_NOMEM);
        }
        let ask = match standing {
            Some(ask) => ask,
            None => {
                if self.asking.iter().filter(|a| a.1 == of).count() >= ASKS_OWN {
                    return Err(E_NOMEM);
                }
                let (ask, tell, bytes) = (self.asks + 1, self.tell.clone(), self.bytes.clone());
                // The text counts for this session before it is in its queue, and until it is dropped.
                let hear = move |said: Said| {
                    let text = said.and_then(|text| match bytes.take(text.len()) {
                        Some(held) => Ok((text, held)),
                        None => Err(E_NOMEM),
                    });
                    tell(Answer { ask, text });
                };
                let is_put = match of {
                    Text::Snarf => self.shared.board.ask(self.id, ask, hear),
                    Text::Keymap => {
                        self.shared.keymap.ask(self.id, ask, had, hear);
                        true
                    }
                };
                if !is_put {
                    return Err(E_NOMEM);
                }
                self.asks = ask;
                self.asking.push((ask, of));
                if let Open::TextRead { asked, .. } = &mut self.fid_mut(a.fid)?.open {
                    *asked = Some(ask);
                }
                ask
            }
        };
        self.later.push(Later {
            ask,
            tag,
            offset: a.offset,
            room,
        });
        Ok(0)
    }

    /// The questions that no read waits for any more are not put, or are given up. The next read of such
    /// a fid asks again.
    fn forget(&mut self) {
        let (id, later, shared) = (self.id, &self.later, &self.shared);
        let gone = |&(ask, of): &(u64, Text)| {
            (!later.iter().any(|l| l.ask == ask) && shared.forget(of, id, ask)).then_some(ask)
        };
        let gone: Vec<u64> = self.asking.iter().filter_map(gone).collect();
        self.asking.retain(|(ask, _)| !gone.contains(ask));
        for f in self.fids.values_mut() {
            if let Open::TextRead { asked, .. } = &mut f.open {
                *asked = asked.filter(|ask| !gone.contains(ask));
            }
        }
    }

    /// An answer: the reads that wait for it are answered through `send`. Where the fid has been clunked
    /// since, it is not theirs any more.
    pub fn told(&mut self, a: Answer, send: &mut dyn FnMut(&[u8])) {
        let Answer { ask, text } = a;
        self.asking.retain(|a| a.0 != ask);
        // A read that was flushed when its answer was on its way leaves the file as it was: what
        // nobody got is not what the next read of a layout waits to see the end of.
        let waited = self.later.iter().any(|l| l.ask == ask);
        let mut answer: Result<&[u8], u32> = Err(E_BADF);
        for f in self.fids.values_mut() {
            let Open::TextRead { of, snap, asked } = &mut f.open else {
                continue;
            };
            if *asked != Some(ask) {
                continue;
            }
            *asked = None;
            if !waited {
                break;
            }
            let said = match &text {
                Ok((t, _)) => format!("{} bytes", t.len()),
                Err(e) => format!("refused: errno {e}"),
            };
            self.shared
                .log
                .line(&format!("chan {} {} read {said}", self.chan, of.name()));
            answer = match text {
                Ok(held) => Ok(&snap.insert(held).0),
                Err(e) => Err(e),
            };
            break;
        }
        let mut out = Vec::new();
        for l in self.later.iter().filter(|l| l.ask == ask) {
            let n = answer
                .and_then(|t| {
                    build_rread(&mut self.reply, l.tag, part(t, l.offset, l.room)).map_err(|_| E_IO)
                })
                .unwrap_or_else(|e| {
                    build_rlerror(&mut self.reply, l.tag, e).expect("an Rlerror fits any reply buffer")
                });
            out.extend_from_slice(&self.reply[..n]);
            if out.len() >= REPLIES {
                send(&out);
                out.clear();
            }
        }
        if !out.is_empty() {
            send(&out);
        }
        self.later.retain(|l| l.ask != ask);
    }

    fn write(&mut self, tag: u16, a: TwriteArgs<'_>) -> Result<usize, u32> {
        let f = self.fid_mut(a.fid)?;
        let n = match &mut f.open {
            Open::SnarfWrite(text) => {
                let (buf, held) = text.as_mut().map_err(|e| *e)?;
                let refused = if buf.len() + a.data.len() > SNARF_MAX {
                    Some(E_FBIG)
                } else if !held.more(a.data.len()) {
                    Some(E_NOMEM)
                } else {
                    None
                };
                if let Some(e) = refused {
                    *text = Err(e);
                    return Err(e);
                }
                buf.extend_from_slice(a.data);
                a.data.len()
            }
            Open::File {
                fd,
                write: true,
                append,
                ..
            } => folder::write_at(fd.open.fd()?.as_raw_fd(), a.data, a.offset, *append)?,
            _ => return Err(E_BADF),
        };
        build_rwrite(&mut self.reply, tag, n as u32).map_err(|_| E_IO)
    }

    fn clunk(&mut self, tag: u16, fid: u32) -> Result<usize, u32> {
        let f = self.fids.remove(&fid).ok_or(E_BADF)?;
        if !self.clunked(fid, f, "") {
            return Err(E_IO);
        }
        build_rclunk(&mut self.reply, tag).map_err(|_| E_IO)
    }

    /// The channel hung up: every fid it still holds is clunked and each clunk's effects run, as
    /// Plan 9's lib9p destroys a connection's fids -- so a write to snarf the guest never clunked
    /// sets it. The record ends with the count, even of none: past that line every effect of the
    /// hangup is recorded.
    pub fn hangup(&mut self) {
        let n = self.clunk_all("hangup: ");
        self.log(&format!("hangup: {n} fid(s)"));
    }

    /// Every fid the session holds, clunked lowest first (so the order does not hang on the
    /// map's), each clunk's effects run and recorded headed by `how`. The count clunked.
    fn clunk_all(&mut self, how: &str) -> usize {
        let mut held: Vec<u32> = self.fids.keys().copied().collect();
        held.sort_unstable();
        for &fid in &held {
            if let Some(f) = self.fids.remove(&fid) {
                self.clunked(fid, f, how);
            }
        }
        held.len()
    }

    /// A fid's clunk: its locks go, a read of a layout does not wait for the next one any more, and a
    /// write to snarf sets the pasteboard, but for one that was refused in part: its writer has heard so,
    /// and the pasteboard keeps what it has. `how` heads the
    /// record of a clunk the hangup or a Tversion made. False when the pasteboard did not take it.
    fn clunked(&mut self, fid: u32, f: Fid, how: &str) -> bool {
        self.shared.locks.release_fid(self.id, fid);
        if let Open::TextRead { of: Text::Keymap, asked: Some(ask), .. } = f.open {
            self.shared.keymap.close(self.id, ask);
        }
        if let Open::SnarfWrite(text) = f.open {
            let Ok((buf, _held)) = text else {
                self.log(&format!("{how}snarf not set: a write to it was refused"));
                return true;
            };
            let set = self.shared.pasteboard.set_text(&buf);
            if self.shared.log.kept() {
                let text = String::from_utf8_lossy(&buf);
                self.log(&format!("{how}snarf set {} bytes {}", text.len(), repr(&text)));
            }
            if !set {
                self.log(&format!("{how}the pasteboard refused the text"));
            }
            return set;
        }
        true
    }

    // ------------------------------------------------------------------------------------------
    // Attributes, directories, the file system.

    fn getattr(&mut self, tag: u16, fid: u32) -> Result<usize, u32> {
        let f = self.fid(fid)?;
        let attr = match &f.node {
            Node::Host { share, rel } => {
                let r = self.shared.root(*share)?;
                // An open file is asked through its descriptor: a rename since does not lose it.
                let st = match &f.open {
                    Open::File { fd, .. } | Open::Dir { fd: Some(fd), .. } => {
                        folder::fstat(fd.open.fd()?.as_raw_fd())?
                    }
                    _ => r.lstat(rel)?,
                };
                self.host_attr(&st, f.uid, r.read_only)
            }
            n => self.synth_attr(n, f.uid),
        };
        build_rgetattr_attr(&mut self.reply, tag, &attr).map_err(|_| E_IO)
    }

    fn setattr(&mut self, tag: u16, a: TsetattrArgs) -> Result<usize, u32> {
        let f = self.fid(a.fid)?;
        // Ownership is the attacher's, always: a change of it is refused, a no-op allowed.
        if (a.valid & P9_SETATTR_UID != 0 && a.uid != f.uid)
            || (a.valid & P9_SETATTR_GID != 0 && a.gid != f.uid)
        {
            return Err(E_PERM);
        }
        let times = P9_SETATTR_ATIME | P9_SETATTR_MTIME | P9_SETATTR_CTIME;
        let (share, rel) = match &f.node {
            Node::Host { share, rel } => (*share, rel.clone()),
            Node::Text(Text::Snarf) => {
                // `> snarf` may truncate it, and a touch may set its times: nothing to keep.
                if a.valid & P9_SETATTR_MODE != 0 || (a.valid & P9_SETATTR_SIZE != 0 && a.size != 0)
                {
                    return Err(E_PERM);
                }
                return build_rsetattr(&mut self.reply, tag).map_err(|_| E_IO);
            }
            _ => {
                if a.valid & (P9_SETATTR_MODE | P9_SETATTR_SIZE | times) != 0 {
                    return Err(E_PERM);
                }
                return build_rsetattr(&mut self.reply, tag).map_err(|_| E_IO);
            }
        };
        let changes =
            a.valid & (P9_SETATTR_MODE | P9_SETATTR_SIZE | P9_SETATTR_ATIME | P9_SETATTR_MTIME);
        let r = self.shared.root(share)?;
        if changes != 0 && r.read_only {
            return Err(E_ROFS);
        }
        let open_fd = match &f.open {
            Open::File { fd, .. } | Open::Dir { fd: Some(fd), .. } => Some(fd.open.fd()?),
            _ => None,
        };
        let parent = if open_fd.is_none() {
            r.parent(&rel)?
        } else {
            None
        };
        if let Some((dir, name)) = &parent {
            r.may_change(dir.as_raw_fd(), name)?;
        }
        let root_fd = if open_fd.is_none() && parent.is_none() {
            Some(r.dir(&[])?)
        } else {
            None
        };
        let target = match (&open_fd, &parent, &root_fd) {
            (Some(fd), _, _) => Target::Fd(fd.as_raw_fd()),
            (None, Some((dir, name)), _) => Target::Name(dir.as_raw_fd(), name),
            (None, None, Some(fd)) => Target::Fd(fd.as_raw_fd()),
            (None, None, None) => unreachable!("the root is opened when there is no parent"),
        };
        if a.valid & P9_SETATTR_MODE != 0 {
            folder::chmod(target, a.mode)?;
        }
        if a.valid & P9_SETATTR_SIZE != 0 {
            match &f.open {
                Open::File {
                    fd, write: true, ..
                } => folder::ftruncate(fd.open.fd()?.as_raw_fd(), a.size)?,
                _ => {
                    let st = r.lstat(&rel)?;
                    if folder::is_dir(&st) {
                        return Err(E_ISDIR);
                    }
                    if !folder::is_reg(&st) {
                        return Err(E_INVAL);
                    }
                    let fd = r.open_at(&rel, libc::O_WRONLY)?;
                    folder::ftruncate(fd.as_raw_fd(), a.size)?;
                }
            }
        }
        if a.valid & (P9_SETATTR_ATIME | P9_SETATTR_MTIME) != 0 {
            let at = (a.valid & P9_SETATTR_ATIME != 0).then(|| {
                (a.valid & P9_SETATTR_ATIME_SET != 0).then_some((a.atime_sec, a.atime_nsec))
            });
            let mt = (a.valid & P9_SETATTR_MTIME != 0).then(|| {
                (a.valid & P9_SETATTR_MTIME_SET != 0).then_some((a.mtime_sec, a.mtime_nsec))
            });
            folder::utimes(target, at, mt)?;
        }
        build_rsetattr(&mut self.reply, tag).map_err(|_| E_IO)
    }

    fn listing(&self, node: &Node, fd: Option<&HostFile>) -> Result<Vec<Dirent>, u32> {
        Ok(match node {
            Node::Root => vec![
                Dirent {
                    name: b"folders".to_vec(),
                    dtype: DT_DIR,
                    qid: synth_qid(Q_FOLDERS, true),
                },
                Dirent {
                    name: b"keymap".to_vec(),
                    dtype: DT_REG,
                    qid: Text::Keymap.qid(),
                },
                Dirent {
                    name: b"snarf".to_vec(),
                    dtype: DT_REG,
                    qid: Text::Snarf.qid(),
                },
            ],
            Node::Folders => {
                let shares = self.shared.shares.placed().into_iter();
                let dirent = |(i, s): (usize, Share)| Dirent {
                    name: s.name.into_bytes(),
                    dtype: DT_DIR,
                    qid: self.share_qid(i),
                };
                shares.map(dirent).collect()
            }
            Node::Host { .. } => {
                let fd = fd.ok_or(E_BADF)?.open.fd()?;
                let dev = folder::fstat(fd.as_raw_fd())?.st_dev as u32 as u64;
                folder::entries(fd.as_raw_fd())?
                    .into_iter()
                    .map(|e| {
                        let kind = match e.dtype {
                            libc::DT_DIR => P9_QTDIR,
                            libc::DT_LNK => P9_QTSYMLINK,
                            _ => P9_QTFILE,
                        };
                        let path = self.shared.qpath(dev, e.ino);
                        Dirent {
                            name: e.name,
                            dtype: e.dtype,
                            qid: Qid {
                                kind,
                                version: 0,
                                path,
                            },
                        }
                    })
                    .collect()
            }
            Node::Text(_) => return Err(E_NOTDIR),
        })
    }

    fn readdir(&mut self, tag: u16, a: TreaddirArgs) -> Result<usize, u32> {
        let f = self.fid(a.fid)?;
        let (fd, have) = match &f.open {
            Open::Dir { fd, list } => (fd.as_ref(), list.is_some()),
            Open::No => return Err(E_BADF),
            _ => return Err(E_NOTDIR),
        };
        // The listing is taken at offset 0, and later offsets continue it: the cookies are its
        // indices, so they stay true however the directory changes meanwhile.
        let fresh = if a.offset == 0 || !have {
            let l = self.listing(&f.node.clone(), fd)?;
            let one = |e: &Dirent| std::mem::size_of::<Dirent>() + e.name.len();
            let held = self.bytes.take(l.iter().map(one).sum()).ok_or(E_NOMEM)?;
            Some((l, held))
        } else {
            None
        };
        let room = (a.count as usize).min(self.msize as usize - IOHDR);
        let f = self.fid_mut(a.fid)?;
        let Open::Dir { list, .. } = &mut f.open else {
            unreachable!("checked above")
        };
        if let Some(l) = fresh {
            *list = Some(l);
        }
        let list = &list.as_ref().expect("a listing was just taken").0;
        let mut data = vec![0u8; room];
        let mut n = 0;
        for (i, e) in list
            .iter()
            .enumerate()
            .skip(a.offset.min(list.len() as u64) as usize)
        {
            if n + dirent_len(e.name.len()) > room {
                break;
            }
            n = pack_dirent(&mut data, n, &e.qid, i as u64 + 1, e.dtype, &e.name)
                .map_err(|_| E_IO)?;
        }
        data.truncate(n);
        build_rreaddir(&mut self.reply, tag, &data).map_err(|_| E_IO)
    }

    fn statfs(&mut self, tag: u16, fid: u32) -> Result<usize, u32> {
        let f = self.fid(fid)?;
        let st = match &f.node {
            Node::Host { share, .. } => {
                let s = self.shared.root(*share)?.statfs()?;
                // SAFETY: fsid_t is a repr(C) struct of one [i32; 2], its field private in libc.
                let fsid: [i32; 2] = unsafe { std::mem::transmute(s.f_fsid) };
                Statfs {
                    kind: V9FS_MAGIC,
                    bsize: s.f_bsize,
                    blocks: s.f_blocks,
                    bfree: s.f_bfree,
                    bavail: s.f_bavail,
                    files: s.f_files,
                    ffree: s.f_ffree,
                    fsid: (fsid[0] as u32 as u64) | ((fsid[1] as u32 as u64) << 32),
                    namelen: 255,
                }
            }
            _ => Statfs {
                kind: V9FS_MAGIC,
                bsize: 4096,
                namelen: 255,
                ..Statfs::default()
            },
        };
        build_rstatfs(&mut self.reply, tag, &st).map_err(|_| E_IO)
    }

    fn fsync(&mut self, tag: u16, fid: u32) -> Result<usize, u32> {
        let synced = self.fsync_fid(fid);
        // What was made durable, in order with the walks: a move syncs its copy and the
        // destination's directory before its source goes.
        let name = self.fids.get(&fid).map(|f| self.node_name(&f.node));
        self.log(&format!(
            "fsync {} -> {}",
            name.as_deref().map_or_else(|| String::from("no fid"), repr),
            match &synced {
                Ok(()) => String::from("ok"),
                Err(e) => format!("errno {e}"),
            }
        ));
        synced?;
        build_rfsync(&mut self.reply, tag).map_err(|_| E_IO)
    }

    fn fsync_fid(&self, fid: u32) -> Result<(), u32> {
        match &self.fid(fid)?.open {
            Open::No => return Err(E_BADF),
            Open::File { fd, .. } | Open::Dir { fd: Some(fd), .. } => {
                folder::fsync(fd.open.fd()?.as_raw_fd())?
            }
            _ => {}
        }
        Ok(())
    }

    fn readlink(&mut self, tag: u16, fid: u32) -> Result<usize, u32> {
        let Node::Host { share, rel } = &self.fid(fid)?.node else {
            return Err(E_INVAL);
        };
        let r = self.shared.root(*share)?;
        let Some((dir, name)) = r.parent(rel)? else {
            return Err(E_INVAL);
        };
        if !folder::is_link(&folder::fstatat(dir.as_raw_fd(), name)?) {
            return Err(E_INVAL);
        }
        let target = folder::readlinkat(dir.as_raw_fd(), name)?;
        build_rreadlink(&mut self.reply, tag, &target).map_err(|_| E_IO)
    }

    // ------------------------------------------------------------------------------------------
    // Creating, renaming, removing.

    /// The directory a create or a name operation acts in: its share, root and path, writable.
    fn writable_dir(&self, fid: u32, name: &[u8]) -> Result<(usize, Rel, OwnedFd), u32> {
        let (share, rel) = match &self.fid(fid)?.node {
            Node::Host { share, rel } => (*share, rel.clone()),
            Node::Text(_) => return Err(E_NOTDIR),
            // The tree's shape is fixed.
            Node::Root | Node::Folders => return Err(E_PERM),
        };
        let r = self.shared.root(share)?;
        if r.read_only {
            return Err(E_ROFS);
        }
        if !name_ok(name) {
            return Err(E_INVAL);
        }
        let dir = r.dir(&rel)?;
        Ok((share, rel, dir))
    }

    fn lcreate(&mut self, tag: u16, a: TlcreateArgs<'_>) -> Result<usize, u32> {
        if !matches!(self.fid(a.fid)?.open, Open::No) {
            return Err(E_BADF);
        }
        let (share, mut rel, dir) = self.writable_dir(a.fid, a.name)?;
        let flags = folder::mac_open_flags(a.flags)?;
        let one = self.open_one()?;
        let mut longer = self.bytes.take(NAME_COST + a.name.len()).ok_or(E_NOMEM)?;
        let fd = folder::create(dir.as_raw_fd(), a.name, flags, a.mode)?;
        let qid = self.host_qid(&folder::fstat(fd.as_raw_fd())?);
        let fd = self.keep(share, fd, one)?;
        rel.push(a.name.to_vec());
        let acc = a.flags & 3;
        let f = self.fid_mut(a.fid)?;
        let n = longer.n();
        longer.give(&mut f.room, n);
        f.node = Node::Host { share, rel };
        f.open = Open::File {
            fd,
            read: acc != 1,
            write: acc != 0,
            append: flags & libc::O_APPEND != 0,
        };
        build_rlcreate(&mut self.reply, tag, &qid, 0).map_err(|_| E_IO)
    }

    fn mkdir(&mut self, tag: u16, a: TmkdirArgs<'_>) -> Result<usize, u32> {
        let (_, _, dir) = self.writable_dir(a.dfid, a.name)?;
        folder::mkdirat(dir.as_raw_fd(), a.name, a.mode)?;
        let qid = self.host_qid(&folder::fstatat(dir.as_raw_fd(), a.name)?);
        build_rmkdir(&mut self.reply, tag, &qid).map_err(|_| E_IO)
    }

    fn symlink(&mut self, tag: u16, a: TsymlinkArgs<'_>) -> Result<usize, u32> {
        let (_, _, dir) = self.writable_dir(a.fid, a.name)?;
        folder::symlinkat(a.target, dir.as_raw_fd(), a.name)?;
        let qid = self.host_qid(&folder::fstatat(dir.as_raw_fd(), a.name)?);
        build_rsymlink(&mut self.reply, tag, &qid).map_err(|_| E_IO)
    }

    /// Tmknod and Tlink: a device, a fifo or a second name for a file is never made on the Mac.
    fn no_new_kind(&mut self, dfid: u32) -> Result<usize, u32> {
        match &self.fid(dfid)?.node {
            Node::Host { share, .. } if self.shared.root(*share)?.read_only => Err(E_ROFS),
            _ => Err(E_PERM),
        }
    }

    fn rename(
        &mut self,
        tag: u16,
        rtype: u8,
        from: Moved<'_>,
        newdir: u32,
        newname: &[u8],
    ) -> Result<usize, u32> {
        // In order with the walks and syncs: a move renames its synced copy over the destination
        // before it syncs the destination's directory.
        let old = match &from {
            Moved::Fid(fid) => self.named(*fid, None),
            Moved::Name(dfid, name) => self.named(*dfid, Some(*name)),
        };
        let new = self.named(newdir, Some(newname));
        let moved = self.rename_node(from, newdir, newname);
        self.log(&format!(
            "rename {old} -> {new} -> {}",
            match &moved {
                Ok(()) => String::from("ok"),
                Err(e) => format!("errno {e}"),
            }
        ));
        moved?;
        let n = match rtype {
            P9_RRENAME => build_rrename(&mut self.reply, tag),
            _ => build_rrenameat(&mut self.reply, tag),
        };
        n.map_err(|_| E_IO)
    }

    fn rename_node(&mut self, from: Moved<'_>, newdir: u32, newname: &[u8]) -> Result<(), u32> {
        // The moved file: its share, and its path as the directory and name it is in.
        let (share, from_rel) = match from {
            Moved::Fid(fid) => match &self.fid(fid)?.node {
                Node::Host { rel, .. } if rel.is_empty() => return Err(E_BUSY),
                Node::Host { share, rel } => (*share, rel.clone()),
                _ => return Err(E_PERM),
            },
            Moved::Name(dfid, name) => match &self.fid(dfid)?.node {
                Node::Host { share, rel } => {
                    if !name_ok(name) {
                        return Err(E_INVAL);
                    }
                    let mut r = rel.clone();
                    r.push(name.to_vec());
                    (*share, r)
                }
                Node::Text(_) => return Err(E_NOTDIR),
                _ => return Err(E_PERM),
            },
        };
        let (to_share, to_dir_rel, to_dir) = self.writable_dir(newdir, newname)?;
        if to_share != share {
            return Err(E_XDEV);
        }
        let r = self.shared.root(share)?;
        let (from_dir, from_name) =
            r.parent(&from_rel)?
                .expect("a moved path is never the root");
        r.may_move(from_dir.as_raw_fd(), from_name)?;
        r.may_move(to_dir.as_raw_fd(), newname)?;
        let mut to_rel = to_dir_rel;
        to_rel.push(newname.to_vec());
        // Counted before anything is moved: a file that has moved is not moved back.
        let room = self.longer(share, &from_rel, &to_rel);
        let mut room = self.bytes.take(room).ok_or(E_NOMEM)?;
        folder::renameat(from_dir.as_raw_fd(), from_name, to_dir.as_raw_fd(), newname)?;
        self.moved(share, &from_rel, &to_rel, &mut room);
        Ok(())
    }

    /// How the record names what a request names: the fid's file, and with `name`, that entry
    /// in it.
    fn named(&self, fid: u32, name: Option<&[u8]>) -> String {
        match self.fids.get(&fid) {
            None => String::from("no fid"),
            Some(f) => {
                let mut s = self.node_name(&f.node);
                if let Some(n) = name {
                    s.push('/');
                    s.push_str(&latin1(n));
                }
                repr(&s)
            }
        }
    }

    /// What the fids at and below `from` would cost more if it became `to`.
    fn longer(&self, share: usize, from: &[Vec<u8>], to: &[Vec<u8>]) -> usize {
        let of = |f: &Fid| match f.below(share, from) {
            Some(rest) => (FID_COST + cost(to) + cost(rest)).saturating_sub(f.room.n()),
            None => 0,
        };
        self.fids.values().map(of).sum()
    }

    // A fid names a path: after a rename in this session, the fids below the old path name the
    // new one, as the guest's open names follow the file. `room` is what they cost more.
    fn moved(&mut self, share: usize, from: &[Vec<u8>], to: &[Vec<u8>], room: &mut Taken) {
        for f in self.fids.values_mut() {
            let Some(rest) = f.below(share, from) else {
                continue;
            };
            let rel = [to, rest].concat();
            let more = (FID_COST + cost(&rel)).saturating_sub(f.room.n());
            room.give(&mut f.room, more);
            f.node = Node::Host { share, rel };
        }
    }

    fn unlinkat(&mut self, tag: u16, a: TunlinkatArgs<'_>) -> Result<usize, u32> {
        // In order with the walks, renames and syncs: a move removes its source only once its
        // copy is synced, renamed into place and the destination's directory synced.
        let name = self.named(a.dfid, Some(a.name));
        let removed = self.unlink_entry(&a);
        self.log(&format!(
            "unlink {name} -> {}",
            match &removed {
                Ok(()) => String::from("ok"),
                Err(e) => format!("errno {e}"),
            }
        ));
        removed?;
        build_runlinkat(&mut self.reply, tag).map_err(|_| E_IO)
    }

    fn unlink_entry(&self, a: &TunlinkatArgs<'_>) -> Result<(), u32> {
        if a.flags & !P9_UNLINK_AT_REMOVEDIR != 0 {
            return Err(E_INVAL);
        }
        let (share, _, dir) = self.writable_dir(a.dfid, a.name)?;
        self.shared.root(share)?.may_move(dir.as_raw_fd(), a.name)?;
        let rmdir = a.flags & P9_UNLINK_AT_REMOVEDIR != 0;
        // macOS answers EPERM for an unlink of a directory; Linux, whose errno the guest reads,
        // answers EISDIR.
        if !rmdir && folder::is_dir(&folder::fstatat(dir.as_raw_fd(), a.name)?) {
            return Err(E_ISDIR);
        }
        folder::unlinkat(dir.as_raw_fd(), a.name, rmdir)
    }

    // ------------------------------------------------------------------------------------------
    // Locks.

    fn lock_file(&self, fid: u32) -> Result<FileId, u32> {
        let f = self.fid(fid)?;
        if let Some(file) = f.file()? {
            return Ok(file);
        }
        match &f.node {
            Node::Host { share, rel } => Ok(folder::id(&self.shared.root(*share)?.lstat(rel)?)),
            Node::Root => Ok((u64::MAX, Q_ROOT)),
            Node::Text(of) => Ok((u64::MAX, of.qid().path)),
            Node::Folders => Ok((u64::MAX, Q_FOLDERS)),
        }
    }

    fn owner(&self, client: &[u8], proc_id: u32) -> Result<Owner, u32> {
        if client.len() > CLIENT_MAX {
            return Err(E_INVAL);
        }
        Ok(Owner {
            session: self.id,
            client: client.to_vec(),
            proc_id,
        })
    }

    fn stands(&self, share: usize) -> bool {
        self.shared.shares.stands(share).is_ok()
    }

    fn lock(&mut self, tag: u16, a: TlockArgs<'_>) -> Result<usize, u32> {
        if a.kind > P9_LOCK_TYPE_UNLCK {
            return Err(E_INVAL);
        }
        let file = self.lock_file(a.fid)?;
        let owner = self.owner(a.client_id, a.proc_id)?;
        let share = match &self.fid(a.fid)?.node {
            Node::Host { share, .. } => Some(*share),
            _ => None,
        };
        let by = Through { fid: a.fid, share };
        let ask = Ask {
            kind: a.kind,
            start: a.start,
            length: a.length,
        };
        let status = self
            .shared
            .locks
            .lock(file, &owner, ask, by, |s| self.stands(s))
            .ok_or(E_NOLCK)?;
        build_rlock(&mut self.reply, tag, status).map_err(|_| E_IO)
    }

    fn getlock(&mut self, tag: u16, a: TgetlockArgs<'_>) -> Result<usize, u32> {
        if a.kind > P9_LOCK_TYPE_UNLCK {
            return Err(E_INVAL);
        }
        let file = self.lock_file(a.fid)?;
        let owner = self.owner(a.client_id, a.proc_id)?;
        let ask = Ask {
            kind: a.kind,
            start: a.start,
            length: a.length,
        };
        let held = self
            .shared
            .locks
            .test(file, &owner, ask, |s| self.stands(s));
        let n = match held {
            Some(h) => {
                let kind = if h.write {
                    P9_LOCK_TYPE_WRLCK
                } else {
                    P9_LOCK_TYPE_RDLCK
                };
                build_rgetlock(
                    &mut self.reply,
                    tag,
                    kind,
                    h.start,
                    h.length,
                    h.proc_id,
                    &h.client,
                )
            }
            None => build_rgetlock(
                &mut self.reply,
                tag,
                P9_LOCK_TYPE_UNLCK,
                a.start,
                a.length,
                a.proc_id,
                a.client_id,
            ),
        };
        n.map_err(|_| E_IO)
    }
}

enum Moved<'a> {
    /// Trename: the fid names the file.
    Fid(u32),
    /// Trenameat: a directory's fid and a name in it.
    Name(u32, &'a [u8]),
}

/// A file's version. Any change to its content, size, mode or owner moves its change time, which
/// no call sets back, so the change and modification times to the nanosecond, with the size, are
/// folded into the 32 bits a qid carries: a rewrite that keeps the size within one second is a new
/// version, and so is a new file given a removed one's inode.
fn qid_version(st: &libc::stat) -> u32 {
    let mut h: u64 = 0;
    for v in [
        st.st_ctime as u64,
        st.st_ctime_nsec as u64,
        st.st_mtime as u64,
        st.st_mtime_nsec as u64,
        st.st_size as u64,
    ] {
        // splitmix64's finalizer over each word in turn: every bit of every word reaches the
        // low 32.
        h = (h ^ v).wrapping_add(0x9e37_79b9_7f4a_7c15);
        h = (h ^ (h >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
        h = (h ^ (h >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
        h ^= h >> 31;
    }
    h as u32
}

fn synth_qid(path: u64, dir: bool) -> Qid {
    Qid {
        kind: if dir { P9_QTDIR } else { P9_QTFILE },
        version: 0,
        path,
    }
}

#[cfg(test)]
#[path = "tree_tests.rs"]
mod tests;
