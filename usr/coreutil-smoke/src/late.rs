//! Output that a file's server refuses when the file is closed, and not before.
//! The kernel gathers what is written to a file of the system's own mount and
//! sends it at the last descriptor's close, so there a full disk is no error of
//! any write. This is such a mount: a server of two files, `takes` and `full`,
//! attached as joey attaches the system's.

use alloc::collections::BTreeMap;
use alloc::format;
use alloc::vec::Vec;
use libthyla_rs::err::Error;
use libthyla_rs::fs::File;
use libthyla_rs::handle::Rights;
use libthyla_rs::io::{self, Read, Write};
use libthyla_rs::ninep as p9;
use libthyla_rs::process::{Command, Stdio};
use libthyla_rs::{
    t_attach_9p_srv, t_close, t_open, t_srv_accept, t_walk_create, T_ATTACH_9P_LOOSE, T_OPATH,
    T_ORDWR, T_OREAD, T_OTRUNC, T_OWRITE, T_SPAWN_PERM_MAY_POST_SERVICE, T_WALK_OPEN_FROM_ROOT,
};

use crate::{
    end, ended, readable_within, run_into, said, settle, spawn, window_contains, Checker,
    LEAVE_BOUND,
};

/// The argument that makes this program the server.
pub const SERVE: &str = "--serve-late";
const SERVICE: &str = "/srv/smoke-late";
const MSIZE: u32 = 8192;

const ROOT: u64 = 1;
const TAKES: u64 = 2;
const FULL: u64 = 3;

fn qid(node: u64) -> p9::Qid {
    let qtype = if node == ROOT {
        p9::P9_QTDIR
    } else {
        p9::P9_QTFILE
    };
    p9::Qid {
        qtype,
        version: 1,
        path: node,
    }
}

/// Post the service, say so on stdout, and serve one connection until it ends.
pub fn serve() -> i64 {
    let (dir, name) = SERVICE.rsplit_once('/').unwrap_or_default();
    // SAFETY: each call is handed live memory of the length it is told.
    let conn = unsafe {
        let dir = t_open(T_WALK_OPEN_FROM_ROOT, dir.as_ptr(), dir.len(), T_OPATH);
        let listener = t_walk_create(dir, name.as_ptr(), name.len(), T_OREAD, 0);
        if listener < 0 || io::stdout().write_all(b"R").is_err() {
            return 1;
        }
        t_srv_accept(listener)
    };
    if conn < 0 {
        return 1;
    }
    // SAFETY: the connection is this function's own.
    let mut conn = unsafe { File::from_raw_fd(conn as i32, Rights::READ | Rights::WRITE) };
    let mut fids = BTreeMap::new();
    let (mut frame, mut out) = (Vec::new(), alloc::vec![0; MSIZE as usize]);
    while next(&mut conn, &mut frame).is_some() {
        let Ok(n) = answer(&frame, &mut fids, &mut out) else {
            return 1;
        };
        if conn.write_all(&out[..n]).is_err() {
            break;
        }
    }
    0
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
            let (to, qids) = match &a.names[..a.nwname as usize] {
                [] => (node(fids, a.fid), Vec::new()),
                [b"takes"] => (TAKES, alloc::vec![qid(TAKES)]),
                [b"full"] => (FULL, alloc::vec![qid(FULL)]),
                _ => return p9::build_rlerror(out, tag, p9::E_NOENT),
            };
            fids.insert(a.newfid, to);
            p9::build_rwalk(out, tag, &qids)
        }
        p9::P9_TGETATTR => {
            let node = node(fids, p9::parse_tgetattr(frame)?);
            let mode = if node == ROOT { 0o040_777 } else { 0o100_666 };
            let valid = p9::P9_GETATTR_BASIC;
            let attr = p9::Attr {
                valid,
                qid: qid(node),
                mode,
                nlink: 1,
                ..p9::Attr::default()
            };
            p9::build_rgetattr_attr(out, tag, &attr)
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

/// The root of a mount that gathers writes, or what failed.
fn attach() -> Result<i64, Error> {
    // SAFETY: as above; the attach holds the connection for itself.
    unsafe {
        let conn = Error::from_syscall_return(t_open(
            T_WALK_OPEN_FROM_ROOT,
            SERVICE.as_ptr(),
            SERVICE.len(),
            T_ORDWR,
        ))?;
        let root = Error::from_syscall_return(t_attach_9p_srv(
            conn,
            core::ptr::null(),
            0,
            0,
            T_ATTACH_9P_LOOSE,
        ));
        t_close(conn);
        root
    }
}

pub fn checks(c: &mut Checker) {
    let label = "a file that is refused at its close";
    let mut cmd = Command::new("coreutil-smoke");
    cmd.arg(SERVE)
        .stdin(Stdio::Piped)
        .stdout(Stdio::Piped)
        .stderr(Stdio::Piped);
    cmd.perm(T_SPAWN_PERM_MAY_POST_SERVICE);
    let Some(mut server) = spawn("coreutil-smoke", &mut cmd) else {
        return c.fail(label, "no server");
    };
    let mut byte = [0; 1];
    let up = server
        .stdout
        .as_mut()
        .is_some_and(|f| readable_within(f, LEAVE_BOUND) && matches!(f.read(&mut byte), Ok(1)));
    match attach() {
        Ok(root) if up => {
            on(c, root);
            // SAFETY: the mount's root is this function's own, and nothing uses it any more.
            unsafe { t_close(root) };
            // Its connection has ended, and with it the server.
            match settle(&mut server, LEAVE_BOUND) {
                Some(0) => c.pass("the late server ends with its mount"),
                code => c.fail("the late server ends with its mount", &ended(code)),
            }
        }
        Ok(_) => c.fail(label, "the server said nothing"),
        Err(e) => {
            c.fail(label, &format!("attach: {}", e));
            end(&mut server);
        }
    }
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
        ("env", &[], 0, 125),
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
