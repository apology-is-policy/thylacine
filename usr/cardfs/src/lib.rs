// The SD card's two disks as two files, over 9P2000.L. docs/BOARD-STORAGE-DESIGN.md sections 2 to 6.
// A third, `health`, says in numbers how the card has done so far (section 13).
//
// There is one client, the kernel, on behalf of the first program and later of the two stratumds that it hands
// the files to. One request is done after the other, so an answer to a Tflush comes when the request it means
// is over.
//
// Twalkgetattr is refused, and that is load-bearing: a server that answers it is cached by the kernel, and
// a disk out of the kernel's memory would live on when the card is gone. The program that reads a card to compare
// it (usr/board-read) would compare the kernel's memory.

#![no_std]

#[cfg(test)]
extern crate std;

pub mod boot;
pub mod card;
#[cfg(test)]
mod tests;

use core::fmt::Write as _;

use ninep::*;

/// The partitions, by their numbers in the table.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Which {
    System = 2,
    Pool = 3,
}

/// What the console's last line is made of, for a program.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Health {
    /// Requests that were good only with help, and those that never were.
    pub repeated: u32,
    pub failed: u32,
    /// It runs below its best, for what went wrong there.
    pub held_back: bool,
    /// At most.
    pub khz: u32,
    pub lines: u32,
}

/// What lies behind the two files. An error is for good or not; the client gets EIO for it.
pub trait Disks {
    fn bytes(&self, which: Which) -> u64;
    /// Whether it can be written at all.
    fn writable(&self, which: Which) -> bool;
    /// Reads up to the end of the disk and says how much that was.
    fn read(&mut self, which: Which, off: u64, buf: &mut [u8]) -> Result<usize, ()>;
    /// Writes all of it. Without an error it stays there though the power goes.
    fn write(&mut self, which: Which, off: u64, data: &[u8]) -> Result<(), ()>;
    /// Whether every write that was ever asked for is there.
    fn settle(&mut self) -> Result<(), ()>;
    /// Out of what was counted. The card is not asked.
    fn health(&self) -> Health;
    /// Whoever could write one of them has let it go.
    fn let_go(&mut self);
    /// Whether neither will ever be there again.
    fn gone(&self) -> bool;
}

/// The longest message. It has the head of a Twrite and whole pages of data, and a client that fills it writes
/// whole sectors; with any other length each piece of a long write would begin and end inside one, which is
/// then read first and written twice.
pub const MOST: usize = HEAD + 31 * PAGE;
const HEAD: usize = P9_HDR_LEN + 16;
const PAGE: usize = 4096;
const READ_HEAD: usize = P9_HDR_LEN + 4;

const ACCESS: u32 = 3;
/// O_CREAT, O_EXCL, O_TRUNC and O_APPEND as they go over the wire (Linux's numbers).
const CHANGES: u32 = 0o100 | 0o200 | 0o1000 | 0o2000;

const TREMOVE: u8 = 122;
const TWALKGETATTR: u8 = 140;
/// PRINCIPAL_SYSTEM.
const SYSTEM: u32 = 0xffff_fffe;

#[derive(Clone, Copy, PartialEq, Eq)]
enum Node {
    Root,
    Disk(Which),
    Health,
}

#[derive(Clone, Copy)]
struct Fid {
    number: u32,
    node: Node,
    /// Open, and for what: O_RDONLY, O_WRONLY or O_RDWR.
    open: Option<u32>,
}

/// The client is not one, or has lost its way: the connection ends.
#[derive(Debug, PartialEq, Eq)]
pub struct Hangup(pub &'static str);

pub struct Server<D> {
    disks: D,
    msize: usize,
    fids: [Option<Fid>; 16],
    /// Of the one that has it open, as it was at the open.
    health: Numbers,
}

/// `repeated=N failed=N held-back=N khz=N lines=N` and the end of the line, always these five in this order.
struct Numbers {
    len: usize,
    text: [u8; 96],
}

impl core::fmt::Write for Numbers {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        let room = self.text.get_mut(self.len..self.len + s.len()).ok_or(core::fmt::Error)?;
        room.copy_from_slice(s.as_bytes());
        self.len += s.len();
        Ok(())
    }
}

impl Numbers {
    const EMPTY: Numbers = Numbers { len: 0, text: [0; 96] };

