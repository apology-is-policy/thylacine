//! Output that a file's server refuses when the file is closed, and not before.
//! The kernel gathers what is written to a file of the system's own mount and
//! sends it at the last descriptor's close, so there a full disk is no error of
//! any write. This is such a mount: a server of two files, `takes` and `full`,
//! attached as joey attaches the system's.

use alloc::collections::BTreeMap;
use alloc::format;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicU32, Ordering};
use libthyla_rs::err::Error;
use libthyla_rs::fs::File;
use libthyla_rs::handle::Rights;
use libthyla_rs::io::{Read, Write};
use libthyla_rs::ninep as p9;
use libthyla_rs::thread;
use libthyla_rs::time::{sleep, Duration, Instant};
use libthyla_rs::{
    t_attach_9p_srv, t_burrow_attach, t_close, t_open, t_srv_accept, t_walk_create,
    T_ATTACH_9P_LOOSE, T_OPATH, T_ORDWR, T_OREAD, T_OTRUNC, T_OWRITE, T_WALK_CREATE_DMSRVBYTE,
    T_WALK_OPEN_FROM_ROOT,
};

use crate::{ended, run_into, said, window_contains, Checker, LEAVE_BOUND};

const SERVICE: &str = "/srv/smoke-late";
const STACK: u64 = 64 * 1024;

/// How the server's thread has ended, if it has.
static END: AtomicU32 = AtomicU32::new(RUNNING);
const RUNNING: u32 = 0;
const SERVED: u32 = 1;
const MISREAD: u32 = 2;
const MSIZE: u32 = 8192;

const ROOT: u64 = 1;
const TAKES: u64 = 2;
const FULL: u64 = 3;

/// The walk that brings each name's attributes back (docs/POUNCE-DESIGN.md), and its
/// answer. The kernel gathers writes only where a server speaks it.
const P9_TWALKGETATTR: u8 = 140;
const P9_RWALKGETATTR: u8 = 141;

fn qid(node: u64) -> p9::Qid {
    let kind = if node == ROOT {
        p9::P9_QTDIR
    } else {
        p9::P9_QTFILE
    };
    p9::Qid {
        kind,
        version: 1,
        path: node,
    }
}

fn attr(node: u64) -> p9::Attr {
    p9::Attr {
        valid: p9::P9_GETATTR_BASIC,
        qid: qid(node),
        mode: if node == ROOT { 0o040_777 } else { 0o100_666 },
        nlink: 1,
        ..p9::Attr::default()
    }
}

/// What `names` leads to from any directory of this tree, which has one.
fn walk(from: u64, names: &[&[u8]]) -> Option<u64> {
    match names {
        [] => Some(from),
        [b"takes"] => Some(TAKES),
        [b"full"] => Some(FULL),
        _ => None,
    }
}

/// Serves the connection `conn` until it ends: the start of a thread of its own.
extern "C" fn serve(conn: u64) -> ! {
    // SAFETY: the descriptor was made for this thread, and nothing else names it.
    let mut conn = unsafe { File::from_raw_fd(conn as i32, Rights::READ | Rights::WRITE) };
    let mut fids = BTreeMap::new();
    let (mut frame, mut out) = (Vec::new(), alloc::vec![0; MSIZE as usize]);
    let mut word = SERVED;
    while next(&mut conn, &mut frame).is_some() {
        let Ok(n) = answer(&frame, &mut fids, &mut out) else {
            word = MISREAD;
            break;
        };
        if conn.write_all(&out[..n]).is_err() {
            break;
        }
    }
    drop((conn, fids, frame, out));
    END.store(word, Ordering::Release);
    thread::exit_self()
}

/// The next message, whole; None when the connection has ended.
fn next(conn: &mut File, frame: &mut Vec<u8>) -> Option<()> {
    frame.clear();
    let mut want = 4;
    while frame.len() < want {
        let mut buf = [0; 1024];
        let most = buf.len().min(want - frame.len());
        match conn.read(&mut buf[..most]) {
            Ok(n) if n > 0 => frame.extend_from_slice(&buf[..n]),
            _ => return None,
        }
        if want == 4 && frame.len() == 4 {
            want = u32::from_le_bytes([frame[0], frame[1], frame[2], frame[3]]) as usize;
            if !(p9::P9_HDR_LEN..=MSIZE as usize).contains(&want) {
                return None;
            }
        }
    }
    Some(())
}

