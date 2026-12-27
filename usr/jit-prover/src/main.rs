// /jit-prover (CL-7k-2) -- the end-to-end I-42 prover (docs/JIT-ON-WX-DESIGN.md;
// LLVM-DESIGN.md section 8). Spawned by joey after the corvus bringup has granted
// "michael" eligibility for the `jit` clearance level.
//
// The kernel unit tests prove the mechanism: two aliases, W^X-clean at the real
// PTEs, over one physical region. What they structurally cannot prove is the
// thing the whole invariant exists for -- that a CPU at EL0 actually FETCHES AND
// EXECUTES bytes this process just wrote. That needs a real EL0 Proc, so it
// happens here.
//
// The proof is deliberately ONE process across a capability boundary:
//
//   1. connect /srv/corvus + AUTH as michael -> a session token.
//   2. WITHOUT the capability: SYS_JIT_CREATE must be REFUSED. (Same binary,
//      same everything -- so when step 5 succeeds, the capability is the only
//      thing that changed. Two different processes would leave "maybe it was
//      something else about that process" open.)
//   3. CLEARANCE_LIST -> assert `jit` eligibility.
//   4. CLEARANCE_ACTIVATE(jit) -> corvus registers the kernel grant against OUR
//      stripes; redeem it via the cap device -> we now hold CAP_JIT.
//   5. create a code region, emit a real AArch64 function through the WRITER
//      alias, publish it with SYS_ICACHE_SYNC, and CALL it through the EXEC
//      alias. A wrong answer, a fault, or a hang here means the dual map, the
//      RX PTE, or the cache maintenance is broken.
//   6. destroy the region; assert a second destroy fails cleanly.
//   7. SEAL a thunk (B-2b): the kernel copies it in and maps it execute-only.
//      Call it; then hand its address to write(2) and assert EFAULT -- the
//      kernel's copy is an unprivileged load, so it cannot read the bytes on
//      our behalf -- against a control write of the same bytes from a readable
//      buffer; read(2) INTO it is -EFAULT against a control read; a sealed
//      create whose source is the sealed alias is -EFAULT (no laundering).
//      Destroy it by its own VA; a second destroy fails. (Step 2 also asserts
//      the sealed create is refused without the capability.)
//
// `jit-prover child` proves the way of a process that cannot ask (CORVUS-DESIGN.md 5.7): it starts
// itself without a root, has the clearance made out to that child by its pid, and the child, which
// reaches no service, takes it and runs what it wrote. Before that the child is refused, and
// corvus refuses this process's own pid and init's.
//
// Step 5 is the load-bearing one. It is also the only place in the tree where
// the icache sync is genuinely load-bearing rather than merely correct: skip it
// and the CPU may fetch the pre-write contents of those physical pages, which
// for a fresh region is zero -- UDF #0 -- and would fault rather than return.

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use alloc::vec::Vec;
use libthyla_rs::io::{Read, Write};
use libthyla_rs::process::{Command, Stdio};
use libthyla_rs::cap::{self, Caps};
use libthyla_rs::jit::{a64, CodeRegion, JitError, SealedRegion};
use libthyla_rs::{
    t_close, t_open, t_pipe, t_putstr, t_read, t_write, T_CAP_JIT, T_OREAD, T_ORDWR,
    T_WALK_OPEN_FROM_ROOT,
};

// Shared test passphrase for "michael" -- MUST match joey's pass_michael.
const PASS_MICHAEL: &[u8] = b"correct-horse-battery-staple-v1";

const VERB_AUTH: u8 = 1;
const VERB_CLEARANCE_LIST: u8 = 14;
const VERB_CLEARANCE_ACTIVATE: u8 = 15;
// #139: the SELF form -- corvus authorizes the connection's kernel-stamped
// principal, no bearer token. Reached by `jit-prover self`.
const VERB_CLEARANCE_ACTIVATE_SELF: u8 = 18;
const VERB_CLEARANCE_ACTIVATE_CHILD: u8 = 22;
const CORVUS_PROTOCOL_VERSION: u8 = 1;
const TOKEN_LEN: usize = 33;
const LEVEL_JIT: &[u8] = b"jit";

