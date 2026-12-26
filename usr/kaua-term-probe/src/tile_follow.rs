//! prowl and quarry in a tile whose size changes (kaua::source::PollSource::follow_size), and
//! the wait they do it with (libthyla_rs::notes::PollNote). Driven by
//! tools/interactive/tile-follow.exp.
//!
//! The wait has a child of its own, since `tty:winch` is the kernel's to post. The child
//! catches `usr1`: a note that comes while it works ends its next poll, one that comes inside
//! ends that one, and an fd and the deadline still do. `interrupt`, which it does not catch,
//! ends it as before, and so does `usr1` once it has put the watch down.
//!
//! prowl itself is ended by `interrupt` too, which only its parent may post, so that a small
//! parent is in the tile with it; and by the end of its terminal. quarry draws its whole screen
//! again after a benchmark. The engine is this program, bound over the real one: it prints on
//! quarry's screen while the tile is smaller for a while.
//!
//! Started with `&` they are behind the shell (PTY-DESIGN 4.2): the first key that the shell gets
//! stops them. `fg` gives them the whole picture without another key, and raw keys.
use crate::nora_tile::{console, Result, Tile, PATIENCE_NS, PROMPT};
use ::alloc::format;
use libthyla_rs::{
    env,
    io::{stdin, stdout, Read, Write},
    notes::{send, NoteClass, NoteTarget, PollNote},
    poll::{PollEvents, PollSet, PollTimeout},
    process::{pipe, Command, Stdio},
    procs, t_putstr, t_wait_pid_for,
    time::{monotonic_ns, sleep, Duration},
    T_WAIT_PACKED,
};

/// Longer than anything here takes, and what a lost note costs.
const LONG_MS: u32 = 5000;
const WORK_NS: u64 = 300_000_000;

fn say(step: u8) {
    let _ = stdout().write_all(&[step]);
    let _ = stdout().flush();
}

/// `None` when the note came, else whether fd 0 can be read.
fn wait(set: &mut PollSet, note: &PollNote, ms: u32) -> libthyla_rs::err::Result<Option<bool>> {
    let found = set.poll_or_note(PollTimeout::Millis(ms), note)?;
    Ok(found.map(|mut fds| fds.any(|ev| ev.fd == 0 && ev.is_readable())))
}

/// The program that is watched. Its status says what went wrong; a note ends it in the end.
pub fn child() -> i64 {
    let Ok(note) = PollNote::catch("usr1", NoteClass::Usr1) else {
        return 2;
    };
    let mut set = PollSet::new();
    set.add(&stdin(), PollEvents::READ);
    // Works, and asks the kernel for nothing meanwhile.
    say(b'1');
    let start = monotonic_ns();
    while monotonic_ns() - start < WORK_NS {
        core::hint::spin_loop();
    }
    if wait(&mut set, &note, LONG_MS) != Ok(None) {
        return 3;
    }
    say(b'2');
    if wait(&mut set, &note, LONG_MS) != Ok(None) {
        return 4;
    }
    say(b'3');
    if wait(&mut set, &note, LONG_MS) != Ok(Some(true)) {
        return 5;
    }
    let _ = stdin().read(&mut [0u8; 1]);
    if wait(&mut set, &note, 50) != Ok(Some(false)) {
        return 6;
    }
    say(b'4');
    if env::args().any(|a| a == b"--drop") {
        drop(note);
        say(b'5');
        let _ = sleep(Duration::from_millis(LONG_MS as u64));
        return 7;
    }
    match wait(&mut set, &note, LONG_MS) {
        Ok(None) => 8,
        _ => 9,
    }
}

fn why(status: i32) -> &'static str {
    match status {
        2 => "the note cannot be caught",
        3 => "a note that came while the program worked is lost",
        4 => "a note does not end the poll",
        5 => "a readable fd does not end the poll",
        6 => "the deadline does not end the poll",
        7 => "a note that is not watched any more does not end the program",
        8 => "a note that nobody caught ends the poll",
        9 => "a note that nobody caught does not end the program",
        _ => "the watched program says something else",
    }
}

/// Runs the child to the note `last`, which has to end it: its wait word names the note's
/// signal then, and otherwise the status that the child gave.
fn watch(last: &'static str, signal: i32, drop_first: bool) -> Result {
    let (mut up, up_end) = pipe().map_err(|_| "a pipe")?;
    let (down_end, mut down) = pipe().map_err(|_| "a pipe")?;
    let mut command = Command::new(PROBE);
    command.arg("--tile-follow-child");
    if drop_first {
        command.arg("--drop");
    }
    let child = command
        .stdin(Stdio::File(down_end))
        .stdout(Stdio::File(up_end))
        .spawn()
        .map_err(|_| "spawn the watched program")?;
    let pid = child.pid();
    let mut talk = || -> Option<()> {
        let mut wait_for = |step: u8| -> Option<()> {
            let mut b = [0u8; 1];
            (up.read(&mut b).ok()? == 1 && b[0] == step).then_some(())
        };
        let post = |name| send(NoteTarget::Pid(pid), name).ok();
        let inside = || sleep(Duration::from_millis(200)).ok();
        wait_for(b'1')?;
        post("usr1")?;
        wait_for(b'2')?;
        inside()?;
        post("usr1")?;
        wait_for(b'3')?;
        inside()?;
        down.write_all(b"x").ok()?;
        wait_for(b'4')?;
        if drop_first {
            wait_for(b'5')?;
        }
        inside()?;
        post(last)
    };
    let told = talk();
    let mut word: i32 = 0;
    // SAFETY: one i32 that lives over the call; nothing else reaps this child.
    if unsafe { t_wait_pid_for(pid, T_WAIT_PACKED, &mut word) } != i64::from(pid) {
        return Err("wait for the watched program");
    }
    match word & 0x7f {
        0 => return Err(why(word >> 8)),
        by if by != signal => return Err("something else ended the watched program"),
        _ => {}
    }
    told.ok_or("the watched program ended too early")?;
    t_putstr(&format!(
        "tile-follow: `{}` ended the watched program\n",
        last
    ));
    Ok(())
}

