// `capacity-probe vouchers`: memory set aside at an end of a connection (SHARED-MEMORY-
// ACCOUNTING.md section 13), as a program asks for it. joey runs it once the disk is the root:
// any file of that is a file of a 9P session over a /srv connection. What the kernel suite
// cannot reach is here: the records, the number of a payer's account, and an exec.
use crate::{
    fail, fail_num, fail_rc, ok, push_num, spawn_mode, EACCES, EBADF, EFAULT, EINVAL, ESTALE, PAGE,
    R, RW, SELF,
};
use libthyla_rs::account::{
    AccountOutcome, AccountQuery, AccountVoucherRec, ACCOUNT_SELF, ACCOUNT_VERSION, CLASS_ALLOC,
    CLASS_META, FUND_WEAVE, REASON_PERMISSION_DENIED, VOUCHER_CLOSE, VOUCHER_CREATE,
};
use libthyla_rs::{
    t_account, t_account_child, t_account_query, t_account_query_of, t_allocate_funded,
    t_burrow_detach, t_burrow_protect, t_burrow_reserve, t_close, t_execve, t_open, t_pipe,
    t_voucher_close, t_voucher_create, t_wait_pid_for, T_OREAD, T_WALK_OPEN_FROM_ROOT,
};

const RECORD: u64 = core::mem::size_of::<AccountVoucherRec>() as u64;

// What the account has set aside, in bytes.
fn set_aside(handle: i32, incarnation: u64) -> Option<u64> {
    let mut q = AccountQuery::default();
    if t_account_query_of(handle, incarnation, &mut q) != 0 {
        return None;
    }
    Some(q.c[CLASS_ALLOC as usize].reserved)
}

fn record() -> AccountVoucherRec {
    let mut r = AccountVoucherRec::default();
    r.h.version = ACCOUNT_VERSION;
    r.h.size = RECORD as u32;
    r
}

