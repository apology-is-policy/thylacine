// /bin/caps-probe -- does this process hold CAP_SET_IDENTITY?
//
// There is no leaf that prints a Proc's caps, so the probe asks the one gate
// that reads the bit: SYS_SPAWN with an identity request is refused (-1)
// before anything else when the caller lacks CAP_SET_IDENTITY. Two arms, one
// variable apart: a PLAIN spawn of the same binary must succeed (the spawn
// path works; the binary exists), and the SAME spawn with an identity set
// must be refused. A refusal with the control green is the cap gate, not a
// broken spawn. Run from a session tile or the console shell: both must
// print REFUSED; login (which holds the cap) would print ACCEPTED.
//
// Output rides SYS_PUTS (the kernel console), so it reaches the serial log
// from a tile whose fd 1 is a pts.

#![no_std]
#![no_main]

extern crate alloc;

use libthyla_rs::process::Command;
use libthyla_rs::t_putstr;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

const TARGET: &str = "/bin/true";
/// Any real, non-SYSTEM principal id: the gate is on the caller's cap, not
/// on the target identity, so the value only has to pass the id validity
/// check.
const OTHER_PRINCIPAL: u32 = 1;

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    if let Some(stage) = libthyla_rs::env::args().nth(1) {
        if stage.starts_with(b"--seat-") {
            return core::str::from_utf8(stage).map(seat_probe).unwrap_or(2);
        }
        if stage == b"--stranger" { return stranger(); }
    }
    let mut rc = 0;
    match Command::new(TARGET).spawn() {
        Ok(mut c) => {
            let _ = c.wait();
            t_putstr("caps-probe: plain spawn OK\n");
        }
        Err(_) => {
            t_putstr("caps-probe: plain spawn FAILED -- control broken\n");
            rc = 2;
        }
    }
    match Command::new(TARGET)
        .identity(OTHER_PRINCIPAL, OTHER_PRINCIPAL, &[])
        .spawn()
    {
        Ok(mut c) => {
            let _ = c.wait();
            t_putstr("caps-probe: identity spawn ACCEPTED -- CAP_SET_IDENTITY leaked\n");
            rc = 1;
        }
        Err(_) => {
            t_putstr("caps-probe: identity spawn REFUSED\n");
        }
    }
    rc
}

// Witness authority from an ordinary Halcyon shell descendant. This probe has
// no special role: a successful test never grants it trusted seat access.
fn seat_probe(stage: &str) -> i64 {
    use libthyla_rs::{fs, err::Error};
    use lictor::endpoint as seat;
    let elevated = match stage {
        "--seat-baseline" | "--seat-restored" | "--seat-denied" | "--seat-cancelled"
        | "--seat-control" | "--seat-poisoned" | "--seat-chain" | "--seat-readback"
        | "--seat-pointer" | "--seat-answered" | "--seat-framed" | "--seat-refused"
        | "--seat-held" | "--seat-painted" | "--seat-waited" | "--seat-bound" => false,
        "--seat-elevated" => true,
        _ => return 2,
    };
    // The shell starts a foreground job in its own group, with the terminal already that
    // group's, so the first look finds both.
    let group = unsafe { libthyla_rs::t_getpgid(0) };
    if group <= 0 || group != unsafe { libthyla_rs::t_getpid() } || unsafe { libthyla_rs::t_tty_get_fg(1) } != group {
        t_putstr("seat-probe: FAIL caller did not start as the foreground PTY group\n");
        return 1;
    }
    for op in [seat::STATUS, seat::INPUT, seat::ACK, seat::FRAME, seat::KEY,
               seat::RESTORED, seat::FAIL, seat::QUERY, seat::VISIBLE,
               seat::MASK, seat::GRANT, seat::CLIENT] {
        if seat::call(op, &mut seat::Message::default()).is_ok() {
            t_putstr("seat-probe: FAIL ordinary process reached trusted endpoint\n");
            return 1;
        }
    }
    let pci = unsafe { libthyla_rs::t_pci_claim(16) };
    if pci >= 0 {
        unsafe { libthyla_rs::t_close(pci); }
        t_putstr("seat-probe: FAIL ordinary process claimed GPU\n");
        return 1;
    }
    // Elevation overrides rwx, and what it makes on system's mount is system's own
    // (IDENTITY-DESIGN 9.7): only an elevated caller creates there or opens system's file
    // for write. The directory goes again, and the open writes nothing.
    let path = alloc::format!("/home/graphical-sak-{}", &stage[7..]);
    let create = fs::create_dir(&path);
    if elevated {
        let owner = fs::metadata(&path).map(|m| m.uid());
        let made = create.and(fs::remove_dir(&path));
        if made.is_err() {
            return seat_mismatch("a directory made and removed on system's mount", made);
        }
        if owner != Ok(libthyla_rs::T_PRINCIPAL_SYSTEM) {
            return seat_mismatch("the owner of what was made there", owner.map(|_| ()));
        }
    } else if create != Err(Error::PermissionDenied) {
        return seat_mismatch("create on system's mount", create);
    }
    let write = fs::OpenOptions::new().write(true).open("/thylacine-version").map(|_| ());
    let as_granted = if elevated { write.is_ok() } else { write == Err(Error::PermissionDenied) };
    if !as_granted {
        return seat_mismatch("write to system's file", write);
    }
    // One write: the kernel keeps a single console write whole, and any other
    // process's line can land between two, which breaks a scenario's needle.
    t_putstr(&alloc::format!("seat-probe: PASS {} (endpoint denied; GPU denied; DAC verified)\n", &stage[7..]));
    0
}

