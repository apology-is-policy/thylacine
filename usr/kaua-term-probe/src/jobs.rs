//! Which of a terminal's processes has its clipboard: the one that registered while its job
//! was in front, for as long as the job is there; none beside it, behind it or outside the
//! terminal's session. The terminal has the focus all the while, so whatever refuses here, it
//! is not the focus. Driven by tools/interactive/ls-halcyon-clipboard.exp, which types
//! Ctrl-Z, bg and fg.
use crate::{
    clipboard_client::{Client, Result},
    own_tile::expect,
};
use ::alloc::string::ToString;
use libhalcyon::{
    interaction_body::{Request, Scope},
    interaction_wire::Mode,
};
use libthyla_rs::{
    env,
    process::Command,
    t_putstr, t_setsid,
    time::{monotonic_ns, sleep, Duration},
};

const PROBE: &str = "/bin/kaua-term-probe";
const EPERM: i64 = -1;
const ENOENT: i64 = -2;
const EBUSY: i64 = -16;
const TEXT: &[u8] = b"copied by the job in front";
const PATIENCE_NS: u64 = 30_000_000_000;

fn pause() -> Result<()> {
    sleep(Duration::from_millis(50)).map_err(|_| "a pause")
}
/// The errno `q` is refused with, 0 when it is not.
fn errno(c: &mut Client, q: Request) -> i64 {
    match c.call(q) {
        Ok(_) => 0,
        Err(_) => c.last_errno,
    }
}
fn reads(c: &mut Client, why: &'static str) -> Result<()> {
    match c.text()? {
        Ok(text) if text == TEXT => Ok(()),
        _ => Err(why),
    }
}
/// A registration by the terminal, on a connection of its own, or the errno.
fn registers() -> Result<core::result::Result<Client, i64>> {
    let (mut c, session) = Client::open(false)?;
    match c.register(session) {
        Ok(()) => Ok(Ok(c)),
        Err(_) if c.last_errno != 0 => Ok(Err(c.last_errno)),
        Err(e) => Err(e),
    }
}
/// Registered: a change of the job in front takes the service a moment to hear of.
fn in_front() -> Result<Client> {
    let deadline = monotonic_ns() + PATIENCE_NS;
    loop {
        match registers()? {
            Ok(c) => return Ok(c),
            Err(_) if monotonic_ns() < deadline => pause()?,
            Err(_) => return Err("not registered in front"),
        }
    }
}
/// The errno of a read by a registration that this process had.
fn by_old(scope: Scope) -> Result<i64> {
    let (mut c, _) = Client::open(false)?;
    Ok(errno(&mut c, Request::Get { scope }))
}
/// No try gets a registration, for a second or more. Once that moment is past, it is the
/// kernel that refuses, and neither a change on its way nor a place that is taken.
fn refused_throughout(why: &'static str) -> Result<()> {
    for n in 0..20 {
        match registers()? {
            Ok(_) => return Err(why),
            Err(errno) if n >= 10 => expect(errno, EPERM, "refused for another reason")?,
            Err(_) => {}
        }
        pause()?;
    }
    Ok(())
}

/// A second process of the job in front, which has the numbers of the first one's
/// registration from its arguments.
fn beside() -> Result<()> {
    let mut told = [0; 4];
    for (at, n) in (3..).zip(&mut told) {
        *n = env::args()
            .nth(at)
            .and_then(|a| core::str::from_utf8(a).ok()?.parse().ok())
            .ok_or("the registration's numbers")?;
    }
    let [session, controller, context, epoch] = told;
    let scope = Scope {
        session,
        controller,
        context,
        epoch,
    };
    let (mut c, found) = Client::open(false)?;
    if found != session {
        return Err("(premise) one session");
    }
    let mode = Request::Mode {
        scope,
        sequence: 9,
        mode: Mode::Visual,
        readonly: true,
        label: "beside",
    };
    for (q, why) in [
        (Request::Get { scope }, "it read by another's registration"),
        (
            Request::Begin { scope, length: 1 },
            "it copied by another's registration",
        ),
        (mode, "it spoke for another's registration"),
        (Request::Unbind { scope }, "it ended another's registration"),
    ] {
        expect(errno(&mut c, q), ENOENT, why)?;
    }
    c.register(session).ok();
    expect(c.last_errno, EBUSY, "a terminal has a second program")
}
/// A member of the job in front, which then leaves the terminal's session: the one call
/// between the two answers is what makes the difference.
fn away() -> Result<()> {
    let mut c = in_front()?;
    c.call(Request::Unbind { scope: c.scope })?;
    drop(c);
    // SAFETY: a call without operands.
    if unsafe { t_setsid() } < 0 {
        return Err("leave the session");
    }
    refused_throughout("a process of another session registered")
}

pub fn test(mode: &str) -> Result<()> {
    match mode {
        "jobs" => {}
        "jobs-beside" => return beside(),
        "jobs-away" => return away(),
        _ => return Err("mode"),
    }
    let mut front = in_front()?;
    front.replace(TEXT)?;
    let was = front.scope;
    let mut other = Command::new(PROBE);
    other.arg("--clipboard").arg("jobs-beside");
    for n in [was.session, was.controller, was.context, was.epoch] {
        other.arg(n.to_string());
    }
    let mut other = other.spawn().map_err(|_| "start a second process")?;
    if !other.wait().map_err(|_| "wait for it")?.success() {
        return Err("a second process of the job");
    }
    reads(&mut front, "after the second process")?;

    // Whoever drives this stops the job, and has it go on behind the shell.
    t_putstr("clipboard-probe: jobs STOP\n");
    let deadline = monotonic_ns() + PATIENCE_NS;
    // The stop can fall between two calls of one read, and the service closes a connection
    // whose registration is over: whatever fails ends this, behind the shell.
    while matches!(front.text(), Ok(Ok(_))) {
        if monotonic_ns() >= deadline {
            return Err("it reads on, stopped or not");
        }
        pause()?;
    }
    drop(front);
    expect(
        by_old(was)?,
        ENOENT,
        "behind, by the registration from the front",
    )?;
    refused_throughout("a job behind the shell registered")?;
    t_putstr("clipboard-probe: jobs BEHIND\n");
    let mut again = in_front()?;
    expect(
        by_old(was)?,
        ENOENT,
        "the first registration came back with the foreground",
    )?;
    reads(&mut again, "in front again")?;
    again.call(Request::Unbind { scope: again.scope })?;
    drop(again);
    let mut other = Command::new(PROBE)
        .arg("--clipboard")
        .arg("jobs-away")
        .spawn()
        .map_err(|_| "start one that leaves")?;
    if !other.wait().map_err(|_| "wait for it")?.success() {
        return Err("one that left the session");
    }
    reads(&mut in_front()?, "after the one that left")
}
