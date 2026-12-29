//! A program that draws its own tiles and reaches the clipboard by `own/interaction`
//! (HALCYON-INTERACTION-ABI.md, "A program with a tile of its own"). Started in a terminal,
//! so that it is that terminal's foreground program as well, by the other path. Driven by
//! tools/interactive/ls-halcyon-clipboard.exp.
use crate::{
    admission::{focus, leaf, relative},
    clipboard_client::{publish, read_errno, Client, Result},
};
use ::alloc::string::String;
use libhalcyon::{interaction_body::Request, interaction_wire::Mode};
use libthyla_rs::{
    env,
    io::Read,
    process::Command,
    t_putstr, t_read, t_write,
    time::{monotonic_ns, sleep, Duration},
    T_OREAD, T_OWRITE,
};
use tapestry::{EventRing, Surface, TEV_KEY, TEV_PTR_BTN};

const PROBE: &str = "/bin/kaua-term-probe";
const EPERM: i64 = -1;
const EBUSY: i64 = -16;
const TEXT: &[u8] = b"copied in a tile of its own";
const PATIENCE_NS: u64 = 5_000_000_000;

/// The errno of a registration by `own`, 0 when it is taken.
fn asked() -> Result<(Client, i64)> {
    let (mut c, session) = Client::open(true)?;
    let errno = match c.register(session) {
        Ok(()) => 0,
        Err(_) if c.last_errno != 0 => c.last_errno,
        Err(e) => return Err(e),
    };
    Ok((c, errno))
}
fn expect(got: i64, want: i64, why: &'static str) -> Result<()> {
    if got == want {
        return Ok(());
    }
    t_putstr(&::alloc::format!(
        "clipboard-probe: errno {got}, not {want}\n"
    ));
    Err(why)
}
fn reads(c: &mut Client, why: &'static str) -> Result<()> {
    match c.text()? {
        Ok(text) if text == TEXT => Ok(()),
        _ => Err(why),
    }
}
fn refused(c: &mut Client, why: &'static str) -> Result<()> {
    expect(c.text()?.err().unwrap_or(0), EPERM, why)
}
/// The focused leaf: before this program has a tile, its terminal's.
fn focused(ring: &EventRing) -> Result<u32> {
    let mut text = String::new();
    relative(ring.root(), "layout", T_OREAD as u32)?
        .read_to_string(&mut text)
        .map_err(|_| "layout read")?;
    text.lines()
        .filter_map(|l| l.split_whitespace().next()?.strip_suffix('*')?.parse().ok())
        .next()
        .ok_or("no focused leaf")
}
/// The middle of leaf `at` as the tablet's axes count it, 0 to 32767 over the display.
fn middle(ring: &EventRing, at: u32) -> Result<(u32, u32)> {
    let mut text = String::new();
    relative(ring.root(), "layout", T_OREAD as u32)?
        .read_to_string(&mut text)
        .map_err(|_| "layout read")?;
    let row = text.lines().find(|l| {
        let id = l.split_whitespace().next().unwrap_or("");
        id.trim_end_matches('*').parse() == Ok(at)
    });
    let rect = row.and_then(|l| l.split_once('[')?.1.split_once(']'));
    let mut n = rect
        .ok_or("its rectangle")?
        .0
        .split(',')
        .map(|n| n.parse::<u32>());
    let mut next = || n.next().and_then(|n| n.ok()).ok_or("its rectangle");
    let (x, y, w, h) = (next()?, next()?, next()?, next()?);
    let (dw, dh) = ring.display_dims().ok_or("the display")?;
    Ok(((x + w / 2) * 32767 / dw, (y + h / 2) * 32767 / dh))
}
/// Somebody presses a key in this tile, which has the focus. The scenario does it when it
/// reads the line.
fn pressed(surface: &mut Surface) -> Result<()> {
    handed(surface, TEV_KEY, "PRESS")
}
/// Somebody presses Super and nothing with it.
fn modifier(surface: &mut Surface) -> Result<()> {
    handed(surface, TEV_KEY, "MODIFIER")
}
/// A key is held in the terminal, and the focus comes to this program's tile meanwhile:
/// what the keyboard says of that key from then on is no press here.
fn held(ring: &EventRing, own: &mut Client, terminal: u32, at: u32) -> Result<()> {
    focus(ring, terminal)?;
    t_putstr("clipboard-probe: own HELD\n");
    sleep(Duration::from_millis(1500)).map_err(|_| "a pause")?;
    focus(ring, at)?;
    sleep(Duration::from_millis(500)).map_err(|_| "a pause")?;
    refused(own, "a key that was held since before counted")?;
    // The key was held indeed: the terminal has it, over three seconds' worth.
    focus(ring, terminal)?;
    t_putstr("clipboard-probe: own ENTER\n");
    let (mut line, mut n) = ([0u8; 256], 0);
    while n == 0 || line[n - 1] != b'\n' {
        let got = unsafe { t_read(0, line[n..].as_mut_ptr(), line.len() - n) };
        if got <= 0 {
            return Err("the held key's line");
        }
        n += got as usize;
    }
    if n < 90 || line[..n - 1].iter().any(|&b| b != b'a') {
        return Err("the key was not held");
    }
    Ok(())
}
fn clicked(ring: &EventRing, surface: &mut Surface, at: u32) -> Result<()> {
    let (x, y) = middle(ring, at)?;
    handed(surface, TEV_PTR_BTN, &::alloc::format!("CLICK {x} {y}"))
}
fn handed(surface: &mut Surface, kind: u16, ask: &str) -> Result<()> {
    while surface.poll_event().map_err(|_| "its events")?.is_some() {}
    t_putstr(&::alloc::format!("clipboard-probe: own {ask}\n"));
    let deadline = monotonic_ns() + 4 * PATIENCE_NS;
    loop {
        match surface.poll_event().map_err(|_| "its events")? {
            Some(e) if e.kind == kind && e.value == 1 => return Ok(()),
            Some(_) => {}
            None if monotonic_ns() >= deadline => return Err("nobody pressed anything"),
            None => sleep(Duration::from_millis(20)).map_err(|_| "a pause")?,
        }
    }
}
fn tile(ring: &EventRing) -> Result<(Surface, u32)> {
    let mut surface = Surface::open_on(ring, 320, 200).map_err(|_| "a tile")?;
    surface.present(None).map_err(|_| "its first frame")?;
    let id = leaf(ring, &surface)?;
    Ok((surface, id))
}

