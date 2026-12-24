//! R-1 witness. Exercises Rust `std` on Thylacine and prints one token per
//! leg, and every leg gates the final `R1-HELLO: PASS`.
use std::collections::HashMap;
use std::io::{ErrorKind, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::os::unix::process::{CommandExt, ExitStatusExt};
use std::process::{Command, Stdio};

/// This program, by its path and by the bare name a `PATH` search must find.
const SELF: &str = "/bin/r1hello";
const NAME: &str = "r1hello";

unsafe extern "C" {
    fn getpgrp() -> i32;
}

/// `r1hello child <what>`: the other side of the Command legs.
fn child(what: &str) -> i32 {
    match what {
        "code" => 7,
        "cwd" => {
            print!("{}", std::env::current_dir().map_or("none".into(), |d| d.display().to_string()));
            0
        }
        "env" => {
            print!("{:?} {:?}", std::env::var("R1_MARK").ok(), std::env::var("R1_DROP").ok());
            0
        }
        "copy" => {
            let mut text = String::new();
            if std::io::stdin().read_to_string(&mut text).is_err() {
                return 1;
            }
            print!("{}", text.to_uppercase());
            eprint!("{} bytes", text.len());
            0
        }
        "group" => {
            print!("{} {}", std::process::id(), unsafe { getpgrp() });
            0
        }
        "wait" => loop {
            std::thread::sleep(std::time::Duration::from_secs(60));
        },
        _ => 99,
    }
}

fn same<T: PartialEq + std::fmt::Debug>(what: &str, got: T, want: T) -> Result<(), String> {
    if got == want { Ok(()) } else { Err(format!("{what}: {got:?}, not {want:?}")) }
}

/// What the child wrote, when it ended with 0.
fn said(what: &str, c: &mut Command) -> Result<String, String> {
    let o = c.output().map_err(|e| format!("{what}: {e}"))?;
    same(what, o.status.code(), Some(0))?;
    String::from_utf8(o.stdout).map_err(|e| format!("{what}: {e}"))
}

/// Command over posix_spawn, the one way to start a program here. Returns how many legs ran.
fn command() -> Result<u32, String> {
    let run = |prog: &str, what: &str| {
        let mut c = Command::new(prog);
        c.args(["child", what]);
        c
    };
    let here = std::env::current_dir().map_err(|e| format!("current_dir: {e}"))?;
    let here = here.display().to_string();
    // Where every child is started must not be where this program already is.
    if here == "/bin" || here == "/env" {
        return Err(format!("run from {here}, where the directory legs show nothing"));
    }

    let st = run(SELF, "code").status().map_err(|e| format!("status: {e}"))?;
    same("exit code", st.code(), Some(7))?;
    same("inherited directory", said("cwd", &mut run(SELF, "cwd"))?, here)?;
    same("current_dir", said("cwd", run(SELF, "cwd").current_dir("/env"))?, "/env".into())?;
    same("relative program", said("cwd", run("./r1hello", "cwd").current_dir("/bin"))?, "/bin".into())?;
    let gone = run(SELF, "cwd").current_dir("/no-such-directory").output();
    same("missing directory", gone.err().map(|e| e.kind()), Some(ErrorKind::NotFound))?;

    same("env", said("env", run(SELF, "env").env("R1_MARK", "x").env_remove("R1_DROP"))?, "Some(\"x\") None".into())?;
    same("env_clear", said("env", run(SELF, "env").env_clear())?, "None None".into())?;
    // A PATH given to the child is the one searched, also from the child's directory.
    same("child PATH", said("cwd", run(NAME, "cwd").env("PATH", "/env:/bin"))?, said("cwd", &mut run(SELF, "cwd"))?)?;
    same("child PATH, its directory", said("cwd", run(NAME, "cwd").env("PATH", "/env:").current_dir("/bin"))?, "/bin".into())?;
    let lost = run(NAME, "cwd").env("PATH", "/env").output();
    same("not in the child PATH", lost.err().map(|e| e.kind()), Some(ErrorKind::NotFound))?;

    let mut c = run(SELF, "copy");
    c.stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped());
    let mut p = c.spawn().map_err(|e| format!("spawn: {e}"))?;
    p.stdin.take().unwrap().write_all(b"over three pipes").map_err(|e| format!("write: {e}"))?;
    let o = p.wait_with_output().map_err(|e| format!("wait_with_output: {e}"))?;
    same("stdout", o.stdout.as_slice(), b"OVER THREE PIPES".as_slice())?;
    same("stderr", o.stderr.as_slice(), b"16 bytes".as_slice())?;

    // A child's own pid and its group: the parent's, its own, another child's.
    let group = |c: &mut Command| -> Result<(i32, i32), String> {
        let s = said("group", c)?;
        let (pid, pgrp) = s.split_once(' ').ok_or(format!("group: {s:?}"))?;
        Ok((pid.parse().map_err(|_| s.clone())?, pgrp.parse().map_err(|_| s.clone())?))
    };
    let mine = unsafe { getpgrp() };
    same("inherited group", group(&mut run(SELF, "group"))?.1, mine)?;
    let (pid, own) = group(run(SELF, "group").process_group(0))?;
    same("process_group(0)", own, pid)?;
    let mut lead = run(SELF, "wait").process_group(0).spawn().map_err(|e| format!("spawn lead: {e}"))?;
    let of_lead = lead.id() as i32;
    let joined = group(run(SELF, "group").process_group(of_lead));
    lead.kill().map_err(|e| format!("kill lead: {e}"))?;
    lead.wait().map_err(|e| format!("wait lead: {e}"))?;
    same("joined group", joined?.1, of_lead)?;
    let gone = run(SELF, "group").process_group(of_lead).output();
    same("group with nobody in it", gone.err().map(|e| e.kind()), Some(ErrorKind::PermissionDenied))?;

    let mut p = run(SELF, "wait").spawn().map_err(|e| format!("spawn wait: {e}"))?;
    same("try_wait", p.try_wait().map_err(|e| format!("try_wait: {e}"))?.is_none(), true)?;
    p.kill().map_err(|e| format!("kill: {e}"))?;
    let st = p.wait().map_err(|e| format!("wait: {e}"))?;
    same("killed", (st.code(), st.signal()), (None, Some(9)))?;

    // What needs a fork is refused; it is never left out.
    let refused = |what: &str, r: std::io::Result<std::process::ExitStatus>| {
        same(what, r.err().map(|e| e.kind()), Some(ErrorKind::Unsupported))
    };
    refused("uid", run(SELF, "code").uid(1).status())?;
    refused("pre_exec", unsafe { run(SELF, "code").pre_exec(|| Ok(())) }.status())?;
    same("exec", run(SELF, "code").exec().kind(), ErrorKind::Unsupported)?;
    Ok(19)
}