// Witness that Lictor serves no peer but the compositor the kernel names, across that
// compositor's death and its successor's start. A refusal is the broker hanging up at its
// accept, which this side's connect reads as EIO; any other error came from an earlier gate
// and shows nothing about the broker. Lictor says each refusal with the designation it read,
// so the scenario knows on which side of the restart a knock fell.
fn stranger() -> i64 {
    use core::time::Duration;
    use libthyla_rs::{err::Error, t_close, t_open, time::sleep, T_OREAD, T_WALK_OPEN_FROM_ROOT};
    // One every 5 ms: past the keeper's first back-off (50 ms) and a compositor's start.
    const GAP_KNOCKS: u32 = 60;
    let connect = |path: &[u8]| unsafe { t_open(T_WALK_OPEN_FROM_ROOT, path.as_ptr(), path.len(), T_OREAD) };
    let failed = |why: &str| -> i64 { t_putstr(&alloc::format!("stranger: FAIL {}\n", why)); 1 };
    let knock = || -> Result<(), alloc::string::String> {
        let root = connect(b"/srv/lictor");
        if root >= 0 {
            unsafe { t_close(root); }
            return Err("admitted by the seat broker".into());
        }
        match Error::from_syscall_return(root) {
            Err(Error::Io) => Ok(()),
            _ => Err(alloc::format!("the knock never reached the broker ({})", root)),
        }
    };
    let ctl_answers = |root: i64| {
        let ctl = unsafe { t_open(root, b"ctl".as_ptr(), 3, T_OREAD) };
        if ctl >= 0 { unsafe { t_close(ctl); } }
        ctl >= 0
    };
    let standing = connect(b"/srv/tapestry");
    if standing < 0 || !ctl_answers(standing) { return failed("no compositor before the restart"); }
    if let Err(why) = knock() { return failed(&alloc::format!("before the restart: {}", why)); }
    let pid = unsafe { libthyla_rs::t_getpid() };
    t_putstr(&alloc::format!("stranger: pid={} refused before the restart\n", pid));
    // The connection dies with the compositor it reached, never moving to the next.
    let mut passes = 0;
    while ctl_answers(standing) {
        passes += 1;
        if passes > 40_000 { return failed("the compositor never went"); }
        let _ = sleep(Duration::from_millis(3));
    }
    unsafe { t_close(standing); }
    for n in 0..GAP_KNOCKS {
        if let Err(why) = knock() { return failed(&alloc::format!("{} knocks after the death: {}", n, why)); }
        let _ = sleep(Duration::from_millis(5));
    }
    // Its successor serves only once Lictor has admitted it.
    passes = 0;
    loop {
        let root = connect(b"/srv/tapestry");
        let up = root >= 0 && ctl_answers(root);
        if root >= 0 { unsafe { t_close(root); } }
        if up { break; }
        passes += 1;
        if passes > 1_500 { return failed("no compositor came after the restart"); }
        let _ = sleep(Duration::from_millis(20));
    }
    if let Err(why) = knock() { return failed(&alloc::format!("after the restart: {}", why)); }
    t_putstr(&alloc::format!("stranger: PASS pid={} refused at each of {} knocks\n", pid, GAP_KNOCKS + 2));
    0
}

fn seat_mismatch(leg: &str, seen: Result<(), libthyla_rs::err::Error>) -> i64 {
    let line = match seen {
        Ok(()) => alloc::format!("seat-probe: FAIL {}: admitted\n", leg),
        Err(e) => alloc::format!("seat-probe: FAIL {}: {}\n", leg, e),
    };
    t_putstr(&line);
    1
}