/// Another process, started by one that has two tiles and is registered: refused by
/// those, and taken by one of its own, beside its parent.
fn child() -> Result<()> {
    expect(asked()?.1, EPERM, "a child came in by its parent's tile")?;
    let ring = EventRing::connect().map_err(|_| "compositor")?;
    let (mut surface, at) = tile(&ring)?;
    focus(&ring, at)?;
    let (mut own, errno) = asked()?;
    expect(errno, 0, "a second program refused with a tile")?;
    refused(
        &mut own,
        "a key pressed in the parent's tile served its child",
    )?;
    pressed(&mut surface)?;
    reads(&mut own, "in the child's tile")
}
/// Registers as soon as the service has let the earlier connection go.
fn again() -> Result<Client> {
    let deadline = monotonic_ns() + PATIENCE_NS;
    loop {
        if let Ok((c, 0)) = asked() {
            return Ok(c);
        }
        if monotonic_ns() >= deadline {
            return Err("not registered again");
        }
        sleep(Duration::from_millis(50)).map_err(|_| "a pause")?;
    }
}
/// Secure attention with a registration of this kind alive. The focus stays in the tile all
/// the while, so it is the trusted screen alone that ends what the press before it gave.
fn hold() -> Result<()> {
    let ring = EventRing::connect().map_err(|_| "compositor")?;
    let (mut surface, at) = tile(&ring)?;
    focus(&ring, at)?;
    let mut own = again()?;
    pressed(&mut surface)?;
    own.replace(TEXT)?;
    t_putstr("clipboard-probe: own SAK READY\n");
    // Its connection ends with the trusted screen, and nothing else ends it.
    let deadline = monotonic_ns() + 12 * PATIENCE_NS;
    while own.call(Request::Hello).is_ok() {
        if monotonic_ns() >= deadline {
            return Err("SAK retained the connection of a program with a tile");
        }
        sleep(Duration::from_millis(50)).map_err(|_| "a pause")?;
    }
    drop(own);
    let mut own = loop {
        match again() {
            Err(_) if monotonic_ns() < deadline => {}
            r => break r?,
        }
    };
    if focused(&ring)? != at {
        return Err("(premise) the focus stayed in its tile");
    }
    refused(
        &mut own,
        "a key from before the trusted screen counted after it",
    )?;
    // Whoever drives this reads the end of the trusted screen first.
    sleep(Duration::from_millis(1500)).map_err(|_| "a pause")?;
    pressed(&mut surface)?;
    reads(&mut own, "after SAK, registered again")
}
/// The focus goes to and fro between two tiles that are both registered, by programs that
/// ask for it as fast as they are answered. Nobody can read of each change in time, and the
/// session has to stand it.
fn storm() -> Result<()> {
    let ring = EventRing::connect().map_err(|_| "compositor")?;
    let terminal = focused(&ring)?;
    let (mut surface, at) = tile(&ring)?;
    focus(&ring, at)?;
    let mut own = again()?;
    let mut others = ::alloc::vec::Vec::new();
    for _ in 0..4 {
        let other = Command::new(PROBE)
            .arg("--clipboard")
            .arg("own-flap")
            .arg(::alloc::format!("{terminal}"))
            .arg(::alloc::format!("{at}"))
            .spawn();
        others.push(other.map_err(|_| "start a flapper")?);
    }
    for mut other in others {
        if !other.wait().map_err(|_| "wait for a flapper")?.success() {
            return Err("a flapper");
        }
    }
    focus(&ring, at)?;
    pressed(&mut surface)?;
    own.replace(TEXT)?;
    reads(&mut own, "on the registration from before the storm")
}
fn flap() -> Result<()> {
    let ring = EventRing::connect().map_err(|_| "compositor")?;
    let mut tiles = ::alloc::vec::Vec::new();
    for n in [3, 4] {
        let id = env::args().nth(n).ok_or("which tile")?;
        let id = core::str::from_utf8(id).map_err(|_| "which tile")?;
        tiles.push(relative(
            ring.root(),
            &::alloc::format!("pane/{id}/ctl"),
            T_OWRITE as u32,
        )?);
    }
    let (end, mut asked) = (monotonic_ns() + 3_000_000_000, 0);
    while monotonic_ns() < end {
        for t in &tiles {
            if unsafe { t_write(t.as_raw_fd() as i64, b"focus".as_ptr(), 5) } != 5 {
                return Err("focus verb");
            }
            asked += 1;
        }
    }
    t_putstr(&::alloc::format!(
        "clipboard-probe: own FLAPS {asked} in 3 s\n"
    ));
    Ok(())
}