// Render `v` as decimal into `buf` and return it as a &str. t_putstr is the
// ONLY console path available: joey spawns this prover with t_spawn (no fds),
// so fd 1 is not open and t_write(1, ..) writes nowhere.
fn dec(v: i64, buf: &mut [u8; 24]) -> &str {
    let neg = v < 0;
    let mut m = if neg { (-(v as i128)) as u128 } else { v as u128 };
    let mut tmp = [0u8; 24];
    let mut n = 0usize;
    if m == 0 {
        tmp[n] = b'0';
        n += 1;
    }
    while m > 0 {
        tmp[n] = b'0' + (m % 10) as u8;
        n += 1;
        m /= 10;
    }
    let mut o = 0usize;
    if neg {
        buf[o] = b'-';
        o += 1;
    }
    while n > 0 {
        n -= 1;
        buf[o] = tmp[n];
        o += 1;
    }
    // Digits + an optional '-' only: valid ASCII by construction.
    unsafe { core::str::from_utf8_unchecked(&buf[..o]) }
}

fn fail(msg: &str) -> ! {
    t_putstr(msg);
    unsafe { libthyla_rs::t_exits(1) }
}

unsafe fn write_all(fd: i64, buf: &[u8]) -> bool {
    let mut off = 0usize;
    while off < buf.len() {
        let w = t_write(fd, buf.as_ptr().add(off), buf.len() - off);
        if w <= 0 {
            return false;
        }
        off += w as usize;
    }
    true
}

unsafe fn read_exact(fd: i64, buf: &mut [u8]) -> bool {
    let mut off = 0usize;
    while off < buf.len() {
        let r = t_read(fd, buf.as_mut_ptr().add(off), buf.len() - off);
        if r <= 0 {
            return false;
        }
        off += r as usize;
    }
    true
}

unsafe fn exchange(fd: i64, verb: u8, payload: &[u8]) -> Option<(u8, Vec<u8>)> {
    let hdr = [
        verb,
        CORVUS_PROTOCOL_VERSION,
        (payload.len() & 0xff) as u8,
        ((payload.len() >> 8) & 0xff) as u8,
    ];
    if !write_all(fd, &hdr) {
        return None;
    }
    if !payload.is_empty() && !write_all(fd, payload) {
        return None;
    }
    let mut rh = [0u8; 3];
    if !read_exact(fd, &mut rh) {
        return None;
    }
    let rlen = (rh[1] as usize) | ((rh[2] as usize) << 8);
    let mut resp = Vec::new();
    resp.resize(rlen, 0);
    if rlen > 0 && !read_exact(fd, &mut resp) {
        return None;
    }
    Some((rh[0], resp))
}

// CLEARANCE_LIST reply: count u8, then per level {name_len u8, name,
// auth_required u8, time_bound u64 LE, caps_tlv_len u16 LE, caps_tlv}.
fn list_has_level(list: &[u8], want: &[u8]) -> bool {
    if list.is_empty() {
        return false;
    }
    let count = list[0] as usize;
    let mut off = 1usize;
    for _ in 0..count {
        if off >= list.len() {
            return false;
        }
        let nl = list[off] as usize;
        off += 1;
        if off + nl > list.len() {
            return false;
        }
        let name = &list[off..off + nl];
        off += nl;
        if off + 1 + 8 + 2 > list.len() {
            return false;
        }
        off += 1 + 8;
        let tlv_len = (list[off] as usize) | ((list[off + 1] as usize) << 8);
        off += 2;
        if off + tlv_len > list.len() {
            return false;
        }
        off += tlv_len;
        if name == want {
            return true;
        }
    }
    false
}