    /// Nothing at all where it does not fit whole.
    fn of(h: Health) -> Numbers {
        let mut l = Numbers::EMPTY;
        let Health { repeated, failed, held_back, khz, lines } = h;
        match writeln!(l, "repeated={repeated} failed={failed} held-back={} khz={khz} lines={lines}", held_back as u8) {
            Ok(()) => l,
            Err(_) => Numbers::EMPTY,
        }
    }

    fn from(&self, at: u64) -> &[u8] {
        usize::try_from(at).ok().and_then(|at| self.text[..self.len].get(at..)).unwrap_or(&[])
    }
}

impl<D: Disks> Server<D> {
    pub fn new(disks: D) -> Server<D> {
        Server { disks, msize: 0, fids: [None; 16], health: Numbers::EMPTY }
    }

    pub fn disks(&mut self) -> &mut D {
        &mut self.disks
    }

    /// Whether the client has a file open, for whatever.
    pub fn in_use(&self) -> bool {
        self.fids.iter().flatten().any(|f| f.open.is_some())
    }

    /// How long a message is, once its first bytes are there. No longer than what both have agreed on.
    pub fn frame(&self, buf: &[u8]) -> Result<Option<usize>, Hangup> {
        let Some(size) = buf.first_chunk::<4>() else { return Ok(None) };
        let size = u32::from_le_bytes(*size) as usize;
        let most = if self.msize == 0 { PAGE } else { self.msize };
        if size < P9_HDR_LEN || size > most {
            return Err(Hangup("a message of a length that there is not"));
        }
        Ok(Some(size))
    }

    /// Does what one whole message asks and writes the answer into `out`, which has room for MOST bytes.
    pub fn answer(&mut self, msg: &[u8], out: &mut [u8]) -> Result<usize, Hangup> {
        let bad = Hangup("a message that cannot be read");
        // Asked again here: what `frame` said was for the message size of its moment.
        if self.frame(msg)? != Some(msg.len()) {
            return Err(bad);
        }
        let Ok(h) = peek_header(msg) else { return Err(bad) };
        if self.msize == 0 && h.mtype != P9_TVERSION {
            return Err(Hangup("a request before the version"));
        }
        match self.reply(h.mtype, h.tag, msg, out) {
            Ok(n) => Ok(n),
            Err(ecode) => build_rlerror(out, h.tag, ecode).map_err(|_| Hangup("no room for an answer")),
        }
    }

