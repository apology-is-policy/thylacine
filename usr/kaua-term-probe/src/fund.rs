//! Who pays for a surface's pixels, read off this program's own memory account
//! (TAPESTRY.md 18.3a): the program that asked, for as long as they exist, and not
//! the compositor; and a ctl line whose voucher does not pay gets nothing.
use crate::storage::{check, open, write, Result};
use alloc::format;
use alloc::string::String;
use libhalcyon::fund::{funded_bytes, table_bytes, weave_bytes, Keep};
use libthyla_rs::account::{AccountQuery, ACCOUNT_SELF, CLASS_ALLOC};
use libthyla_rs::fs::File;
use libthyla_rs::io::Read;
use libthyla_rs::{t_account_query, t_voucher_close, t_voucher_create, t_write, T_ORDWR};
use tapestry::{send_funded, EventRing, Surface, TapError};

pub const EAGAIN: i64 = -11;
pub const ENOMEM: i64 = -12;
const EEXIST: i64 = -17;
const EINVAL: i64 = -22;
const ENOSPC: i64 = -28;
/// The vouchers that one program may have on a connection.
const EACH: usize = 8;
/// Room for what the session's other programs and this one's heap do meanwhile.
const SLACK: u64 = 1 << 20;

/// The bytes that the account's allocations hold and those set aside.
fn paid() -> Result<(u64, u64)> {
    let mut q = AccountQuery::default();
    check(t_account_query(&mut q) == 0, "account query")?;
    let c = &q.c[CLASS_ALLOC as usize];
    Ok((c.used, c.reserved))
}

pub struct Meter {
    without: u64,
}
impl Meter {
    /// Call with none of the pixels to be measured there.
    pub fn start() -> Result<Meter> {
        Ok(Meter { without: paid()?.0 })
    }
    /// Call with the pixels of a `w` by `h` weave there, which go next.
    pub fn beside(w: u32, h: u32) -> Result<Meter> {
        Ok(Meter { without: paid()?.0.saturating_sub(weave_bytes(w, h)) })
    }
    /// The account pays for a `w` by `h` weave, its last block rounded up, and has nothing
    /// set aside any more.
    pub fn holds(&self, w: u32, h: u32) -> Result {
        let (used, aside) = paid()?;
        let more = used.saturating_sub(self.without);
        let weave = weave_bytes(w, h);
        if more < weave || more > weave * 2 + SLACK || aside != 0 {
            libthyla_rs::println!("fund: {more} bytes more for a weave of {weave}, {aside} set aside");
            return Err("the asker pays for its pixels");
        }
        Ok(())
    }
    /// The pixels have gone and their price has come back. The compositor may let go a moment
    /// after its answer, when the device had them.
    pub fn is_clear(&self) -> Result {
        let end = libthyla_rs::time::monotonic_ns() + 5_000_000_000;
        loop {
            let (used, aside) = paid()?;
            if used <= self.without + SLACK && aside == 0 {
                return Ok(());
            }
            if libthyla_rs::time::monotonic_ns() >= end {
                libthyla_rs::println!("fund: {used} bytes against {} before, {aside} set aside", self.without);
                return Err("the price of pixels that have gone comes back");
            }
            let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(1));
        }
    }
}

/// The ctl of a surface that has no pixels yet.
fn minted(r: &EventRing) -> Result<File> {
    let mut ctl = open(r, "surface/new", T_ORDWR as u32)?;
    ctl.read_to_string(&mut String::new()).map_err(|_| "id")?;
    Ok(ctl)
}

fn say(ctl: &File, line: &str) -> i64 {
    unsafe { t_write(ctl.as_raw_fd() as i64, line.as_ptr(), line.len()) }
}

/// A line that has the pixels of a `w` by `h` weave allocated, paid for.
pub fn pay(ctl: &File, w: u32, h: u32, line: &str) -> i64 {
    send_funded(ctl.as_raw_fd() as i64, w, h, &mut String::from(line))
}

fn set_aside(ctl: &File, bytes: u64) -> core::result::Result<u64, i64> {
    let mut id = 0;
    match t_voucher_create(ACCOUNT_SELF, 0, ctl.as_raw_fd(), bytes, &mut id) {
        0 => Ok(id),
        rc => Err(rc),
    }
}

fn close(ctl: &File, id: u64) -> Result {
    check(t_voucher_close(ACCOUNT_SELF, 0, ctl.as_raw_fd(), id) == 0, "close of a voucher")
}

/// Two reveals of a `w` by `h` surface that get no pixels. The line that names nobody is wrong, and
/// the offer stands. With a voucher of one page the offer has ended, as after any resume that got none.
pub fn short_resume(ctl: &File, w: u32, h: u32, token: u64) -> Result {
    let line = format!("storage resume {token}");
    check(say(ctl, &line) == EINVAL, "a resume that names nobody")?;
    let id = set_aside(ctl, 4096).map_err(|_| "a voucher of one page")?;
    let rc = say(ctl, &format!("{line} fund={id:016x}"));
    check(rc == ENOMEM, "a resume for more than was set aside")?;
    close(ctl, id)?;
    check(pay(ctl, w, h, &line) == EAGAIN, "an offer that has ended")
}