pub fn legs() -> i64 {
    let file = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/".as_ptr(), 1, T_OREAD) };
    if file < 0 {
        return fail_rc("voucher-root", file, 0);
    }
    let conn = file as i32;
    let Some(before) = set_aside(ACCOUNT_SELF, 0) else {
        return fail("voucher-query");
    };
    let mut made = 0u64;
    let payer = t_account_child(ACCOUNT_SELF, 0, &mut made);
    if payer < 0 {
        return fail_rc("voucher-payer", payer, 0);
    }
    let payer = payer as i32;

    // Three pages of bytes are a block of four, set aside on the payer and on every account
    // above it.
    let mut id = 0u64;
    let rc = t_voucher_create(payer, made, conn, 3 * PAGE, &mut id);
    if rc != 0 || id == 0 {
        return fail_rc("voucher-create", rc, 0);
    }
    if set_aside(payer, made) != Some(4 * PAGE) {
        return fail_num(
            "voucher-payer-sets-aside",
            set_aside(payer, made).unwrap_or(0),
            4 * PAGE,
        );
    }
    if set_aside(ACCOUNT_SELF, 0) != Some(before + 4 * PAGE) {
        return fail("voucher-its-parent-too");
    }
    let rc = t_voucher_close(ACCOUNT_SELF, 0, conn, id);
    if rc != -ESTALE {
        return fail_rc("voucher-close-another-account", rc, ESTALE);
    }
    let mut r = record();
    (r.conn, r.id, r.bytes) = (conn, id, PAGE);
    let rc = unsafe {
        t_account(
            payer as i64,
            VOUCHER_CLOSE as u64,
            &mut r as *mut AccountVoucherRec as *mut u8,
            RECORD,
        )
    };
    if rc != -EINVAL {
        return fail_rc("voucher-close-names-no-bytes", rc, EINVAL);
    }
    let rc = t_voucher_close(payer, made, conn, id);
    if rc != 0 || set_aside(payer, made) != Some(0) || set_aside(ACCOUNT_SELF, 0) != Some(before) {
        return fail_rc("voucher-close", rc, 0);
    }
    if t_voucher_close(payer, made, conn, id) != -ESTALE {
        return fail("voucher-close-once");
    }
    ok("voucher-create-close");

    // What is no connection.
    let (rd, wr) = unsafe { t_pipe() };
    if rd < 0 {
        return fail_rc("voucher-pipe", rd, 0);
    }
    for (leg, fd) in [("voucher-on-a-pipe", rd as i32), ("voucher-on-nothing", -1)] {
        let rc = t_voucher_create(ACCOUNT_SELF, 0, fd, PAGE, &mut id);
        if rc != -EBADF {
            return fail_rc(leg, rc, EBADF);
        }
    }
    let _ = unsafe { (t_close(rd), t_close(wr)) };

    // The number cannot be written, so there is no voucher: nobody could close it.
    let ro = unsafe { t_burrow_reserve(PAGE, RW, 0) };
    if ro <= 0 {
        return fail("voucher-ro-reserve");
    }
    let mut r = record();
    (r.conn, r.cls, r.bytes) = (conn, CLASS_ALLOC, PAGE);
    unsafe { core::ptr::write(ro as u64 as *mut AccountVoucherRec, r) };
    if unsafe { t_burrow_protect(ro as u64, PAGE, R, 0) } != 0 {
        return fail("voucher-ro-protect");
    }
    let rc = unsafe { t_account(SELF, VOUCHER_CREATE as u64, ro as u64 as *mut u8, RECORD) };
    if rc != -EFAULT || set_aside(ACCOUNT_SELF, 0) != Some(before) {
        return fail_rc("voucher-ro-record", rc, EFAULT);
    }
    if unsafe { t_burrow_detach(ro as u64, PAGE) } != 0 {
        return fail("voucher-ro-detach");
    }
    ok("voucher-refusals");

    // This program may not make memory for hardware, and the refusal says so in its record.
    let mut out = AccountOutcome::default();
    let rc = t_allocate_funded(conn, FUND_WEAVE, 7, PAGE, 1, &mut out);
    if rc != -EACCES || out.reason != REASON_PERMISSION_DENIED || out.request_id != 7 {
        return fail_rc("voucher-fund-reason", rc, EACCES);
    }
    ok("voucher-fund-reason");

    // An exec ends the vouchers of the image it replaces. The status names what was wrong.
    let pid = spawn_mode(b"voucher-exec");
    if pid <= 0 {
        return fail_rc("voucher-exec-spawn", pid, 0);
    }
    let mut status = -1i32;
    let reaped = unsafe { t_wait_pid_for(pid as i32, 0, &mut status) };
    if reaped != pid || status != 0 {
        return fail_num("voucher-exec-ends", status as u32 as u64, 0);
    }
    ok("voucher-exec-ends");
    let _ = unsafe { (t_close(payer as i64), t_close(file)) };
    0
}

// `capacity-probe voucher-exec`: one voucher, then an exec told what was set aside before it.
pub fn exec_mode() -> i64 {
    let file = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/".as_ptr(), 1, T_OREAD) };
    let Some(before) = set_aside(ACCOUNT_SELF, 0) else {
        return 20;
    };
    let mut id = 0u64;
    if file < 0 || t_voucher_create(ACCOUNT_SELF, 0, file as i32, PAGE, &mut id) != 0 {
        return 21;
    }
    if set_aside(ACCOUNT_SELF, 0) != Some(before + PAGE) {
        return 22;
    }
    let mut argv = alloc::vec::Vec::new();
    argv.extend_from_slice(b"capacity-probe\0voucher-after-exec\0");
    push_num(&mut argv, before);
    let _ = unsafe { t_execve(b"/bin/capacity-probe", &argv, 3) };
    23
}

// `capacity-probe voucher-after-exec <bytes set aside before>`.
pub fn after_exec_mode(before: u64) -> i64 {
    let mut q = AccountQuery::default();
    if t_account_query(&mut q) != 0 || q.c[CLASS_META as usize].used == 0 {
        return 24;
    }
    if q.c[CLASS_ALLOC as usize].reserved != before {
        return 25;
    }
    0
}