    fn reply(&mut self, kind: u8, tag: u16, msg: &[u8], out: &mut [u8]) -> Result<usize, u32> {
        const NO_ROOM: u32 = E_IO;
        let proto = |()| E_PROTO;
        let room = |()| NO_ROOM;
        match kind {
            P9_TVERSION => {
                let a = parse_tversion(msg).map_err(proto)?;
                if self.fids.iter().flatten().any(|f| matches!(f.open, Some(1..))) {
                    self.disks.let_go();
                }
                self.fids = [None; 16];
                let msize = agreed(a.msize as usize);
                if a.version != b"9P2000.L" || msize == 0 {
                    self.msize = 0;
                    return build_rversion(out, tag, a.msize, b"unknown").map_err(room);
                }
                self.msize = msize;
                build_rversion(out, tag, msize as u32, b"9P2000.L").map_err(room)
            }
            P9_TATTACH => {
                let a = parse_tattach(msg).map_err(proto)?;
                if a.afid != P9_NOFID {
                    return Err(E_OPNOTSUPP);
                }
                self.add(a.fid, Node::Root)?;
                build_rattach(out, tag, &self.qid(Node::Root)).map_err(room)
            }
            P9_TWALK => {
                let a = parse_twalk(msg).map_err(proto)?;
                self.walk(tag, &a, out)
            }
            P9_TGETATTR => {
                let node = self.fid(parse_tgetattr(msg).map_err(proto)?)?.node;
                let (mode, size) = match node {
                    Node::Root => (0o040500, 0),
                    // Who may open it, and not whether it can be written: the kernel answers EACCES out of the
                    // mode, and a disk that takes no writes answers EROFS at its open.
                    Node::Disk(w) => (0o100600, self.disks.bytes(w)),
                    // How long it is shows only at an open.
                    Node::Health => (0o100400, 0),
                };
                let a = Attr {
                    valid: P9_GETATTR_BASIC,
                    qid: self.qid(node),
                    mode,
                    uid: SYSTEM,
                    gid: SYSTEM,
                    nlink: 1,
                    size,
                    blksize: PAGE as u64,
                    blocks: size / 512,
                    ..Attr::default()
                };
                build_rgetattr_attr(out, tag, &a).map_err(room)
            }
            P9_TLOPEN => {
                let a = parse_tlopen(msg).map_err(proto)?;
                let f = self.fid(a.fid)?;
                let access = a.flags & ACCESS;
                if f.open.is_some() || access == 3 {
                    return Err(E_INVAL);
                }
                match f.node {
                    Node::Root if access != 0 => return Err(E_ISDIR),
                    Node::Disk(_) | Node::Health if a.flags & CHANGES != 0 => return Err(E_PERM),
                    Node::Disk(w) if access != 0 && !self.disks.writable(w) => return Err(E_ROFS),
                    Node::Health if access != 0 => return Err(E_ROFS),
                    // Each has one that uses it.
                    Node::Disk(_) | Node::Health if self.fids.iter().flatten().any(|o| o.node == f.node && o.open.is_some()) => return Err(E_BUSY),
                    Node::Health => self.health = Numbers::of(self.disks.health()),
                    _ => {}
                }
                self.slot(a.fid)?.open = Some(access);
                let most = (self.msize - HEAD) as u32;
                build_rlopen(out, tag, &self.qid(f.node), most).map_err(room)
            }
            P9_TREAD => {
                let a = parse_tread(msg).map_err(proto)?;
                let Some(which) = self.opened(a.fid, 1)? else {
                    let left = self.health.from(a.offset);
                    let n = left.len().min(a.count as usize);
                    out.get_mut(READ_HEAD..READ_HEAD + n).ok_or(NO_ROOM)?.copy_from_slice(&left[..n]);
                    return build_read_head(out, tag, n).map_err(room);
                };
                let n = self.much(a.offset, a.count as usize);
                let body = out.get_mut(READ_HEAD..READ_HEAD + n).ok_or(NO_ROOM)?;
                let n = self.disks.read(which, a.offset, body).map_err(|()| E_IO)?;
                build_read_head(out, tag, n).map_err(room)
            }
            P9_TWRITE => {
                let a = parse_twrite(msg).map_err(proto)?;
                if msg.len() != HEAD + a.data.len() {
                    return Err(E_PROTO);
                }
                let which = self.opened(a.fid, 0)?.ok_or(E_BADF)?;
                // All of it or nothing: a disk does not grow.
                if a.offset.checked_add(a.data.len() as u64).is_none_or(|end| end > self.disks.bytes(which)) {
                    return Err(E_NOSPC);
                }
                self.disks.write(which, a.offset, a.data).map_err(|()| E_IO)?;
                build_rwrite(out, tag, a.count).map_err(room)
            }
            P9_TFSYNC => {
                let f = self.fid(parse_tfsync(msg).map_err(proto)?.fid)?;
                if !matches!(f.node, Node::Disk(_)) || f.open.is_none() {
                    return Err(E_BADF);
                }
                self.disks.settle().map_err(|()| E_IO)?;
                build_rfsync(out, tag).map_err(room)
            }
            P9_TCLUNK => {
                self.drop(parse_tclunk(msg).map_err(proto)?.fid)?;
                build_rclunk(out, tag).map_err(room)
            }
            // It takes the fid away though it fails.
            TREMOVE => {
                self.drop(parse_tfid_only(msg).map_err(proto)?)?;
                Err(E_PERM)
            }
            P9_TFLUSH => build_rflush(out, tag).map_err(room),
            P9_TSETATTR | P9_TLCREATE | P9_TSYMLINK | P9_TMKNOD | P9_TRENAME | P9_TLINK | P9_TMKDIR | P9_TRENAMEAT | P9_TUNLINKAT => Err(E_PERM),
            TWALKGETATTR => Err(E_NOSYS),
            _ => Err(E_OPNOTSUPP),
        }
    }