fn answer(frame: &[u8], fids: &mut BTreeMap<u32, u64>, out: &mut [u8]) -> Result<usize, ()> {
    let p9::Header { mtype, tag, .. } = p9::peek_header(frame)?;
    let node = |fids: &BTreeMap<u32, u64>, fid| fids.get(&fid).copied().unwrap_or(ROOT);
    match mtype {
        p9::P9_TVERSION => {
            let a = p9::parse_tversion(frame)?;
            p9::build_rversion(out, tag, a.msize.min(MSIZE), a.version)
        }
        p9::P9_TATTACH => {
            fids.insert(p9::parse_tattach(frame)?.fid, ROOT);
            p9::build_rattach(out, tag, &qid(ROOT))
        }
        p9::P9_TWALK => {
            let a = p9::parse_twalk(frame)?;
            let names = &a.names[..a.nwname as usize];
            let Some(to) = walk(node(fids, a.fid), names) else {
                return p9::build_rlerror(out, tag, p9::E_NOENT);
            };
            fids.insert(a.newfid, to);
            p9::build_rwalk(out, tag, &[qid(to)][..names.len()])
        }
        P9_TWALKGETATTR => {
            let (fid, p) = p9::unpack_u32(frame, p9::P9_HDR_LEN)?;
            let (newfid, p) = p9::unpack_u32(frame, p)?;
            // The mask of what is wanted: each answer has all there is.
            let (_, p) = p9::unpack_u64(frame, p)?;
            let (count, mut p) = p9::unpack_u16(frame, p)?;
            let mut names = Vec::new();
            for _ in 0..count {
                let (name, next) = p9::unpack_str(frame, p)?;
                names.push(name);
                p = next;
            }
            let Some(to) = walk(node(fids, fid), &names) else {
                return p9::build_rlerror(out, tag, p9::E_NOENT);
            };
            // The count of names, and behind it the body of an Rgetattr for each.
            let mut one = [0; 256];
            let end = p9::build_rgetattr_attr(&mut one, tag, &attr(to))?;
            let body = &one[p9::P9_HDR_LEN..end];
            let mut n = p9::pack_u16(out, p9::P9_HDR_LEN, count)?;
            if count == 1 {
                out.get_mut(n..n + body.len())
                    .ok_or(())?
                    .copy_from_slice(body);
                n += body.len();
            }
            p9::pack_u32(out, 0, n as u32)?;
            p9::pack_u8(out, 4, P9_RWALKGETATTR)?;
            p9::pack_u16(out, 5, tag)?;
            if newfid != p9::P9_NOFID {
                fids.insert(newfid, to);
            }
            Ok(n)
        }
        p9::P9_TGETATTR => {
            let node = node(fids, p9::parse_tgetattr(frame)?);
            p9::build_rgetattr_attr(out, tag, &attr(node))
        }
        p9::P9_TLOPEN => {
            p9::build_rlopen(out, tag, &qid(node(fids, p9::parse_tlopen(frame)?.fid)), 0)
        }
        p9::P9_TWRITE => {
            let a = p9::parse_twrite(frame)?;
            match node(fids, a.fid) {
                TAKES => p9::build_rwrite(out, tag, a.count),
                _ => p9::build_rlerror(out, tag, p9::E_NOSPC),
            }
        }
        p9::P9_TREAD => p9::build_rread(out, tag, b""),
        p9::P9_TCLUNK => {
            fids.remove(&p9::parse_tclunk(frame)?.fid);
            p9::build_rclunk(out, tag)
        }
        p9::P9_TFLUSH => p9::build_rflush(out, tag),
        _ => p9::build_rlerror(out, tag, p9::E_OPNOTSUPP),
    }
}

/// `name` of the mount `root`, emptied and open for writing.
fn open(root: i64, name: &str) -> Result<File, Error> {
    // SAFETY: `name` lives through the call, and the descriptor is the caller's own.
    unsafe {
        let fd = Error::from_syscall_return(t_open(
            root,
            name.as_ptr(),
            name.len(),
            T_OWRITE | T_OTRUNC,
        ))?;
        Ok(File::from_raw_fd(
            fd as i32,
            Rights::WRITE | Rights::TRANSFER,
        ))
    }
}

