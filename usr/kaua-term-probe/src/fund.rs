//! Who pays for a surface's pixels, read off this program's own memory account
//! (TAPESTRY.md 18.3a): the program that asked, for as long as they exist, and not
//! the compositor; and a ctl line whose voucher does not pay gets nothing.
use crate::storage::{check, open, write, Result};
use alloc::format;
use libhalcyon::fund::weave_bytes;
use libthyla_rs::account::{AccountQuery, ACCOUNT_SELF, CLASS_ALLOC};
use libthyla_rs::io::Read;
use libthyla_rs::{t_account_query, t_voucher_close, t_voucher_create, t_write, T_ORDWR};
use tapestry::EventRing;

const EINVAL: i64 = -22;
const ENOMEM: i64 = -12;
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

/// Lines by hand, on a surface that never comes to be.
pub fn refusals(r: &EventRing) -> Result {
    let mut ctl = open(r, "surface/new", T_ORDWR as u32)?;
    let mut id = alloc::string::String::new();
    ctl.read_to_string(&mut id).map_err(|_| "id")?;
    let fd = ctl.as_raw_fd() as i64;
    let send = |line: &str| unsafe { t_write(fd, line.as_ptr(), line.len()) };
    let meter = Meter::start()?;

    check(send("create 640 400 fund=12") == EINVAL, "a word of another form")?;
    check(send("create 640 400 fund=0123456789abcdef") == EINVAL, "a number nobody drew")?;

    let mut small = 0u64;
    check(t_voucher_create(ACCOUNT_SELF, 0, fd as i32, weave_bytes(320, 200), &mut small) == 0, "a small voucher")?;
    let short = send(&format!("create 640 400 fund={small:016x}"));
    check(short == ENOMEM, "pixels for more than was set aside")?;
    let twice = send(&format!("create 320 200 fund={small:016x} fund={small:016x}"));
    check(twice == EINVAL, "one line, one voucher")?;
    check(send(&format!("create 320 200 fund={small:016x}")) > 0, "control: for as much they are there")?;
    check(t_voucher_close(ACCOUNT_SELF, 0, fd as i32, small) == 0, "close")?;
    meter.holds(320, 200)?;
    check(send("storage 1") > 0, "storage")?;
    check(send(&format!("storage suspend 1 fund={small:016x}")) == EINVAL, "a line that allocates nothing")?;

    write(&ctl, "destroy")?;
    drop(ctl);
    meter.is_clear()?;
    libthyla_rs::println!("FUND refusals PASS");
    Ok(())
}