// The function we JIT: `fn(a: u64, b: u64) -> u64 { a + b + 7 }`.
//
// Chosen so a wrong answer cannot be produced by accident. `add x0, x0, x1`
// alone would return the right value if the region held a leftover `add`; the
// `+ 7` means the result depends on an instruction that must be OURS. And using
// both arguments means an entry landing one instruction late (a mis-computed
// exec offset) yields a visibly wrong number rather than a plausible one.
fn emit_add7(region: &mut CodeRegion) -> bool {
    // bti c              -- landing pad: this is reached via a function pointer,
    //                       and on BTI-enforcing silicon an indirect call to a
    //                       non-landing-pad instruction traps. A NOP elsewhere.
    // add  x0, x0, x1
    // mov  x2, #7
    // add  x0, x0, x2
    // ret
    let prog = [
        a64::BTI_C,
        a64::add(0, 0, 1),
        a64::movz(2, 7),
        a64::add(0, 0, 2),
        a64::RET,
    ];
    for (i, insn) in prog.iter().enumerate() {
        if !region.write_insn(i * 4, *insn) {
            return false;
        }
    }
    true
}

// The payload every activation ends with: the level, no restriction, the level's own time.
fn activation(pid: Option<u32>) -> Vec<u8> {
    let mut p: Vec<u8> = Vec::new();
    if let Some(pid) = pid {
        p.extend_from_slice(&pid.to_le_bytes());
    }
    p.push(LEVEL_JIT.len() as u8);
    p.extend_from_slice(LEVEL_JIT);
    p.extend_from_slice(&[0u8; 16]);
    p
}

// The child: no root, so nothing it could name. Its status is all it says; 0 = it was refused
// before the grant, took it, and ran what it had written.
fn take_and_run() -> i64 {
    let mut said = [0u8; 1];
    if !matches!(CodeRegion::new(4096), Err(JitError::NotPermitted)) {
        return 10;
    }
    if unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/srv/corvus".as_ptr(), 11, T_OREAD) } >= 0 {
        return 11;
    }
    if !unsafe { write_all(1, b"r") } {
        return 12;
    }
    if !unsafe { read_exact(0, &mut said) } {
        return 13;
    }
    if cap::use_grant(Caps::from_bits(T_CAP_JIT)).is_err() {
        return 14;
    }
    let Ok(mut region) = CodeRegion::new(4096) else { return 15 };
    if !emit_add7(&mut region) || !region.publish() {
        return 16;
    }
    let f: extern "C" fn(u64, u64) -> u64 = unsafe { region.entry(0) };
    if f(35, 100) == 142 { 0 } else { 17 }
}

