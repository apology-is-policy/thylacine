//! Who pays for the guest memory of a GPU buffer (`warp-prove fund`), read off this program's own
//! memory account: the client whose voucher the line names, for as long as the buffer exists. One
//! voucher pays for buffer after buffer, and what it has not left gets nothing.
use super::{build_bo, mint_ctx, warp_connect, write_ctl, write_rc, PIPE_TEXTURE_2D, VIRGL_BIND_RENDER_TARGET,
            VIRGL_FORMAT_B8G8R8A8_UNORM};
use alloc::format;
use alloc::string::String;
use libthyla_rs::account::{AccountQuery, ACCOUNT_SELF, CLASS_ALLOC};
use libthyla_rs::{println, t_account_query, t_close, t_exits, t_voucher_close, t_voucher_create};

const EINVAL: i64 = -22;
const ENOMEM: i64 = -12;
const SIDE: u64 = 1024;
const BUFFER: u64 = SIDE * SIDE * 4;
/// Room for what the session's other programs and this one's heap do meanwhile.
const SLACK: u64 = 1 << 20;

fn fail(why: &str) -> ! {
    println!("WARP-FUND FAIL -- {why}");
    unsafe { t_exits(1) }
}

fn check(ok: bool, why: &str) {
    if !ok {
        fail(why);
    }
}

/// The bytes that the account's allocations hold and those set aside.
fn paid() -> (u64, u64) {
    let mut q = AccountQuery::default();
    check(t_account_query(&mut q) == 0, "account query");
    let c = &q.c[CLASS_ALLOC as usize];
    (c.used, c.reserved)
}

/// The account comes to pay for `held` bytes more than `before`, with `aside` set aside. A buffer
/// that was destroyed may be let go a moment after the answer, when the device had it.
fn settles(before: u64, held: u64, aside: u64, what: &str) {
    let end = libthyla_rs::time::monotonic_ns() + 5_000_000_000;
    loop {
        let (used, set) = paid();
        let more = used.saturating_sub(before);
        if more + SLACK >= held && more <= held + SLACK && set == aside {
            return;
        }
        if libthyla_rs::time::monotonic_ns() >= end {
            println!("warp-prove: {more} bytes more and {set} set aside, for {held} and {aside}");
            fail(what);
        }
        let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(1));
    }
}

fn voucher(root: i64, bytes: u64) -> u64 {
    let mut id = 0;
    let rc = t_voucher_create(ACCOUNT_SELF, 0, root as i32, bytes, &mut id);
    if rc != 0 {
        fail(&format!("a voucher of {bytes} bytes (rc {rc})"));
    }
    id
}

fn close(root: i64, id: u64) {
    check(t_voucher_close(ACCOUNT_SELF, 0, root as i32, id) == 0, "close of a voucher");
}

pub fn prove() -> i64 {
    let root = warp_connect("fund");
    let ctl = super::open_read_string(root, "ctl");
    if !ctl.starts_with("virgl 1") {
        println!("warp-prove: FUND SKIP -- no virgl on this device");
        return 2;
    }
    let ctx = mint_ctx(root, "fund");
    let line = |tail: &str| -> String {
        format!("create3d {PIPE_TEXTURE_2D} {VIRGL_FORMAT_B8G8R8A8_UNORM} {VIRGL_BIND_RENDER_TARGET} {SIDE} {SIDE} 1 1 0 0 0 {BUFFER}{tail}")
    };
    let word = |id: u64| format!(" fund={id:016x}");
    let make = |tail: &str| build_bo(root, ctx, &line(tail)).0;
    // A refused write is a count below zero, not an open that failed.
    let ring = |data: &str| match write_rc(root, &format!("ctx/{ctx}/ring/new"), data.as_bytes()) {
        Ok(n) if n == data.len() as i64 => Ok(()),
        Ok(rc) | Err(rc) => Err(rc),
    };

    // Without the word the buffer is the compositor's cost: the control for all that follows.
    let (before, aside) = paid();
    check(aside == 0, "nothing is set aside at the start");
    let theirs = make("").unwrap_or_else(|rc| fail(&format!("a buffer nobody pays for (rc {rc})")));
    settles(before, 0, 0, "a line without the word costs the client nothing");

    let id = voucher(root, 2 * BUFFER);
    settles(before, 0, 2 * BUFFER, "the voucher sets two buffers aside");
    let one = make(&word(id)).unwrap_or_else(|rc| fail(&format!("the first buffer (rc {rc})")));
    settles(before, BUFFER, BUFFER, "the first buffer is paid for, and the second still set aside");
    check(make(&word(id)).is_ok(), "the second buffer, from the same voucher");
    settles(before, 2 * BUFFER, 0, "both are paid for");
    check(make(&word(id)) == Err(ENOMEM), "a third: the voucher has nothing left");
    check(ring(&format!("4096 0{}", word(id))) == Err(ENOMEM), "nor a ring");
    settles(before, 2 * BUFFER, 0, "what was refused costs nothing");
    println!("warp-prove: FUND one voucher, two buffers, no third");

    let spare = voucher(root, 4096);
    check(make(" fund=12") == Err(EINVAL), "a word of another form");
    check(make(" fund=0123456789abcdef") == Err(EINVAL), "a number nobody drew");
    check(make(&format!("{0}{0}", word(spare))) == Err(EINVAL), "one line, one voucher");
    check(ring(&format!("4096 0 host3d{}", word(spare))) == Err(EINVAL), "a ring in the host's memory has nobody to pay");
    settles(before, 2 * BUFFER, 4096, "a wrong line takes nothing from the voucher");
    check(ring(&format!("4096 0{}", word(spare))).is_ok(), "control: a ring it pays for");
    settles(before, 2 * BUFFER, 0, "the ring took what was set aside");
    println!("warp-prove: FUND refusals and the ring");

    check(write_ctl(root, &format!("ctx/{ctx}/bo/{one}/ctl"), "destroy"), "destroy of a buffer");
    settles(before, BUFFER, 0, "its price comes back when it goes");
    close(root, id);
    settles(before, BUFFER, 0, "the other stands without its voucher");
    check(make(&word(id)) == Err(EINVAL), "a voucher that has ended names nothing");
    check(write_ctl(root, &format!("ctx/{ctx}/bo/{theirs}/ctl"), "destroy"), "destroy of the compositor's");
    settles(before, BUFFER, 0, "whose price was not the client's");
    close(root, spare);
    check(write_ctl(root, &format!("ctx/{ctx}/ctl"), "destroy"), "destroy of the context");
    settles(before, 0, 0, "a context's buffers go with it, and their price comes back");
    unsafe { t_close(root) };
    println!("WARP-FUND PASS (one voucher for buffer after buffer + refusals + ring + release)");
    0
}
