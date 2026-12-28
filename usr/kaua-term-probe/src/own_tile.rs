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
    io::Read,
    process::Command,
    t_putstr,
    time::{monotonic_ns, sleep, Duration},
    T_OREAD,
};
use tapestry::{EventRing, Surface};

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
fn tile(ring: &EventRing) -> Result<(Surface, u32)> {
    let mut surface = Surface::open_on(ring, 320, 200).map_err(|_| "a tile")?;
    surface.present(None).map_err(|_| "its first frame")?;
    let id = leaf(ring, &surface)?;
    Ok((surface, id))
}

/// Another process, which `parent` started and which has no tile: refused while its
/// parent has two.
fn child() -> Result<()> {
    expect(asked()?.1, EPERM, "a child came in by its parent's tile")
}

pub fn test(mode: &str) -> Result<()> {
    match mode {
        "own" => {}
        "own-child" => return child(),
        _ => return Err("mode"),
    }
    expect(asked()?.1, EPERM, "registered without a tile")?;
    publish(b"from the terminal before")?;
    let ring = EventRing::connect().map_err(|_| "compositor")?;
    let terminal = focused(&ring)?;
    let (first, at_first) = tile(&ring)?;
    let (second, at_second) = tile(&ring)?;
    focus(&ring, at_first)?;
    let (mut own, errno) = asked()?;
    expect(errno, 0, "refused with a tile")?;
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
    reads(&mut own, "in its other tile")?;
    focus(&ring, terminal)?;
    refused(&mut own, "read while the terminal had the focus")?;
    match read_errno()? {
        Ok(text) if text == TEXT => {}
        _ => return Err("its terminal's read"),
    }
    focus(&ring, at_first)?;
    reads(&mut own, "back in its tile, on the same registration")?;
    t_putstr("clipboard-probe: own TILES\n");
    // One tile closes, the registration stays; with the other it ends, unasked.
    drop(first);
    focus(&ring, at_second)?;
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