/// The root of a mount that gathers writes, and the service behind it; or what failed.
/// The kernel lets nobody dial a byte service but who posted it, unless they hold a
/// capability for that, and a server's end goes to no other process. So this one posts,
/// dials and serves, the last on a thread.
fn attach() -> Result<(i64, i64), Error> {
    let (dir, name) = SERVICE.rsplit_once('/').unwrap_or_default();
    let ok = Error::from_syscall_return;
    // SAFETY: each call is handed live memory of the length it is told; the stack is the
    // thread's alone and stays mapped, and `serve` never returns.
    unsafe {
        let dir = ok(t_open(
            T_WALK_OPEN_FROM_ROOT,
            dir.as_ptr(),
            dir.len(),
            T_OPATH,
        ))?;
        let mode = T_WALK_CREATE_DMSRVBYTE; // a client attaches for itself, and says how
        let listener = ok(t_walk_create(dir, name.as_ptr(), name.len(), T_OREAD, mode));
        t_close(dir);
        let listener = listener?;
        let near = ok(t_open(
            T_WALK_OPEN_FROM_ROOT,
            SERVICE.as_ptr(),
            SERVICE.len(),
            T_ORDWR,
        ))?;
        let far = ok(t_srv_accept(listener))?;
        let stack = ok(t_burrow_attach(STACK))? as u64;
        thread::spawn_raw(serve as *const () as u64, stack + STACK, far as u64, 0)?;
        // The attach holds the connection for itself.
        let root = ok(t_attach_9p_srv(
            near,
            core::ptr::null(),
            0,
            0,
            T_ATTACH_9P_LOOSE,
        ));
        t_close(near);
        Ok((root?, listener))
    }
}

pub fn checks(c: &mut Checker) {
    let (root, listener) = match attach() {
        Ok(got) => got,
        Err(e) => {
            return c.fail(
                "a file that is refused at its close",
                &format!("attach: {}", e),
            )
        }
    };
    on(c, root);
    // SAFETY: both are this function's own, and nothing uses them any more.
    unsafe { t_close(root) };
    // The connection has ended with its last user, and with it the server.
    let label = "the late server ends with its mount";
    let since = Instant::now();
    while END.load(Ordering::Acquire) == RUNNING && since.elapsed() < LEAVE_BOUND {
        let _ = sleep(Duration::from_millis(5));
    }
    match END.load(Ordering::Acquire) {
        SERVED => c.pass(label),
        MISREAD => c.fail(label, "it could not read a request"),
        _ => c.fail(label, "it still runs"),
    }
    // SAFETY: as above.
    unsafe { t_close(listener) };
}

fn on(c: &mut Checker, root: i64) {
    // What the rest stands on: a write that is taken, and a close that says that it was not.
    let label = "a write is taken and its close refused";
    let wrote = open(root, "full").and_then(|mut f| f.write_all(b"x\n").map(|()| f));
    match wrote.map(File::close) {
        Ok(Err(Error::NoSpace)) => c.pass(label),
        Ok(r) => return c.fail(label, &format!("the close said {:?}", r)),
        Err(e) => return c.fail(label, &format!("the open or the write said {}", e)),
    }
    for (name, args, taken, lost) in [
        ("echo", &["a", "b"][..], 0, 1),
        ("date", &[], 0, 1),
        ("seq", &["3"], 0, 1),
        ("cat", &["/bin/version"], 0, 1),
        ("head", &["-n", "1", "/bin/version"], 0, 1),
        ("tail", &["-n", "1", "/bin/version"], 0, 1),
        ("tee", &[], 0, 1),
        ("grep", &["Thylacine", "/bin/version"], 0, 2),
        ("grep", &["--help"], 0, 2),
        ("cmp", &["/bin/version", "/bin/welcome"], 1, 2),
        ("cmp", &["--help"], 0, 2),
        // One variable, for there is none at the boot, and nothing said is nothing lost.
        ("env", &["A=b"], 0, 125),
        // The shell holds the stdout of what it runs, and its own close is the last.
        ("ut", &["--run", "echo", "x"], 0, 1),
    ] {
        for (file, want) in [("takes", taken), ("full", lost)] {
            let label = format!(
                "{} {} into a file that {}",
                name,
                args.join(" "),
                if want == taken {
                    "is taken"
                } else {
                    "is refused at its close"
                }
            );
            // A tool that ends before the spawn has let go of the file here leaves the last
            // close, and its answer, to this side: then once more.
            let mut runs = (0..5).map(|_| {
                open(root, file)
                    .ok()
                    .and_then(|f| run_into(name, args, b"text\n", f))
            });
            let Some(Some((r, _))) = runs.find(|r| !matches!(r, Some((_, Some(_))))) else {
                return c.fail(
                    &label,
                    "no start, or five ends before this side let go of the file",
                );
            };
            // One line of its own, and none where nothing was lost.
            let lines = r.err.iter().filter(|&&b| b == b'\n').count();
            let told = lines == 1
                && r.err.starts_with(format!("{}: ", name).as_bytes())
                && window_contains(&r.err, b"write error");
            match r.code {
                Some(code)
                    if code == want
                        && if want == taken {
                            r.err.is_empty()
                        } else {
                            told
                        } =>
                {
                    c.pass(&label)
                }
                code => c.fail(
                    &label,
                    &format!(
                        "got {} stderr {:?} (want code={})",
                        ended(code),
                        said(&r.err),
                        want
                    ),
                ),
            }
        }
    }
}