/// The bar shows what this program says of itself while a tile of its own has the focus:
/// each time a line of the scenario's table, which names what the bar shows by then.
fn modes() -> Result<()> {
    let ring = EventRing::connect().map_err(|_| "compositor")?;
    let terminal = focused(&ring)?;
    let (_first, at_first) = tile(&ring)?;
    let (_second, at_second) = tile(&ring)?;
    focus(&ring, at_first)?;
    let mut own = again()?;
    let mut says = |own: &mut Client, sequence, mode, readonly| -> Result<()> {
        own.call(Request::Mode {
            scope: own.scope,
            sequence,
            mode,
            readonly,
            label: "own",
        })?;
        sleep(Duration::from_millis(900)).map_err(|_| "a pause")
    };
    says(&mut own, 1, Mode::Insert, false)?;
    focus(&ring, terminal)?;
    // Said behind the terminal's back, and shown when the focus is there again.
    says(&mut own, 2, Mode::Visual, true)?;
    focus(&ring, at_second)?;
    sleep(Duration::from_millis(900)).map_err(|_| "a pause")?;
    focus(&ring, at_first)?;
    says(&mut own, 3, Mode::Normal, false)?;
    own.call(Request::Unbind { scope: own.scope })?;
    sleep(Duration::from_millis(900)).map_err(|_| "a pause")?;
    // Its end would take the mode from the bar too: by here it has gone.
    t_putstr("clipboard-probe: own-modes GIVEN UP\n");
    Ok(())
}