const WINCH: (&str, NoteClass) = ("tty:winch", NoteClass::Tty);
const ENDED: &str = "ended-by-signal-";

/// The parent of a program in a tile: when the tile is resized it posts `interrupt` to the
/// program, and says on the screen what ended it.
pub fn parent() -> i64 {
    let Some(Ok(name)) = env::args().nth(2).map(core::str::from_utf8) else {
        return 2;
    };
    let Ok(cue) = PollNote::catch(WINCH.0, WINCH.1) else {
        return 3;
    };
    let Ok(child) = Command::new(name).spawn() else {
        return 4;
    };
    if !matches!(
        PollSet::new().poll_or_note(PollTimeout::Millis(2 * LONG_MS), &cue),
        Ok(None)
    ) {
        return 5;
    }
    drop(cue);
    let _ = sleep(Duration::from_millis(300));
    let mut word: i32 = 0;
    // SAFETY: one i32 that lives over the call; nothing else reaps this child.
    if send(NoteTarget::Pid(child.pid()), "interrupt").is_err()
        || unsafe { t_wait_pid_for(child.pid(), T_WAIT_PACKED, &mut word) } < 0
    {
        return 6;
    }
    let said = format!("\x1b[?1049l\r\n{}{}\r\n", ENDED, word & 0x7f);
    let _ = stdout().write_all(said.as_bytes());
    let _ = stdout().flush();
    let _ = sleep(Duration::from_millis(LONG_MS as u64));
    0
}

/// This program, by the name that a mutant of it has another of.
const PROBE: &str = "/bin/kaua-term-probe";
const NOISE: &str = "a line of the engine";
/// quarry's last line after a benchmark: the result stands where the keys did.
const RESULT: &str = "sw: ";

/// Stands in for the engine of a benchmark.
pub fn engine() -> i64 {
    for _ in 0..40 {
        let _ = stdout().write_all(NOISE.as_bytes());
        let _ = stdout().write_all(b"\r\n");
    }
    let _ = stdout().flush();
    let _ = sleep(Duration::from_millis(1500));
    0
}