    fn walk(&mut self, tag: u16, a: &TwalkArgs, out: &mut [u8]) -> Result<usize, u32> {
        let from = self.fid(a.fid)?;
        if from.open.is_some() {
            return Err(E_INVAL);
        }
        if a.newfid != a.fid && self.fid(a.newfid).is_ok() {
            return Err(E_BUSY);
        }
        let mut qids = [Qid::default(); P9_MAX_WALK];
        let (mut node, mut n) = (from.node, 0);
        for name in &a.names[..a.nwname as usize] {
            node = match (node, *name) {
                (_, b"..") => Node::Root,
                (Node::Root, b"2") => Node::Disk(Which::System),
                (Node::Root, b"3") => Node::Disk(Which::Pool),
                (Node::Root, b"health") => Node::Health,
                // The first name that fails is an error, a later one ends the walk where it is.
                _ if n > 0 => return build_rwalk(out, tag, &qids[..n]).map_err(|()| E_IO),
                (Node::Root, _) => return Err(E_NOENT),
                _ => return Err(E_NOTDIR),
            };
            qids[n] = self.qid(node);
            n += 1;
        }
        if a.newfid == a.fid {
            self.slot(a.fid)?.node = node;
        } else {
            self.add(a.newfid, node)?;
        }
        build_rwalk(out, tag, &qids[..n]).map_err(|()| E_IO)
    }

    /// How much of a read is answered at once. One that fills the message ends with a sector, so that the next one
    /// begins with one.
    fn much(&self, off: u64, count: usize) -> usize {
        let most = self.msize - READ_HEAD;
        if count < most {
            return count;
        }
        let over = ((off % 512) as usize + most) % 512;
        most - over
    }

    /// The disk of an open file, or None for `health`.
    fn opened(&mut self, number: u32, but: u32) -> Result<Option<Which>, u32> {
        let f = self.fid(number)?;
        match (f.node, f.open) {
            (Node::Root, _) => Err(E_ISDIR),
            (Node::Disk(w), Some(access)) if access != but => Ok(Some(w)),
            (Node::Health, Some(_)) => Ok(None),
            _ => Err(E_BADF),
        }
    }

    fn qid(&self, node: Node) -> Qid {
        match node {
            Node::Root => Qid { kind: P9_QTDIR, version: 0, path: 0 },
            Node::Disk(w) => Qid { kind: P9_QTFILE, version: 0, path: w as u64 },
            // No partition has this number.
            Node::Health => Qid { kind: P9_QTFILE, version: 0, path: 0x100 },
        }
    }

    fn fid(&self, number: u32) -> Result<Fid, u32> {
        self.fids.iter().flatten().find(|f| f.number == number).copied().ok_or(E_BADF)
    }

    fn slot(&mut self, number: u32) -> Result<&mut Fid, u32> {
        self.fids.iter_mut().flatten().find(|f| f.number == number).ok_or(E_BADF)
    }

    fn add(&mut self, number: u32, node: Node) -> Result<(), u32> {
        if number == P9_NOFID || self.fid(number).is_ok() {
            return Err(E_BADF);
        }
        let free = self.fids.iter_mut().find(|f| f.is_none()).ok_or(E_NFILE)?;
        *free = Some(Fid { number, node, open: None });
        Ok(())
    }

    fn drop(&mut self, number: u32) -> Result<(), u32> {
        let f = self.fids.iter_mut().find(|f| f.is_some_and(|f| f.number == number)).ok_or(E_BADF)?;
        if matches!(f.take(), Some(Fid { open: Some(1..), .. })) {
            self.disks.let_go();
        }
        Ok(())
    }
}

/// The message size for a client that takes `most`: a Twrite's head and whole pages, or whole sectors.
fn agreed(most: usize) -> usize {
    let data = most.min(MOST).saturating_sub(HEAD);
    let whole = if data >= PAGE { data / PAGE * PAGE } else { data / 512 * 512 };
    if whole == 0 { 0 } else { HEAD + whole }
}

/// The head of an Rread whose data stands behind it already.
fn build_read_head(out: &mut [u8], tag: u16, n: usize) -> Result<usize, ()> {
    let p = pack_u32(out, 0, (READ_HEAD + n) as u32)?;
    let p = pack_u8(out, p, P9_RREAD)?;
    let p = pack_u16(out, p, tag)?;
    Ok(pack_u32(out, p, n as u32)? + n)
}