pub fn test(mode: &str) -> Result<()> {
    match mode {
        "own" => {}
        "own-modes" => return modes(),
        "own-storm" => return storm(),
        "own-flap" => return flap(),
        "own-child" => return child(),
        "own-hold" => return hold(),
        _ => return Err("mode"),
    }
    expect(asked()?.1, EPERM, "registered without a tile")?;
    publish(b"from the terminal before")?;
    let ring = EventRing::connect().map_err(|_| "compositor")?;
    let terminal = focused(&ring)?;
    let (mut first, at_first) = tile(&ring)?;
    let (mut second, at_second) = tile(&ring)?;
    focus(&ring, at_first)?;
    let (mut own, errno) = asked()?;
    expect(errno, 0, "refused with a tile")?;
    refused(&mut own, "read before anybody pressed a key in its tile")?;
    modifier(&mut first)?;
    refused(&mut own, "the first half of a chord counted as a key")?;
    held(&ring, &mut own, terminal, at_first)?;
    focus(&ring, at_first)?;
    pressed(&mut first)?;
    own.replace(TEXT)?;
    reads(&mut own, "what it copied")?;
    expect(asked()?.1, EBUSY, "registered twice")?;
    let mut other = Command::new(PROBE)
        .arg("--clipboard")
        .arg("own-child")
        .spawn()
        .map_err(|_| "start a child")?;
    if !other.wait().map_err(|_| "wait for the child")?.success() {
        return Err("the child's try");
    }
    // The same process by its terminal, whose tile has not the focus.
    expect(
        read_errno()?.err().unwrap_or(0),
        EPERM,
        "its terminal read behind its tile",
    )?;
    focus(&ring, at_second)?;
    refused(&mut own, "its child's key counted for it")?;
    clicked(&ring, &mut second, at_second)?;
    reads(&mut own, "in its other tile")?;
    focus(&ring, at_first)?;
    reads(&mut own, "in the first again, by the click in the other")?;
    focus(&ring, terminal)?;
    refused(&mut own, "read while the terminal had the focus")?;
    match read_errno()? {
        Ok(text) if text == TEXT => {}
        _ => return Err("its terminal's read"),
    }
    focus(&ring, at_first)?;
    refused(&mut own, "back in its tile, and no key since")?;
    pressed(&mut first)?;
    reads(&mut own, "back in its tile, on the same registration")?;
    // What was begun before the focus went is over, though it has come back.
    let (transfer, generation) = own.staged(b"never")?;
    focus(&ring, terminal)?;
    focus(&ring, at_first)?;
    if own.commit(transfer, generation).is_ok() {
        return Err("a copy outlived the loss of the focus");
    }
    pressed(&mut first)?;
    reads(&mut own, "the copy before that one")?;
    // The place lasts as long as the registration: a connection that has ended its own and
    // stays open keeps nobody out, and goes.
    own.call(Request::Unbind { scope: own.scope })?;
    let mut earlier = own;
    let mut own = again()?;
    if earlier.call(Request::Hello).is_ok() {
        return Err("a connection without a registration stays");
    }
    drop(earlier);
    reads(&mut own, "registered again, by a key from before")?;
    t_putstr("clipboard-probe: own TILES\n");
    // One tile closes, the registration stays; with the other it ends, unasked.
    drop(first);
    focus(&ring, at_second)?;
    pressed(&mut second)?;
    reads(&mut own, "with one tile left")?;
    drop(second);
    let deadline = monotonic_ns() + PATIENCE_NS;
    let mut sequence = 1;
    while own
        .call(Request::Mode {
            scope: own.scope,
            sequence,
            mode: Mode::Normal,
            readonly: false,
            label: "own",
        })
        .is_ok()
    {
        if monotonic_ns() >= deadline {
            return Err("registered after its last tile");
        }
        sequence += 1;
        sleep(Duration::from_millis(20)).map_err(|_| "a pause")?;
    }
    expect(asked()?.1, EPERM, "registered again without a tile")
}