/// This program's own file, whole.
fn file() -> Result<usize, String> {
    let all = std::fs::read(SELF).map_err(|e| format!("read: {e}"))?;
    let meta = std::fs::metadata(SELF).map_err(|e| format!("metadata: {e}"))?;
    same("length", all.len() as u64, meta.len())?;
    same("magic", all.get(..4), Some(b"\x7fELF".as_slice()))?;
    Ok(all.len())
}

/// A connection over the loopback interface with both ends here, then a port nobody listens on.
fn tcp() -> Result<(), String> {
    const HERE: &str = "127.0.0.1:7719";
    let l = TcpListener::bind(HERE).map_err(|e| format!("bind: {e}"))?;
    let served = std::thread::spawn(move || -> std::io::Result<()> {
        let (mut s, _) = l.accept()?;
        let mut four = [0u8; 4];
        s.read_exact(&mut four)?;
        four.make_ascii_uppercase();
        s.write_all(&four)
    });
    let mut c = TcpStream::connect(HERE).map_err(|e| format!("connect: {e}"))?;
    c.write_all(b"ping").map_err(|e| format!("write: {e}"))?;
    let mut back = String::new();
    c.read_to_string(&mut back).map_err(|e| format!("read: {e}"))?;
    served.join().unwrap().map_err(|e| format!("server: {e}"))?;
    same("answer", back, "PING".into())?;
    let nobody = TcpStream::connect("127.0.0.1:9");
    same("nobody listens", nobody.err().map(|e| e.kind()), Some(ErrorKind::ConnectionRefused))
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.len() == 3 && args[1] == "child" {
        std::process::exit(child(&args[2]));
    }
    println!("R1-HELLO: std alive on thylacine");
    let mut ok = true;

    // HashMap (alloc + hashing).
    let mut m: HashMap<String, u32> = HashMap::new();
    m.insert("thylacine".into(), 1936);
    m.insert("joey".into(), 7);
    if m.get("thylacine") == Some(&1936) && m.len() == 2 {
        println!("R1-HASHMAP: ok len={}", m.len());
    } else {
        println!("R1-HASHMAP: FAIL");
        ok = false;
    }

    // Threads (spawn + join over the pthread/torpor path).
    let handles: Vec<_> = (0..4u32).map(|i| std::thread::spawn(move || i * i)).collect();
    let sum: u32 = handles.into_iter().map(|h| h.join().unwrap()).sum();
    if sum == 0 + 1 + 4 + 9 {
        println!("R1-THREADS: ok sum={}", sum);
    } else {
        println!("R1-THREADS: FAIL sum={}", sum);
        ok = false;
    }

    // A panic that unwinds, caught (proves the unwinder + libunwind link).
    let caught = std::panic::catch_unwind(|| panic!("intentional R-1 unwind probe"));
    if caught.is_err() {
        println!("R1-PANIC-UNWIND: ok (caught)");
    } else {
        println!("R1-PANIC-UNWIND: FAIL (not caught)");
        ok = false;
    }

    // Starting programs.
    match command() {
        Ok(n) => println!("R1-COMMAND: ok {n} legs"),
        Err(e) => {
            println!("R1-COMMAND: FAIL {e}");
            ok = false;
        }
    }

    match file() {
        Ok(n) => println!("R1-FILE: ok {n} bytes"),
        Err(e) => {
            println!("R1-FILE: FAIL {e}");
            ok = false;
        }
    }

    match tcp() {
        Ok(()) => println!("R1-TCP: ok"),
        Err(e) => {
            println!("R1-TCP: FAIL {e}");
            ok = false;
        }
    }

    if ok {
        println!("R1-HELLO: PASS");
        std::process::exit(0);
    } else {
        println!("R1-HELLO: FAIL");
        std::process::exit(1);
    }
}