struct Shows {
    name: &'static str,
    top: &'static str,
    bottom: &'static str,
    unlike: [&'static str; 3],
}

const PROGRAMS: [Shows; 2] = [
    Shows {
        name: "prowl",
        top: "prowl   procs:",
        bottom: "up/dn move  d detail",
        unlike: [
            "prowl does not fill the tile it starts in",
            "prowl does not fill a tile with more rows than it started with",
            "prowl does not fill a tile with fewer rows than it started with",
        ],
    },
    Shows {
        name: "quarry",
        top: "quarry   the GPU demo bench",
        bottom: "Enter play   d timedemo",
        unlike: [
            "quarry does not fill the tile it starts in",
            "quarry does not fill a tile with more rows than it started with",
            "quarry does not fill a tile with fewer rows than it started with",
        ],
    },
];

/// The program's first line in the first row and its last line in the last.
fn fills(tile: &Tile, p: &Shows) -> bool {
    tile.row(0).contains(p.top) && tile.row(tile.rows - 1).contains(p.bottom)
}

fn follow(tile: &mut Tile, p: &Shows) -> Result {
    tile.resize(80, 24)?;
    // A prompt that is drawn for a key: the shell reads again, and at this size.
    tile.type_text("\n")?;
    tile.until("no prompt in the tile", |t| t.cells.contains(&PROMPT))?;
    tile.type_text(&format!("{}\n", p.name))?;
    tile.until(p.unlike[0], |t| fills(t, p))?;
    tile.resize(100, 40)?;
    tile.until(p.unlike[1], |t| fills(t, p))?;
    tile.resize(60, 12)?;
    tile.until(p.unlike[2], |t| fills(t, p))?;
    tile.type_text("q")?;
    tile.until("the shell is not back", |t| {
        (0..t.rows).any(|r| t.row(r).contains(PROMPT)) && !fills(t, p)
    })
}

/// `d` runs the engine on quarry's terminal, and the tile is another size for a while.
fn benchmark(tile: &mut Tile, p: &Shows) -> Result {
    tile.type_text(&format!("bind {} /bin/tyr-quake\n", PROBE))?;
    tile.type_text(&format!("{}\n", p.name))?;
    tile.until(p.unlike[0], |t| fills(t, p))?;
    tile.type_text("d")?;
    tile.until("the benchmark prints nothing on quarry's terminal", |t| {
        (0..t.rows).any(|r| t.row(r).contains(NOISE))
    })?;
    tile.resize(60, 7)?;
    let _ = sleep(Duration::from_millis(300));
    tile.resize(60, 12)?;
    tile.until(
        "quarry does not draw its whole screen again after a benchmark",
        |t| {
            t.row(0).contains(p.top)
                && t.row(t.rows - 1).contains(RESULT)
                && !(0..t.rows).any(|r| t.row(r).contains(NOISE))
        },
    )?;
    tile.type_text("q")
}

/// The tile's shell runs `line`, and the program fills the tile. A program that the tile hosts
/// without a shell has no controlling terminal, and none of its notes.
fn filled_by(tile: &mut Tile, line: &str, p: &Shows) -> Result {
    tile.type_text("\n")?;
    tile.until("no prompt in the tile", |t| t.cells.contains(&PROMPT))?;
    tile.type_text(line)?;
    tile.until(p.unlike[0], |t| fills(t, p))
}

fn says(t: &Tile, what: &str) -> bool {
    (0..t.rows).any(|r| t.row(r).contains(what))
}

fn behind(p: &Shows) -> Result {
    let mut tile = Tile::start(80, 24)?;
    let stopped = format!("Stopped (tty input)  {}", p.name);
    let mut watched = || -> Result {
        tile.type_text("\n")?;
        tile.until("no prompt in the tile", |t| t.cells.contains(&PROMPT))?;
        tile.type_text(&format!("{} &\n", p.name))?;
        // The shell's prompt may stand over a part of the picture.
        tile.until("the program does not draw in the background", |t| {
            says(t, p.top) || says(t, p.bottom)
        })?;
        // It waits for a key by now, or this leg fails.
        let _ = sleep(Duration::from_millis(300));
        // More lines than the tile has: nothing of the picture is left.
        tile.type_text(&format!("{} -window\n", PROBE))?;
        tile.until("a key for the shell does not stop the program behind it", |t| {
            says(t, &stopped) && !says(t, p.top) && !says(t, p.bottom)
        })?;
        tile.type_text("fg\n")?;
        tile.until("`fg` does not bring the picture back", |t| fills(t, p))?;
        tile.type_text("q")?;
        tile.until("after `fg` a key waits for Enter", |t| !fills(t, p))
    };
    let seen = watched();
    let ended = tile.end(seen.is_err());
    seen.and(ended)
}

fn interrupted(p: &Shows) -> Result {
    let path = format!("/bin/{}", p.name);
    let line = format!("{} --tile-follow-parent {}\n", PROBE, path);
    let mut tile = Tile::start(60, 12)?;
    let seen = filled_by(&mut tile, &line, p).and_then(|()| {
        tile.resize(60, 14)?;
        let signal = format!("{}2 ", ENDED);
        tile.until("`interrupt` does not end prowl", |t| {
            (0..t.rows).any(|r| t.row(r).contains(&signal))
        })
    });
    let ended = tile.end(true);
    seen.and(ended)
}

fn hung_up(p: &Shows) -> Result {
    let there = || procs::list().map(|all| all.iter().any(|row| row.name == p.name));
    let mut tile = Tile::start(60, 12)?;
    let seen = filled_by(&mut tile, &format!("{}\n", p.name), p)
        .and_then(|()| there().map_err(|_| "read /proc"))
        .and_then(|there| there.then_some(()).ok_or("prowl is not in /proc"));
    let ended = tile.end(true);
    seen.and(ended)?;
    let limit = monotonic_ns().saturating_add(PATIENCE_NS);
    while there().map_err(|_| "read /proc")? {
        if monotonic_ns() >= limit {
            return Err("prowl outlives its terminal");
        }
        let _ = sleep(Duration::from_millis(50));
    }
    Ok(())
}

fn test() -> Result {
    // In a tile neither the console's size nor its lack of one is of any use.
    t_putstr(&format!("tile-follow: the console says `{}`\n", console()?));
    watch("interrupt", 2, false)?;
    watch("usr1", 10, true)?;
    let mut tile = Tile::start(80, 24)?;
    let seen = PROGRAMS
        .iter()
        .try_for_each(|p| follow(&mut tile, p))
        .and_then(|()| benchmark(&mut tile, &PROGRAMS[1]));
    let ended = tile.end(seen.is_err());
    seen.and(ended)?;
    interrupted(&PROGRAMS[0])?;
    hung_up(&PROGRAMS[0])?;
    PROGRAMS.iter().try_for_each(behind)?;
    t_putstr("tile-follow: PASS -- prowl and quarry draw for their tile, stop behind the shell, and a note or a hangup still ends prowl\n");
    Ok(())
}

pub fn run() -> i64 {
    match test() {
        Ok(()) => 0,
        Err(why) => {
            t_putstr(&format!("tile-follow: FAIL -- {}\n", why));
            1
        }
    }
}