fn give_to_child(conn: i64) -> ! {
    let Ok(mut child) = Command::new("/bin/jit-prover")
        .arg("taker")
        .no_root()
        .caps(0)
        .env_clear()
        .stdin(Stdio::Piped)
        .stdout(Stdio::Piped)
        .stderr(Stdio::Piped)
        .spawn()
    else {
        fail("jit-prover: FAIL start a child without a root\n")
    };
    let pid = child.pid() as u32;
    let mut ready = [0u8; 1];
    let up = child.stdout.as_mut().map(|o| matches!(o.read(&mut ready), Ok(1)));
    if up != Some(true) {
        fail("jit-prover: FAIL the child was not refused, or did not come up\n");
    }
    // Who is not a child of this process is not found, itself included.
    for other in [unsafe { libthyla_rs::t_getpid() } as u32, 1] {
        match unsafe { exchange(conn, VERB_CLEARANCE_ACTIVATE_CHILD, &activation(Some(other))) } {
            Some((3, _)) => {}
            _ => fail("jit-prover: FAIL a pid that is no child was not refused as one\n"),
        }
    }
    match unsafe { exchange(conn, VERB_CLEARANCE_ACTIVATE_CHILD, &activation(Some(pid))) } {
        Some((0, r)) if r.len() == 12 && r[4..12] == T_CAP_JIT.to_le_bytes() => {}
        Some((st, _)) => {
            t_putstr("jit-prover: FAIL CLEARANCE_ACTIVATE_CHILD status=");
            t_putstr(dec(st as i64, &mut [0u8; 24]));
            t_putstr("\n");
            unsafe { libthyla_rs::t_exits(1) }
        }
        None => fail("jit-prover: FAIL CLEARANCE_ACTIVATE_CHILD transport\n"),
    }
    if cap::use_grant(Caps::from_bits(T_CAP_JIT)).is_ok() {
        fail("jit-prover: FAIL the parent took what was made out to its child\n");
    }
    let told = child.stdin.as_mut().map(|i| matches!(i.write(b"g"), Ok(1)));
    if told != Some(true) {
        fail("jit-prover: FAIL tell the child\n");
    }
    match child.wait() {
        Ok(st) if st.success() => {
            t_putstr("jit-prover: PASS (CHILD) a process that can name nothing took CAP_JIT and ran its code\n");
            unsafe { libthyla_rs::t_exits(0) }
        }
        Ok(st) => {
            t_putstr("jit-prover: FAIL the child ended with ");
            t_putstr(dec(st.raw() as i64, &mut [0u8; 24]));
            t_putstr("\n");
            unsafe { libthyla_rs::t_exits(1) }
        }
        Err(_) => fail("jit-prover: FAIL wait for the child\n"),
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    let mode = libthyla_rs::env::args().nth(1);
    if mode == Some(b"taker") {
        return take_and_run();
    }
    t_putstr("jit-prover: starting (CL-7k I-42 E2E)\n");

    // --- Step 2 (before any capability): creation must be REFUSED. -----------
    // Runs FIRST, on purpose. If it ran after the redeem it would prove nothing;
    // running it here, in the same process that succeeds later, makes CAP_JIT
    // the only variable between the two outcomes.
    match CodeRegion::new(4096) {
        Err(JitError::NotPermitted) => {
            t_putstr("jit-prover: ungated create REFUSED (no CAP_JIT) -- correct\n");
        }
        Err(e) => {
            // Any other error means the gate did not fire; the create failed for
            // an unrelated reason and the denial is unproven.
            t_putstr("jit-prover: FAIL ungated create failed for the WRONG reason: ");
            t_putstr(match e {
                JitError::BadLength => "BadLength\n",
                JitError::OutOfMemory => "OutOfMemory\n",
                _ => "Other\n",
            });
            unsafe { libthyla_rs::t_exits(1) }
        }
        Ok(_) => fail("jit-prover: FAIL ungated create SUCCEEDED -- CAP_JIT gate is open\n"),
    }
    match SealedRegion::new(&[a64::BTI_C, a64::RET]) {
        Err(JitError::NotPermitted) => {
            t_putstr("jit-prover: ungated sealed create REFUSED (no CAP_JIT) -- correct\n");
        }
        Err(_) => fail("jit-prover: FAIL ungated sealed create failed for the WRONG reason\n"),
        Ok(_) => fail("jit-prover: FAIL ungated sealed create SUCCEEDED -- CAP_JIT gate is open\n"),
    }

    // --- Steps 1/3/4: acquire CAP_JIT through the real clearance path. -------
    let mut conn: i64 = -1;
    for _ in 0..64 {
        let root =
            unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/srv/corvus".as_ptr(), 11, T_OREAD) };
        if root >= 0 {
            let ctl = unsafe { t_open(root, b"ctl".as_ptr(), 3, T_ORDWR) };
            let _ = unsafe { t_close(root) };
            if ctl >= 0 {
                conn = ctl;
                break;
            }
        }
    }
    if conn < 0 {
        fail("jit-prover: FAIL connect /srv/corvus\n");
    }

    // `jit-prover self` takes the #139 SELF form; bare `jit-prover` takes the
    // bearer form. The mode is an ARGUMENT rather than a probe-and-fall-back
    // because this is a PROVER: each invocation must assert one specific path
    // works, and a prover that silently accepts either would still pass with the
    // path under test removed.
    //
    // The two are not interchangeable, and which one applies is decided by how
    // the process was spawned, not by what it wants:
    //   - bare: at boot, joey spawns this with a plain t_spawn, so it runs as
    //     PRINCIPAL_SYSTEM -- not a corvus user, with no eligibility of its own.
    //     It must AUTH as michael to borrow an identity. SELF would correctly
    //     refuse it.
    //   - self: post-login from a user shell, running as michael by the kernel's
    //     own stamp (login spawns with SPAWN_IDENTITY_SET). It cannot AUTH at
    //     all -- login's session is bound and handle_auth refuses -- so the
    //     bearer form is unreachable, which is exactly the #139 defect.
    let want_self = mode == Some(b"self");
    if mode == Some(b"child") {
        give_to_child(conn);
    }

    let granted;
    if want_self {
        // No AUTH, no token, no CLEARANCE_LIST (which is itself token-gated).
        // The whole request is "activate jit"; corvus supplies the identity from
        // the kernel's stamp on this connection.
        let (st, ar) = match unsafe { exchange(conn, VERB_CLEARANCE_ACTIVATE_SELF, &activation(None)) } {
            Some(x) => x,
            None => fail("jit-prover: FAIL CLEARANCE_ACTIVATE_SELF transport\n"),
        };
        if st != 0 || ar.len() != 12 {
            // The status byte is printed, not just the step: "SELF refused"
            // names the door but not the reason, and the two reasons that
            // matter here (BAD_AUTH = no live session for this principal,
            // PERMISSION_DENIED = not eligible / not a corvus user) call for
            // completely different next moves.
            let mut b = [0u8; 24];
            t_putstr("jit-prover: FAIL CLEARANCE_ACTIVATE_SELF status=");
            t_putstr(dec(st as i64, &mut b));
            t_putstr("\n");
            unsafe { libthyla_rs::t_exits(1) }
        }
        granted = u64::from_le_bytes([ar[4], ar[5], ar[6], ar[7], ar[8], ar[9], ar[10], ar[11]]);
    } else {
        let mut auth_pl: Vec<u8> = Vec::new();
        auth_pl.push(7);
        auth_pl.extend_from_slice(b"michael");
        auth_pl.push((PASS_MICHAEL.len() & 0xff) as u8);
        auth_pl.push(((PASS_MICHAEL.len() >> 8) & 0xff) as u8);
        auth_pl.extend_from_slice(PASS_MICHAEL);
        let (st, resp) = match unsafe { exchange(conn, VERB_AUTH, &auth_pl) } {
            Some(x) => x,
            None => fail("jit-prover: FAIL AUTH transport\n"),
        };
        if st != 0 || resp.len() != TOKEN_LEN {
            fail("jit-prover: FAIL AUTH (bad status/token)\n");
        }
        let mut token = [0u8; TOKEN_LEN];
        token.copy_from_slice(&resp);

        let (st, list) = match unsafe { exchange(conn, VERB_CLEARANCE_LIST, &token) } {
            Some(x) => x,
            None => fail("jit-prover: FAIL CLEARANCE_LIST transport\n"),
        };
        if st != 0 {
            fail("jit-prover: FAIL CLEARANCE_LIST (status)\n");
        }
        if !list_has_level(&list, LEVEL_JIT) {
            fail("jit-prover: FAIL not eligible for jit\n");
        }

        let mut act_pl: Vec<u8> = Vec::new();
        act_pl.extend_from_slice(&token);
        act_pl.push(LEVEL_JIT.len() as u8);
        act_pl.extend_from_slice(LEVEL_JIT);
        act_pl.extend_from_slice(&0u64.to_le_bytes()); // self_restrict
        act_pl.extend_from_slice(&0u64.to_le_bytes()); // valid_until_req
        let (st, ar) = match unsafe { exchange(conn, VERB_CLEARANCE_ACTIVATE, &act_pl) } {
            Some(x) => x,
            None => fail("jit-prover: FAIL CLEARANCE_ACTIVATE transport\n"),
        };
        if st != 0 || ar.len() != 12 {
            fail("jit-prover: FAIL CLEARANCE_ACTIVATE (status/len)\n");
        }
        granted = u64::from_le_bytes([ar[4], ar[5], ar[6], ar[7], ar[8], ar[9], ar[10], ar[11]]);
    }

    if granted != T_CAP_JIT {
        fail("jit-prover: FAIL granted caps != CAP_JIT\n");
    }
    if cap::use_grant(Caps::from_bits(granted)).is_err() {
        fail("jit-prover: FAIL cap use_grant (redeem)\n");
    }
    // The form is named so a gate can assert WHICH path carried it.
    if want_self {
        t_putstr("jit-prover: CAP_JIT acquired (SELF) via the jit clearance\n");
    } else {
        t_putstr("jit-prover: CAP_JIT acquired (bearer) via the jit clearance\n");
    }

    // --- Step 5: emit, publish, EXECUTE. -------------------------------------
    let mut region = match CodeRegion::new(4096) {
        Ok(r) => r,
        Err(e) => {
            t_putstr("jit-prover: FAIL create after redeem: ");
            match e {
                JitError::NotPermitted => { t_putstr("NotPermitted (CAP_JIT missing)\n"); }
                JitError::BadLength => { t_putstr("BadLength\n"); }
                JitError::OutOfMemory => { t_putstr("OutOfMemory\n"); }
                JitError::TryAgain => { t_putstr("TryAgain (random source unseeded)\n"); }
                JitError::Other(rc) => {
                    t_putstr("Other rc=");
                    t_putstr(dec(rc, &mut [0u8; 24]));
                    t_putstr("\n");
                }
            }
            unsafe { libthyla_rs::t_exits(1) }
        }
    };
    let writer = region.writer_ptr() as u64;
    let exec = region.exec_ptr() as u64;
    if writer == exec {
        fail("jit-prover: FAIL writer and exec alias are the same VA\n");
    }

    if !emit_add7(&mut region) {
        fail("jit-prover: FAIL emit (write out of range)\n");
    }
    if !region.publish() {
        fail("jit-prover: FAIL SYS_ICACHE_SYNC\n");
    }

    // The moment of truth: branch into the region through the EXECUTABLE alias.
    // If the dual map were a lie, the RX PTE wrong, or the cache maintenance
    // absent, this either faults or returns garbage.
    let f: extern "C" fn(u64, u64) -> u64 = unsafe { region.entry(0) };
    let got = f(35, 100);
    if got != 142 {
        t_putstr("jit-prover: FAIL JITed call returned the wrong value\n");
        unsafe { libthyla_rs::t_exits(1) }
    }
    t_putstr("jit-prover: JITed fn(35,100) = 142 -- emitted, published, EXECUTED\n");

    // Re-emit a DIFFERENT function into the same region and call it again. This
    // is what a real JIT does when it recompiles, and it is the case where a
    // missing icache invalidate shows up as "the old function keeps running"
    // rather than as a fault -- the failure mode that is easy to miss because
    // nothing crashes.
    let prog2 = [a64::BTI_C, a64::movz(0, 99), a64::RET];
    for (i, insn) in prog2.iter().enumerate() {
        if !region.write_insn(i * 4, *insn) {
            fail("jit-prover: FAIL re-emit\n");
        }
    }
    if !region.publish_range(0, prog2.len() * 4) {
        fail("jit-prover: FAIL publish_range\n");
    }
    let g: extern "C" fn(u64, u64) -> u64 = unsafe { region.entry(0) };
    let got2 = g(35, 100);
    if got2 != 99 {
        t_putstr("jit-prover: FAIL re-emitted fn returned stale/wrong value\n");
        unsafe { libthyla_rs::t_exits(1) }
    }
    t_putstr("jit-prover: re-emitted fn returns 99 -- icache invalidate is live\n");

    // --- Step 6: teardown. ---------------------------------------------------
    // Drop tears down BOTH aliases and frees the pages; a second destroy of the
    // same writer VA must then fail cleanly rather than dismantle whatever
    // occupies that address next.
    drop(region);
    let second = unsafe { libthyla_rs::t_jit_destroy(writer) };
    if second == 0 {
        fail("jit-prover: FAIL second destroy SUCCEEDED (double teardown)\n");
    }

    // --- Step 7: a SEALED thunk. ---------------------------------------------
    let thunk = [a64::BTI_C, a64::movz(0, 42), a64::RET];
    let sealed = match SealedRegion::new(&thunk) {
        Ok(r) => r,
        Err(_) => fail("jit-prover: FAIL sealed create after redeem\n"),
    };
    let h: extern "C" fn() -> u64 = unsafe { sealed.entry(0) };
    if h() != 42 {
        fail("jit-prover: FAIL sealed thunk returned the wrong value\n");
    }
    t_putstr("jit-prover: sealed thunk = 42 -- copied, published, EXECUTED\n");

    // The kernel must not read execute-only bytes on our behalf. fd 1 is not
    // open here (joey spawns this with no fds), so the probe writes into a
    // pipe. The control is one variable away: the same four bytes from a
    // readable buffer.
    let (rd, wr) = unsafe { t_pipe() };
    if rd < 0 || wr < 0 {
        fail("jit-prover: FAIL pipe\n");
    }
    let leak = unsafe { t_write(wr, sealed.exec_ptr(), 4) };
    let ctl = unsafe { t_write(wr, thunk.as_ptr() as *const u8, 4) };
    // The store direction: read(2) INTO the sealed alias faults as well. A
    // second control write first, so the pipe still holds four bytes for the
    // control read whether or not the refused read consumed any.
    let ctl2 = unsafe { t_write(wr, thunk.as_ptr() as *const u8, 4) };
    let sink = unsafe { t_read(rd, sealed.exec_ptr() as *mut u8, 4) };
    let mut back = [0u8; 4];
    let ctl_rd = unsafe { t_read(rd, back.as_mut_ptr(), 4) };
    unsafe {
        let _ = t_close(rd);
        let _ = t_close(wr);
    }
    if ctl != 4 || ctl2 != 4 {
        fail("jit-prover: FAIL control write from a readable buffer\n");
    }
    if leak != -14 {
        let mut b = [0u8; 24];
        t_putstr("jit-prover: FAIL write(2) of the sealed bytes returned ");
        t_putstr(dec(leak, &mut b));
        t_putstr(", not -EFAULT\n");
        unsafe { libthyla_rs::t_exits(1) }
    }
    t_putstr("jit-prover: write(2) of the sealed bytes = -EFAULT -- unreadable\n");
    if ctl_rd != 4 {
        fail("jit-prover: FAIL control read into a writable buffer\n");
    }
    if sink != -14 {
        let mut b = [0u8; 24];
        t_putstr("jit-prover: FAIL read(2) into the sealed alias returned ");
        t_putstr(dec(sink, &mut b));
        t_putstr(", not -EFAULT\n");
        unsafe { libthyla_rs::t_exits(1) }
    }
    t_putstr("jit-prover: read(2) into the sealed alias = -EFAULT -- unwritable\n");

    // Sealing cannot launder the bytes: a sealed create whose SOURCE is the
    // sealed alias copies through the same unprivileged loads and fails.
    let mut va2: u64 = 0;
    let re = unsafe {
        libthyla_rs::t_jit_create_sealed(sealed.exec_ptr() as u64, 4, &mut va2 as *mut u64 as u64)
    };
    if re == 0 {
        let _ = unsafe { libthyla_rs::t_jit_destroy(va2) };
        fail("jit-prover: FAIL a sealed create copied FROM a sealed alias\n");
    }
    if re != -14 {
        fail("jit-prover: FAIL sealing from a sealed alias failed for the wrong reason\n");
    }
    t_putstr("jit-prover: sealing from a sealed alias = -EFAULT -- no laundering\n");

    let xo = sealed.exec_ptr() as u64;
    if sealed.destroy().is_err() {
        fail("jit-prover: FAIL destroy of the sealed region by its VA\n");
    }
    if unsafe { libthyla_rs::t_jit_destroy(xo) } == 0 {
        fail("jit-prover: FAIL second sealed destroy SUCCEEDED\n");
    }

    t_putstr("jit-prover: PASS (CL-7k I-42 end-to-end)\n");
    0
}