/// Does `f` while this program holds every voucher it may, so that its account refuses each more.
pub fn with_none_to_be_had(r: &EventRing, f: impl FnOnce() -> Result) -> Result {
    let ctl = minted(r)?;
    let mut ids = [0; EACH];
    for id in &mut ids {
        *id = set_aside(&ctl, 4096).map_err(|_| "a program's eight vouchers")?;
    }
    check(set_aside(&ctl, 4096) == Err(ENOSPC), "control: a ninth")?;
    let done = f();
    for id in ids {
        close(&ctl, id)?;
    }
    write(&ctl, "destroy")?;
    done
}

/// `send_funded`, by which libtapestry sends each line that has pixels allocated: nothing goes out
/// for a reservation that was refused, whatever there was none of.
pub fn sent_or_not(r: &EventRing) -> Result {
    let ctl = minted(r)?;
    let send = |w, h| pay(&ctl, w, h, "create 640 400");
    // The compositor would take this line, and takes one `create` for each surface. So the
    // next that is sent tells whether this one was.
    check(send(65535, 65535) == ENOMEM, "a reservation past the page budget")?;

    let meter = Meter::start()?;
    with_none_to_be_had(r, || check(send(640, 400) == ENOMEM, "no voucher to be had, and so no room"))?;
    check(send(640, 400) > 0, "the first line to be sent")?;
    check(send(640, 400) == EEXIST, "control: one create for each surface")?;
    check(weave_bytes(640, 400) > 2 * SLACK, "control: pixels that the account shows")?;
    meter.holds(640, 400)?;
    write(&ctl, "destroy")?;
    meter.is_clear()?;
    libthyla_rs::println!("FUND sent or not PASS");
    Ok(())
}

/// What a client reckons its pixels to take is what the kernel sets aside for them; and pixels that
/// would leave less than a client keeps for itself are refused, with nothing sent.
pub fn reckoned(r: &EventRing) -> Result {
    let ctl = minted(r)?;
    for (w, h) in [(1, 1), (320, 200), (634, 701), (1272, 701), (1272, 733)] {
        let before = paid()?.1;
        let id = set_aside(&ctl, weave_bytes(w, h)).map_err(|_| "a voucher for a tile")?;
        let aside = paid()?.1.saturating_sub(before);
        close(&ctl, id)?;
        if aside != funded_bytes(w, h) {
            libthyla_rs::println!("fund: {aside} bytes set aside for {w}x{h}, not {}", funded_bytes(w, h));
            return Err("what a weave takes");
        }
    }
    write(&ctl, "destroy")?;

    let open = || Surface::open_on(r, 320, 200).map(drop);
    r.keep_free(Keep { own: 1, card: 0 });
    check(r.has_room(320, 200) && open().is_ok(), "control: there is room")?;
    r.keep_free(Keep { own: u64::MAX, card: 0 });
    check(!r.has_room(320, 200) && matches!(open(), Err(TapError::NoRoom)), "all the room is kept")?;
    on_the_edge(r)?;
    r.keep_free(Keep::NONE);
    check(open().is_ok(), "none is kept")?;
    libthyla_rs::println!("FUND reckoned PASS");
    Ok(())
}

/// So much is kept that a surface has an eighth of a MiB more than it needs, then as much less, which
/// is less than its last block is rounded up by. What other programs take meanwhile moves the edge,
/// and is seen by reading the room on both sides of the question.
fn on_the_edge(r: &EventRing) -> Result {
    const OFF: u64 = 128 << 10;
    let (w, h) = (320, 200);
    let takes = funded_bytes(w, h);
    check(takes - weave_bytes(w, h) > OFF, "control: the last block is rounded up")?;
    for (fits, what) in [(true, "room for it and what it leaves"), (false, "too little by less than a block")] {
        let mut steady = false;
        for _ in 0..16 {
            let room = r.figures().room;
            check(room > 2 * takes, "control: room to keep")?;
            let need = if fits { room - OFF } else { room + OFF };
            // A window leaves a card's pixels, with its own mapped.
            r.keep_free(Keep { own: 0, card: need - takes - table_bytes(w, h) });
            let says = r.has_room(w, h);
            if r.figures().room.abs_diff(room) < OFF / 2 {
                check(says == fits, what)?;
                steady = true;
                break;
            }
        }
        check(steady, "the room does not hold still")?;
    }
    Ok(())
}

/// Lines by hand, on a surface that never comes to be.
pub fn refusals(r: &EventRing) -> Result {
    let ctl = minted(r)?;
    let send = |line: &str| say(&ctl, line);
    let meter = Meter::start()?;

    check(send("create 640 400 fund=12") == EINVAL, "a word of another form")?;
    check(send("create 640 400 fund=0123456789abcdef") == EINVAL, "a number nobody drew")?;

    let small = set_aside(&ctl, weave_bytes(320, 200)).map_err(|_| "a small voucher")?;
    let short = send(&format!("create 640 400 fund={small:016x}"));
    check(short == ENOMEM, "pixels for more than was set aside")?;
    let twice = send(&format!("create 320 200 fund={small:016x} fund={small:016x}"));
    check(twice == EINVAL, "one line, one voucher")?;
    check(send("create 320 200") == EINVAL, "a line that names nobody")?;
    check(send(&format!("create 320 200 fund={small:016x}")) > 0, "control: for as much they are there")?;
    close(&ctl, small)?;
    meter.holds(320, 200)?;
    check(send("storage 1") > 0, "storage")?;
    check(send(&format!("storage suspend 1 fund={small:016x}")) == EINVAL, "a line that allocates nothing")?;

    write(&ctl, "destroy")?;
    drop(ctl);
    meter.is_clear()?;
    libthyla_rs::println!("FUND refusals PASS");
    Ok(())
}
