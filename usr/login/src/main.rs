// /sbin/login (A-5a) -- the native session-login core.
//
// joey's getty-loop spawns /sbin/login with a console handle (SYS_CONSOLE_OPEN)
// as fd 0/1/2; the boot-path CI E2E spawns it with a seeded pipe as fd 0 and a
// capture pipe as fd 1/2 (the Unix login-reads-the-tty model -- login reads fd 0
// and writes fd 1 regardless of what they are wired to). login:
//
//   1. reads {user, passphrase} from fd 0,
//   2. authenticates against corvus (/srv/corvus AUTH, verb 1) -> a session token,
//   3. resolves the user's identity (RESOLVE_NAME verb 12 -> principal_id +
//      primary_gid; RESOLVE_ID verb 11 -> supp_gids),
//   4. drives the boot coordinator's /ctl (A-5b) over a persistent attach held
//      for the session: provision-dek (idempotent ensure-home) -> name->id
//      bridge -> install-dek (UNWRAP the per-user home DEK into the live map;
//      the lease is conn-bound). login forwards only the opaque corvus token --
//      it never holds the raw DEK; the coordinator UNWRAPs/WRAPs via corvus,
//   5. spawns `ut` STAMPED with that identity (login holds CAP_SET_IDENTITY) and
//      WITHOUT it (the shell is a user, not an identity-stamper) -- so the shell
//      is born AS the user, not PRINCIPAL_SYSTEM,
//   6. waits the shell; on its exit (logout) evicts the session DEK (evict-dek),
//      drops the /ctl attach, closes the corvus session (SESSION_CLOSE verb 3,
//      which zeroes the keypair) and exits.
//
// login itself runs as PRINCIPAL_SYSTEM (inherited from joey) and is NEVER
// console-attached (joey relinquished its attach at the bringup->session
// boundary, and spawn does not confer the bit) -- so I-27 holds: during a session
// corvus is the sole console-attached Proc. IDENTITY-DESIGN.md section 9.9.
//
// On any failure login exits non-zero; the getty respawns it with a fresh prompt.

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use founding::page::{self, Glass, Ink, Page, Size};
use founding::recover::{OF_A_USER, STEP_BEGIN, STEP_COMMIT, VERB_RECOVER};
use founding::{Line, Secret, Terminal};
use libthyla_rs::account::ACCOUNT_SELF;
use libthyla_rs::env;
use libthyla_rs::fs::File;
use libthyla_rs::io::Read;
use libthyla_rs::process::{Child, Command, Stdio};
use libthyla_rs::time::{sleep, Duration, Instant};
use libthyla_rs::{
    t_account_child, t_attach_9p_srv, t_close, t_explicit_bzero, t_mount, t_open, t_poll,
    t_postnote, t_putstr, t_read, t_readdir, t_set_dumpable, t_set_traceable, t_torpor_wait,
    t_unmount, t_walk_create, t_walk_open, t_write, TPollFd, T_CAP_CSPRNG_READ, T_CAP_LOCK_PAGES,
    T_CAP_TCB_DIAL, T_MREPL, T_OPATH, T_ORDWR, T_OREAD, T_OWRITE, T_POLLIN,
    T_SPAWN_PERM_CONSOLE_OWNER, T_SPAWN_PERM_MAY_POST_SERVICE, T_SPAWN_PERM_SEAL,
    T_SPAWN_PERM_SESSION_HANGUP, T_WALK_CREATE_DMDIR, T_WALK_OPEN_FROM_ROOT,
};

const VERB_AUTH: u8 = 1;
const VERB_SESSION_CLOSE: u8 = 3;
const VERB_RESOLVE_ID: u8 = 11;
const VERB_RESOLVE_NAME: u8 = 12;
const CORVUS_PROTOCOL_VERSION: u8 = 1;
const STATUS_OK: u8 = 0;
const STATUS_INTERNAL_ERROR: u8 = 6;
const STATUS_UNFOUNDED: u8 = 9;
const TOKEN_LEN: usize = 33;

// A-5c-c: the `!recover` login sentinel enters the passphrase-recovery UX. `!`
// is not a valid corvus username char ([A-Za-z0-9._-]), so it cannot collide
// with a real user typed at the prompt.
const RECOVERY_SENTINEL: &[u8] = b"!recover";

const FD_IN: i64 = 0; // the tty (or seeded creds pipe)
const FD_OUT: i64 = 1; // the tty (or capture pipe)
const MAX_LINE: usize = 256;
const SHELL: &str = "/bin/ut"; // #58: resolved via joey's post-pivot /bin bind
// Every session program starts through newns, which mounts the session's /mnt/mac as the user
// and then execs the program in place (MAC-RUNNER 4.4, vote M13).
const NEWNS: &str = "/bin/newns";

// The user shell runs as the authenticated user with NO elevation/identity/grant
// caps -- a shell is not an identity-stamper. It keeps the two benign
// fork-grantable user caps (mlock + getrandom). login must HOLD these to pass
// them down, so joey grants login CAP_SET_IDENTITY | LOCK_PAGES | CSPRNG_READ.
const SHELL_CAPS: u64 = T_CAP_LOCK_PAGES | T_CAP_CSPRNG_READ;

/// KT-1.5d-1a (HALCYON 14.12): the session lever. `/lib/halcyon/session` ==
/// "on" selects the per-user Halcyon session -- login spawns
/// `/bin/halcyond --session` AS the user instead of `ut` on /dev/cons. Absent
/// / a read error / any other token -> the proven ut path. Fail-safe by
/// construction, exactly as joey's renderer lever: a corrupt config can only
/// name the default. Read as SYSTEM (pre-auth) from a system pool path.
fn read_session_lever() -> bool {
    let path = "/lib/halcyon/session";
    let fd = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, path.as_ptr(), path.len(), T_OREAD) };
    if fd < 0 {
        return false;
    }
    let mut buf = [0u8; 8];
    let n = unsafe { t_read(fd, buf.as_mut_ptr(), buf.len()) };
    let _ = unsafe { t_close(fd) };
    if n < 2 {
        return false;
    }
    let s = &buf[..n as usize];
    let end = s
        .iter()
        .position(|&c| c == b'\n' || c == b'\r' || c == b' ')
        .unwrap_or(s.len());
    &s[..end] == b"on"
}

// ── LS-6 / #94-B: the console line discipline via the inherited consctl fd ──
//
// joey's getty (and the seeded do_login_e2e) pass "--consctl-fd 3" + an inherited
// /dev/consctl handle at fd 3 when the console is real. login -- which is NOT
// console-attached -- drives the line discipline through that handle: the kernel
// devdev_open mint-gate kept joey the only minter, but consctl I/O is reachable
// by the delegated holder of the inherited fd (#94-B). The five-flag stty-style
// grammar is the LS-8b consctl ABI (cons_set_mode_cmd applies one write
// atomically). The mode strings are ABSOLUTE (every flag named), so the result is
// independent of the prior state.
//
//   COOKED_ECHO   = the username read: line editing + visible typing + Enter (CR)
//                   terminates the canonical line (ICRNL) + clean output (ONLCR).
//   COOKED_NOECHO = the passphrase read: same, but ECHO clear -> the kernel's
//                   HARD no-output guarantee masks the passphrase (LS-8b).
//   DEFAULT       = ISIG only (== CONS_TERMIOS_DEFAULT): raw byte-at-a-time, no
//                   echo, Ctrl-C -> interrupt. Restored before the shell, whose
//                   line editor wants raw per-keystroke input.
const MODE_COOKED_ECHO: &[u8] = b"+icanon +echo +isig +icrnl +onlcr";
const MODE_COOKED_NOECHO: &[u8] = b"+icanon -echo +isig +icrnl +onlcr";
// +onlcr: output cooking stays ON in the session default -- raw INPUT for the
// shell's line editor is orthogonal to output post-processing, and children's
// plain `\n` writes need the kernel's ONLCR arm (the fbcon staircase fix; the
// full rationale lives on libutopia's PROMPT_MODE, asserted identical below).
const MODE_DEFAULT: &[u8] = b"-icanon -echo +isig -icrnl +onlcr";

// #106-F3 drift guard: login's restore-before-shell discipline MUST equal ut's
// prompt mode (libutopia::eval::console::PROMPT_MODE) so the login->ut boundary
// does not flip the console. Both are const-asserted to the SAME literal, here on
// the no_std device build, so a drift on either side fails its own build.
const _: () = {
    const fn bytes_eq(a: &[u8], b: &[u8]) -> bool {
        if a.len() != b.len() {
            return false;
        }
        let mut i = 0;
        while i < a.len() {
            if a[i] != b[i] {
                return false;
            }
            i += 1;
        }
        true
    }
    assert!(bytes_eq(MODE_DEFAULT, b"-icanon -echo +isig -icrnl +onlcr"));
};

// Parse "--consctl-fd N" from argv -> the consctl fd, or -1 if absent/malformed.
// N is the child fd the inherited handle landed at (always 3 in the trusted
// joey->login chain, but parsed generically).
fn parse_consctl_fd() -> i64 {
    let mut it = env::args().operands();
    while let Some(a) = it.next() {
        if a == b"--consctl-fd" {
            // Lower bound 3: a consctl fd is ALWAYS an inherited slot past the 3
            // stdio fds (joey hands it at fd 3), so 0/1/2 is never valid.
            // Rejecting them keeps a stray `--consctl-fd 1` from writing the mode
            // string to a stdio fd as raw bytes + a FALSE `login: consctl ok`
            // witness (audit F3); a value below the stdio range is malformed.
            return match it.next().and_then(parse_u64) {
                Some(v) if (3..=i64::MAX as u64).contains(&v) => v as i64,
                _ => -1,
            };
        }
    }
    -1
}

// Apply a console mode via the inherited consctl fd. Best-effort: returns true
// iff the whole command was accepted (cons_set_mode_cmd returns n on success,
// -1 on a malformed token OR -- on a pre-#94-B kernel -- the I/O gate). A false
// result means login simply runs without the line discipline (no regression --
// the raw byte-at-a-time prompt the pre-LS-6 login used). A negative fd (no
// console / not passed) is a no-op.
fn set_console_mode(consctl_fd: i64, cmd: &[u8]) -> bool {
    if consctl_fd < 0 {
        return false;
    }
    let w = unsafe { t_write(consctl_fd, cmd.as_ptr(), cmd.len()) };
    w == cmd.len() as i64
}

/// Whether the machine is being shut down (docs/POWER-DESIGN.md section 3). A state that cannot be
/// read is none.
fn machine_is_closing() -> bool {
    let mut text = [0u8; 8];
    File::open("/ctl/power").is_ok_and(|mut f| f.read_exact(&mut text).is_ok())
        && &text == b"closing "
}

fn write_out(buf: &[u8]) {
    let mut off = 0usize;
    while off < buf.len() {
        let w = unsafe { t_write(FD_OUT, buf.as_ptr().add(off), buf.len() - off) };
        if w <= 0 {
            return; // fd-1 write failures are non-fatal (no console)
        }
        off += w as usize;
    }
}

/// Login's page on the screen that shows the console, and what is told on it.
static GLASS: Glass = Glass::new();
/// The console's control file, or -1: this login is not on the console.
static CONSCTL: AtomicI64 = AtomicI64::new(-1);
/// The five seconds that a screen may take to come are over.
static WAITED: AtomicBool = AtomicBool::new(false);

fn the_console() -> Console {
    Console { consctl_fd: CONSCTL.load(Ordering::Relaxed) }
}

/// The screen that shows the console, if this login is on the console and a page has room there.
fn screen(consctl_fd: i64) -> Option<Size> {
    if consctl_fd < 0 {
        return None;
    }
    let read = |path: &str, into: &mut [u8]| File::open(path).and_then(|mut f| f.read(into)).unwrap_or(0);
    let mut waited = WAITED.load(Ordering::Relaxed);
    let size = page::screen(&mut waited, read, |rest| {
        let _ = sleep(rest);
    });
    WAITED.store(waited, Ordering::Relaxed);
    size
}

fn tell(ink: Ink, lines: &[&str]) {
    GLASS.tell(&mut the_console(), ink, lines);
}

fn keep(ink: Ink, text: &str) {
    GLASS.keep(&mut the_console(), ink, text);
}

/// After a session, unless the machine is closing: what stands on the screen then is the shutdown's.
fn clear_after_a_session() {
    if !machine_is_closing() {
        GLASS.clear(&mut the_console());
    }
}

/// Why a login came to nothing: to the log, and to the person that it did.
fn no_session(why: &str) {
    t_putstr(why);
    tell(Ink::Wrong, &["login: your session could not be started; the system's log says why"]);
}

// Decimal-format a u32 into `out` (no_std, no alloc churn beyond the Vec push).
fn put_u32(out: &mut Vec<u8>, mut v: u32) {
    if v == 0 {
        out.push(b'0');
        return;
    }
    let mut tmp = [0u8; 10];
    let mut n = 0;
    while v > 0 {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    while n > 0 {
        n -= 1;
        out.push(tmp[n]);
    }
}

// Read one line from `fd` (byte-at-a-time so a single underlying read cannot
// straddle two lines -- correct for both /dev/cons and a pipe). Strips CR; stops
// at LF or EOF. Returns false only on EOF/error with nothing read.
fn read_line(fd: i64, out: &mut Vec<u8>) -> bool {
    out.clear();
    loop {
        let mut b = [0u8; 1];
        let r = unsafe { t_read(fd, b.as_mut_ptr(), 1) };
        if r <= 0 {
            return !out.is_empty();
        }
        match b[0] {
            // A raw console (no line discipline at v1.0) delivers CR (0x0d) on
            // Enter, not LF -- accept either as the line terminator. ut's line
            // editor already accepts both; login's hand-rolled reader must too,
            // or a real keypress at the getty prompt never completes a line.
            b'\n' | b'\r' => return true,
            c => {
                if out.len() < MAX_LINE {
                    out.push(c);
                }
            }
        }
    }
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

// One corvus verb exchange (the legate-prover / joey codec): write
// [verb, version, len_lo, len_hi, payload]; read [status, len_lo, len_hi,
// payload]. Returns (status, payload) or None on a transport error. A payload may be a token or a
// recovery phrase, so it is wiped when it goes, whole or not.
unsafe fn exchange(fd: i64, verb: u8, payload: &[u8]) -> Option<(u8, Secret)> {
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
    let mut resp = Secret::with_room(rlen);
    if !read_exact(fd, resp.zeros(rlen)?) {
        return None;
    }
    Some((rh[0], resp))
}

fn rd_u32_le(b: &[u8], off: usize) -> u32 {
    (b[off] as u32)
        | ((b[off + 1] as u32) << 8)
        | ((b[off + 2] as u32) << 16)
        | ((b[off + 3] as u32) << 24)
}

// The parts of a request, one behind the other. It is made with room for all of them, because a vector
// that grows leaves a copy of what it held, and is wiped when it goes.
fn payload(parts: &[&[u8]]) -> Secret {
    let mut whole = Secret::with_room(parts.iter().map(|p| p.len()).sum());
    for part in parts {
        whole.push(part);
    }
    whole
}

// AUTH (verb 1): user_len(1) + user + pass_len(2 LE) + pass -> 33-byte token, or corvus's
// status when it answered one.
unsafe fn auth(fd: i64, user: &[u8], pass: &[u8]) -> Result<[u8; TOKEN_LEN], Option<u8>> {
    let pl = payload(&[
        &[user.len() as u8],
        user,
        &(pass.len() as u16).to_le_bytes(),
        pass,
    ]);
    let (st, resp) = exchange(fd, VERB_AUTH, &pl).ok_or(None)?;
    if st != STATUS_OK || resp.len() != TOKEN_LEN {
        return Err(Some(st));
    }
    let mut token = [0u8; TOKEN_LEN];
    token.copy_from_slice(&resp);
    Ok(token)
}

// The recovery of a user, begun (docs/CORVUS-DESIGN.md section 5.6): the reply holds the phrase that is
// to take the old one's place, and nothing is changed before the commit on the same connection.
unsafe fn recover_begin(
    fd: i64,
    user: &[u8],
    phrase: &[u8],
    new_pass: &[u8],
) -> Option<(u8, Secret)> {
    let pl = payload(&[
        &[STEP_BEGIN, OF_A_USER, user.len() as u8],
        user,
        &(phrase.len() as u16).to_le_bytes(),
        phrase,
        &(new_pass.len() as u16).to_le_bytes(),
        new_pass,
    ]);
    exchange(fd, VERB_RECOVER, &pl)
}

// Whoever has lost the passphrase types `!recover` in place of a name. No session comes of it: the next
// prompt is the login's, and the exit code is for the start's own check.
unsafe fn do_recover_flow(consctl_fd: i64) -> i64 {
    let status = recover_dialogue(consctl_fd);
    set_console_mode(consctl_fd, MODE_DEFAULT);
    status
}

struct Console {
    consctl_fd: i64,
}

impl Terminal for Console {
    fn say(&mut self, text: &[u8]) {
        write_out(text);
    }

    fn screen(&mut self) -> Option<Size> {
        screen(self.consctl_fd)
    }

    fn ask(&mut self, prompt: &[u8], shown: bool, into: &mut Secret) -> Line {
        let mode = if shown {
            MODE_COOKED_ECHO
        } else {
            MODE_COOKED_NOECHO
        };
        set_console_mode(self.consctl_fd, mode);
        write_out(prompt);
        let read = |b: &mut [u8; 1]| unsafe { t_read(FD_IN, b.as_mut_ptr(), 1) };
        let mut told = false;
        let mut pause = |refused: u32| {
            // Three seconds of it: that program is not about to let go.
            if refused == 30 && !told {
                told = true;
                match screen(self.consctl_fd) {
                    Some(size) if prompt.starts_with(b"\x1b[") => {
                        write_out(&page::meanwhile(prompt, size, Ink::Wrong, TAKEN, TAKEN_IN_A_ROW));
                    }
                    _ => {
                        write_out(TAKEN.as_bytes());
                        write_out(prompt);
                    }
                }
            }
            let _ = sleep(Duration::from_millis(100));
        };
        founding::read_line(|| founding::one_byte(read, &mut pause), into)
    }

    fn random(&mut self, into: &mut [u8]) -> bool {
        File::open("/dev/random")
            .and_then(|mut f| f.read_exact(into))
            .is_ok()
    }
}

const NOT_YET: &str = "
  The phrase is right. The one below takes its place once you have written it
  down. Until then nothing is changed.
";

const RESET: &str = "\n\
  \x20 Passphrase reset. The old recovery phrase does not open this account any\n\
  \x20 more, the new one does. If you set this machine up, keep the phrase of its\n\
  \x20 first start as well: it still opens the system's own keys.\n\
  \x20 Log in with your new passphrase.";

// Shown while the phrase is, or two of its words are asked for: corvus has saved nothing by then.
const TAKEN: &str =
    "\n  Another program is reading the keyboard. Nothing is changed yet: you can\n\
  \x20 switch the machine off, and the recovery phrase that you had still works.\n";

const TAKEN_IN_A_ROW: &str = "Another program has the keyboard. Switching off changes nothing.";

// Of the two files the first may be new, or both: the old one of each pair or the new one is right.
const EITHER: &str = "Keep both recovery phrases, the old one and the new one: one of them opens\n\
    the account. Try the new passphrase first, then the one that you had.";

// A recovery takes what stood there before it away, and no login knows what another one has said.
const THE_OTHER: &str = "If a recovery before this one was not finished, the other of the two\n\
    phrases may be the right one.";

const PHRASE_WANTED: &str = "Type the 24 words of the recovery phrase, in as many lines as you like.";
const TO_A_LINE: &str = "Six words fit in a line. Enter ends it.";

// What is done while the person waits.
fn meanwhile(consctl_fd: i64, before: &str, text: &str) {
    match screen(consctl_fd) {
        Some(size) => write_out(page::recovery(size, text, "", 0, "").text()),
        None => {
            for part in [before, text, "\n"] {
                write_out(part.as_bytes());
            }
        }
    }
}

const WIPE_SCREEN: &[u8] = b"\x1b[H\x1b[2J\x1b[3J";
const PHRASE_WORDS: u32 = 24;

// The words of the phrase, over as many lines as the person likes: what is typed in one line can be
// taken back only as far as the edge of the screen. False: an empty line, or the input ended.
fn read_phrase(consctl_fd: i64, phrase: &mut Vec<u8>) -> bool {
    let page = screen(consctl_fd).map(|size| page::recovery(size, PHRASE_WANTED, TO_A_LINE, 1, ""));
    match &page {
        Some(page) => write_out(page.text()),
        None => {
            write_out(PHRASE_WANTED.as_bytes());
            write_out(b"\n");
        }
    }
    let mut line: Vec<u8> = Vec::with_capacity(MAX_LINE);
    let mut words = 0;
    let whole = loop {
        let prompt = if words == 0 {
            String::from("recovery phrase: ")
        } else {
            format!("word {} and on: ", words + 1)
        };
        // On a page each line takes the place of the one before.
        ask_at(page.as_ref(), 0, &prompt);
        if !read_line(FD_IN, &mut line) || line.is_empty() {
            break false;
        }
        for word in line.split(u8::is_ascii_whitespace).filter(|w| !w.is_empty()) {
            words += 1;
            // Never past the room it was made with: a vector that moves leaves a copy. No phrase is so long.
            if phrase.len() + 1 + word.len() <= phrase.capacity() {
                if !phrase.is_empty() {
                    phrase.push(b' ');
                }
                phrase.extend_from_slice(word);
            }
        }
        if words >= PHRASE_WORDS {
            break true;
        }
    };
    let _ = unsafe { t_explicit_bzero(line.as_mut_ptr(), line.capacity()) };
    whole
}

fn ask_at(page: Option<&Page>, place: usize, prompt: &str) {
    match page {
        Some(page) => write_out(&page.prompt(place, Ink::Plain, prompt)),
        None => write_out(prompt.as_bytes()),
    }
}

// A line that is not displayed, and neither is its end.
fn read_unseen(page: Option<&Page>, place: usize, prompt: &str, into: &mut Vec<u8>) -> bool {
    ask_at(page, place, prompt);
    let read = read_line(FD_IN, into);
    if page.is_none() {
        write_out(b"\n");
    }
    read
}

// The passphrase, twice. False: the input ended; what was read is wiped.
fn read_new_passphrase(consctl_fd: i64, newpass: &mut Vec<u8>) -> bool {
    let mut again: Vec<u8> = Vec::with_capacity(MAX_LINE);
    set_console_mode(consctl_fd, MODE_COOKED_NOECHO);
    let mut wrong = "";
    let given = loop {
        let page = screen(consctl_fd).map(|size| {
            page::recovery(size, "The passphrase that you will log in with.", "What you type is not shown.", 2, wrong)
        });
        match &page {
            Some(page) => write_out(page.text()),
            None if wrong.is_empty() => {}
            None => {
                write_out(wrong.as_bytes());
                write_out(b"\n");
            }
        }
        if !read_unseen(page.as_ref(), 0, "new passphrase: ", newpass) || newpass.is_empty() {
            break false;
        }
        if !read_unseen(page.as_ref(), 1, "the same once more: ", &mut again) {
            break false;
        }
        if again == *newpass {
            break true;
        }
        wrong = "The two are not the same.";
    };
    unsafe {
        let _ = t_explicit_bzero(again.as_mut_ptr(), again.capacity());
        if !given {
            let _ = t_explicit_bzero(newpass.as_mut_ptr(), newpass.capacity());
        }
    }
    given
}

// The name and the phrase are typed in sight: 24 words cannot be typed blind. The phrase opens
// the account until this has succeeded, so it leaves the screen, and what scrolled off it, once
// it is read.
unsafe fn recover_dialogue(consctl_fd: i64) -> i64 {
    set_console_mode(consctl_fd, MODE_COOKED_ECHO);
    let page = screen(consctl_fd).map(|size| page::recovery(size, "Whose passphrase is forgotten?", "", 1, ""));
    if let Some(page) = &page {
        write_out(page.text());
    }
    ask_at(page.as_ref(), 0, "recover user: ");
    let mut ruser: Vec<u8> = Vec::new();
    if !read_line(FD_IN, &mut ruser) || ruser.is_empty() {
        done_with(&["recovery aborted (no user)"]);
        return 1;
    }
    // The length of a name is one byte on the wire.
    if ruser.len() > 255 {
        done_with(&["recovery aborted (the name is too long)"]);
        return 1;
    }
    let mut phrase: Vec<u8> = Vec::with_capacity(MAX_LINE);
    let got = read_phrase(consctl_fd, &mut phrase);
    if consctl_fd >= 0 {
        write_out(WIPE_SCREEN);
    }
    if !got {
        let _ = t_explicit_bzero(phrase.as_mut_ptr(), phrase.capacity());
        done_with(&["recovery aborted (no phrase)"]);
        return 1;
    }
    let mut newpass: Vec<u8> = Vec::with_capacity(MAX_LINE);
    if !read_new_passphrase(consctl_fd, &mut newpass) {
        let _ = t_explicit_bzero(phrase.as_mut_ptr(), phrase.capacity());
        done_with(&["recovery aborted (no passphrase)"]);
        return 1;
    }

    let conn = connect_corvus();
    meanwhile(consctl_fd, "", "Making your new keys. This takes a few seconds.");
    let begun = if conn >= 0 {
        recover_begin(conn, &ruser, &phrase, &newpass)
    } else {
        None
    };
    // The phrase + new passphrase are consumed; scrub login's copies.
    let _ = t_explicit_bzero(phrase.as_mut_ptr(), phrase.capacity());
    let _ = t_explicit_bzero(newpass.as_mut_ptr(), newpass.capacity());
    let done = recover_finish(conn, consctl_fd, begun);
    if conn >= 0 {
        let _ = t_close(conn);
    }
    // For the start's own check, which reads the serial line.
    match done {
        Ok(()) => t_putstr(
            "login: recovery ok (RECOVER(user) reset the passphrase; fresh phrase confirmed)\n",
        ),
        Err(why) => t_putstr(why),
    };
    done.is_err() as i64
}

// Why a recovery came to nothing.
fn done_with(why: &[&str]) {
    GLASS.wipe(&mut the_console());
    tell(Ink::Wrong, why);
}

// What follows corvus's first answer. The error is the line for the log; the person has been told.
unsafe fn recover_finish(
    conn: i64,
    consctl_fd: i64,
    begun: Option<(u8, Secret)>,
) -> Result<(), &'static str> {
    let phrase = match begun {
        Some((STATUS_OK, phrase)) => phrase,
        Some((STATUS_INTERNAL_ERROR, _)) => {
            done_with(&["recovery failed: the new keys could not be made. Nothing was changed."]);
            return Err("login: recovery FAILED (corvus could not make the new keys)\n");
        }
        Some(_) => {
            done_with(&["recovery failed (bad phrase, unknown user, or rate-limited)"]);
            keep(Ink::Plain, THE_OTHER);
            return Err("login: recovery FAILED (corvus rejected)\n");
        }
        None => {
            done_with(&["recovery failed: corvus gave no whole answer. Nothing was changed."]);
            return Err("login: recovery FAILED (transport)\n");
        }
    };
    match founding::confirmed(&mut Console { consctl_fd }, NOT_YET, &phrase) {
        Some(true) => {}
        Some(false) => {
            done_with(&["recovery aborted. Nothing was changed."]);
            return Err(
                "login: recovery FAILED (the input ended before the phrase was confirmed)\n",
            );
        }
        None => {
            done_with(&["recovery failed: corvus gave no recovery phrase. Nothing was changed."]);
            return Err("login: recovery FAILED (malformed response)\n");
        }
    }
    drop(phrase);
    meanwhile(consctl_fd, "\n", "Saving.");
    match exchange(conn, VERB_RECOVER, &[STEP_COMMIT]) {
        Some((STATUS_OK, _)) => {
            GLASS.wipe(&mut the_console());
            keep(Ink::Plain, RESET);
            Ok(())
        }
        Some((STATUS_INTERNAL_ERROR, _)) => {
            done_with(&["recovery not finished: the new keys could not be saved."]);
            keep(Ink::Wrong, EITHER);
            Err("login: recovery FAILED (corvus could not save the new keys: keep both phrases)\n")
        }
        // Another recovery has replaced the phrase that this one began with.
        Some(_) => {
            done_with(&["recovery failed: the phrase that you began with has been used elsewhere."]);
            keep(Ink::Wrong, "Nothing was changed, and the phrase that you have just written down opens\n\
                nothing.");
            Err("login: recovery FAILED (another recovery came first)\n")
        }
        None => {
            done_with(&["recovery not confirmed: corvus gave no whole answer."]);
            keep(Ink::Wrong, EITHER);
            Err("login: recovery FAILED (no answer to the commit: keep both phrases)\n")
        }
    }
}

// RESOLVE_NAME (verb 12): name_len(1) + name -> {principal_id u32, primary_gid u32}.
unsafe fn resolve_name(fd: i64, user: &[u8]) -> Option<(u32, u32)> {
    let mut pl: Vec<u8> = Vec::new();
    pl.push(user.len() as u8);
    pl.extend_from_slice(user);
    let (st, resp) = exchange(fd, VERB_RESOLVE_NAME, &pl)?;
    if st != STATUS_OK || resp.len() != 8 {
        return None;
    }
    Some((rd_u32_le(&resp, 0), rd_u32_le(&resp, 4)))
}

// RESOLVE_ID (verb 11): principal_id u32 -> {primary_gid u32, supp_count u8,
// supp[count] u32, name_len u8, name}. We extract supp_gids; missing/short is a
// non-fatal empty set (the user simply has no supplementary groups).
unsafe fn resolve_supp_gids(fd: i64, principal_id: u32) -> Vec<u32> {
    let mut out: Vec<u32> = Vec::new();
    let pl = principal_id.to_le_bytes();
    let (st, resp) = match exchange(fd, VERB_RESOLVE_ID, &pl) {
        Some(x) => x,
        None => return out,
    };
    if st != STATUS_OK || resp.len() < 5 {
        return out;
    }
    let count = resp[4] as usize;
    let mut off = 5usize;
    for _ in 0..count {
        if off + 4 > resp.len() {
            break;
        }
        out.push(rd_u32_le(&resp, off));
        off += 4;
    }
    out
}

unsafe fn session_close(fd: i64, token: &[u8; TOKEN_LEN]) {
    let _ = exchange(fd, VERB_SESSION_CLOSE, token);
}

// Bounded retry on /srv/corvus (corvus is up before the getty-loop; this only
// covers the accept-queue race, like legate-prover).
fn connect_corvus() -> i64 {
    for _ in 0..64 {
        // stalk-3b-β two-step (D5): open /srv/corvus (the connect; 9p-mode -> a
        // dev9p root), then open "ctl" relative to it. The walked ctl fid holds
        // the attach session, so the root fd is closed at once.
        let root = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/srv/corvus".as_ptr(), 11, T_OREAD) };
        if root >= 0 {
            let ctl = unsafe { t_open(root, b"ctl".as_ptr(), 3, T_ORDWR) };
            let _ = unsafe { t_close(root) };
            if ctl >= 0 {
                return ctl;
            }
        }
    }
    -1
}

// ── A-5b per-user encrypted-home DEK lifecycle (IDENTITY-DESIGN section 9.9) ──
//
// login drives the boot coordinator's /ctl (a byte-mode service the coordinator
// posts at /srv/stratum-ctl) over a persistent 9P attach held for the whole
// session: provision-dek (idempotent ensure-home) -> name->id bridge ->
// install-dek (UNWRAP into the live DEK map; the lease is CONN-BOUND, so the
// attach must stay open until logout) -> [session] -> evict-dek. login NEVER
// holds the raw DEK -- it forwards only the opaque corvus session token; the
// coordinator UNWRAPs/WRAPs via corvus. Reaching the coordinator's /ctl is the
// first end-to-end exercise of the corvus reach wired in #827a-1.
//
// The coordinator reports the SYSTEM-gated DEK nodes (provision/install/evict-
// dek, mode 0200) as owned by PRINCIPAL_SYSTEM, so the kernel's owner-first rwx
// on the /ctl attach (A-3 dev9p enforcement) permits login -- which runs as
// PRINCIPAL_SYSTEM -- to write them (Stratum-side getattr reconciliation).

const CTL_SRV_PATH: &[u8] = b"/srv/stratum-ctl";

// One Twrite of the whole buffer. The /ctl verbs require EXACT-length single
// delivery (a partial Twrite is a partial payload -> EINVAL), so a short write
// is a hard failure, not a resumable one.
unsafe fn write_one(fd: i64, buf: &[u8]) -> bool {
    let w = t_write(fd, buf.as_ptr(), buf.len());
    w >= 0 && (w as usize) == buf.len()
}

// Decimal-format a u64 into `out`.
fn put_u64(out: &mut Vec<u8>, mut v: u64) {
    if v == 0 {
        out.push(b'0');
        return;
    }
    let mut tmp = [0u8; 20];
    let mut n = 0;
    while v > 0 {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    while n > 0 {
        n -= 1;
        out.push(tmp[n]);
    }
}

fn parse_u64(s: &[u8]) -> Option<u64> {
    if s.is_empty() {
        return None;
    }
    let mut v: u64 = 0;
    for &c in s {
        if !c.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((c - b'0') as u64)?;
    }
    Some(v)
}

// Attach the coordinator's /ctl: open=connect the byte-mode /srv/stratum-ctl,
// then wrap it in the kernel 9P client. The byte-conn fd is closed after a
// successful attach (the attach holds its own ref; the rings are
// kernel_attached, so closing the now-redundant conn handle does NOT EOF
// them -- the joey 16c pattern). Bounded retry covers the accept race, like
// connect_corvus. Returns the dev9p root fd (>= 0) or -1.
fn attach_ctl() -> i64 {
    for _ in 0..64 {
        let conn = unsafe {
            t_open(
                T_WALK_OPEN_FROM_ROOT,
                CTL_SRV_PATH.as_ptr(),
                CTL_SRV_PATH.len(),
                T_ORDWR,
            )
        };
        if conn < 0 {
            continue;
        }
        let root = unsafe { t_attach_9p_srv(conn, core::ptr::null(), 0, 0, 0) };
        let _ = unsafe { t_close(conn) };
        if root >= 0 {
            return root;
        }
    }
    -1
}

// provision-dek: idempotent ensure-home. Payload (single Twrite, exact length):
//   owner_uid(u32 LE) owner_gid(u32 LE) name_len(u8) name path_len(u8) path token[33]
// name = the dataset name (= the username; single component, no '/'); path =
// the corvus key path "users/<user>"; owner = the user's principal/gid (the
// home root is born user-owned 0700). The coordinator folds EEXIST -> OK, so a
// returning user is a no-op.
unsafe fn provision_dek(
    ctl_root: i64,
    owner_uid: u32,
    owner_gid: u32,
    user: &[u8],
    token: &[u8; TOKEN_LEN],
) -> bool {
    if user.is_empty() || user.len() > 255 {
        return false;
    }
    let mut path: Vec<u8> = Vec::new();
    path.extend_from_slice(b"users/");
    path.extend_from_slice(user);
    if path.len() > 255 {
        return false;
    }
    let mut pl: Vec<u8> = Vec::new();
    pl.extend_from_slice(&owner_uid.to_le_bytes());
    pl.extend_from_slice(&owner_gid.to_le_bytes());
    pl.push(user.len() as u8);
    pl.extend_from_slice(user);
    pl.push(path.len() as u8);
    pl.extend_from_slice(&path);
    pl.extend_from_slice(token);

    let node = b"datasets/provision-dek";
    let fd = t_open(ctl_root, node.as_ptr(), node.len(), T_OWRITE);
    if fd < 0 {
        t_putstr("login: provision-dek open denied (kernel rwx / walk)\n");
        // pl already carries the session token; scrub on this early-return too
        // (RW-6 R4-F1 -- the bzero below at the write path was the only covered leg).
        let _ = t_explicit_bzero(pl.as_mut_ptr(), pl.len());
        return false;
    }
    let ok = write_one(fd, &pl);
    if !ok {
        t_putstr("login: provision-dek write rejected (coordinator)\n");
    }
    // pl carried the corvus session token; scrub before it drops (#828 A-F1).
    let _ = t_explicit_bzero(pl.as_mut_ptr(), pl.len());
    let _ = t_close(fd);
    ok
}

// Read a /ctl file relative to the attach root, up to `cap` bytes. The /ctl
// files are synthetic (size reported 0); read until EOF.
unsafe fn read_ctl_file(ctl_root: i64, path: &[u8], cap: usize) -> Option<Vec<u8>> {
    let fd = t_open(ctl_root, path.as_ptr(), path.len(), T_OREAD);
    if fd < 0 {
        return None;
    }
    let mut out: Vec<u8> = Vec::new();
    let mut chunk = [0u8; 512];
    loop {
        let r = t_read(fd, chunk.as_mut_ptr(), chunk.len());
        if r < 0 {
            let _ = t_close(fd);
            return None;
        }
        if r == 0 {
            break;
        }
        out.extend_from_slice(&chunk[..r as usize]);
        if out.len() >= cap {
            break;
        }
    }
    let _ = t_close(fd);
    Some(out)
}

// Dump the coordinator's /ctl/events tail to the boot log so a DEK
// failure surfaces the server-side error code (the coordinator logs
// "provision-dek uid=.. result=err:.." there). World-readable (0444).
unsafe fn dump_ctl_events(ctl_root: i64) {
    if let Some(body) = read_ctl_file(ctl_root, b"events", 4096) {
        t_putstr("login: /ctl/events tail:\n");
        // Emit the last ~600 bytes (whole-line-ish) -- enough for the last
        // few event lines without flooding.
        let start = body.len().saturating_sub(600);
        if let Ok(s) = core::str::from_utf8(&body[start..]) {
            t_putstr(s);
        }
        t_putstr("\nlogin: /ctl/events end\n");
    }
}

// True if `body` (a /ctl properties file) has a "name: <user>" line. The
// dataset name is stamped by provision-dek; the first "name: "-prefixed line
// carries it.
fn properties_name_is(body: &[u8], user: &[u8]) -> bool {
    for line in body.split(|&c| c == b'\n') {
        if let Some(val) = line.strip_prefix(b"name: ") {
            return val == user;
        }
    }
    false
}

// name->id bridge: provision-dek is write-only and returns no id, so resolve
// the home dataset id by enumerating /ctl/datasets and matching each
// <id>/properties "name:" line against the username. Returns the id or None.
unsafe fn resolve_dataset_id(ctl_root: i64, user: &[u8]) -> Option<u64> {
    let node = b"datasets";
    let dir = t_open(ctl_root, node.as_ptr(), node.len(), T_OREAD);
    if dir < 0 {
        return None;
    }
    let mut found: Option<u64> = None;
    let mut buf = [0u8; 2048];
    'outer: loop {
        let n = t_readdir(dir, buf.as_mut_ptr(), buf.len());
        if n <= 0 {
            break;
        }
        let n = n as usize;
        let mut off = 0usize;
        // Each entry: qid(13) + offset(8) + type(1) + name_len(2 LE) + name.
        while off + 24 <= n {
            let name_len = (buf[off + 22] as usize) | ((buf[off + 23] as usize) << 8);
            let name_start = off + 24;
            if name_start + name_len > n {
                break;
            }
            // Copy the name out before borrowing buf again for the read.
            let mut name: Vec<u8> = Vec::new();
            name.extend_from_slice(&buf[name_start..name_start + name_len]);
            off = name_start + name_len;
            // Only the <id> dirs are numeric; skip "provision-dek", ".", "..".
            let id = match parse_u64(&name) {
                Some(v) => v,
                None => continue,
            };
            let mut ppath: Vec<u8> = Vec::new();
            ppath.extend_from_slice(b"datasets/");
            ppath.extend_from_slice(&name);
            ppath.extend_from_slice(b"/properties");
            if let Some(body) = read_ctl_file(ctl_root, &ppath, 8192) {
                if properties_name_is(&body, user) {
                    found = Some(id);
                    break 'outer;
                }
            }
        }
    }
    let _ = t_close(dir);
    found
}

// install-dek: UNWRAP the home's DEK into the live map (the conn-bound lease).
// Payload = the 33-byte token, single Twrite.
unsafe fn install_dek(ctl_root: i64, dsid: u64, token: &[u8; TOKEN_LEN]) -> bool {
    let mut path: Vec<u8> = Vec::new();
    path.extend_from_slice(b"datasets/");
    put_u64(&mut path, dsid);
    path.extend_from_slice(b"/install-dek");
    let fd = t_open(ctl_root, path.as_ptr(), path.len(), T_OWRITE);
    if fd < 0 {
        return false;
    }
    let ok = write_one(fd, token);
    let _ = t_close(fd);
    ok
}

// evict-dek: zero + remove the session DEK. Payload = a single trigger byte
// (content ignored). Only the owning conn may evict; conn-destroy auto-evicts
// too, but explicit eviction zeroes promptly.
unsafe fn evict_dek(ctl_root: i64, dsid: u64) -> bool {
    let mut path: Vec<u8> = Vec::new();
    path.extend_from_slice(b"datasets/");
    put_u64(&mut path, dsid);
    path.extend_from_slice(b"/evict-dek");
    let fd = t_open(ctl_root, path.as_ptr(), path.len(), T_OWRITE);
    if fd < 0 {
        return false;
    }
    let ok = write_one(fd, b"x");
    let _ = t_close(fd);
    ok
}

// ── A-5b per-user encrypted-home bind (IDENTITY-DESIGN section 9.9) ──
//
// Once the DEK is installed (the home dataset is unlockable by the coordinator),
// login binds the user's encrypted home at /home/<user>. The home is a separate
// Stratum dataset (users/<user>) that login does NOT serve directly: it spawns a
// per-user proxy stratumd (--role client) AS the user, so the proxy's connection
// to the boot coordinator carries the user's SO_PEERCRED and the coordinator
// stamps the user as owner. The proxy posts /srv/home-<user> in the session
// namespace; login attaches that 9P service and mounts it at /home/<user>. The
// shell, spawned next, inherits the bind (the kernel territory_clone deep-copies
// the mount table).
//
// The proxy is --single-session: it serves login's one attach and exits when
// login closes it at logout; login then reaps it. That needs everybody else to
// have let the home go, so the wait has a bound, and past it login ends the proxy
// with a note, which a parent may post to its child whoever owns it. No write is
// lost with it: the attach is strict (no T_ATTACH_9P_LOOSE), so the kernel holds none
// back, and a write() that returned was answered by the coordinator, through a proxy
// that keeps nothing. What still holds the home gets errors. login confers
// MAY_POST_SERVICE on the proxy via the one-hop delegation (login holds the bit
// from joey); it does NOT confer CONSOLE_TRUSTED (I-27).

const COORD_FS_PATH: &str = "/srv/stratum-fs";

// The session backing a bound /home/<user>: the proxy Child (reaped at logout),
// login's dev9p attach root fd, and the mount path (for t_unmount).
struct HomeSession {
    proxy: Child,
    attach_root: i64,
    mount_path: Vec<u8>,
}

// End the home's server and reap it.
unsafe fn end_proxy(proxy: &mut Child) {
    if t_postnote(proxy.pid() as i64, b"kill".as_ptr(), 4) == 0 {
        let _ = proxy.wait();
    }
}

// mkdir-if-absent then O_PATH-open: a non-opened walkable handle usable as a
// mountpoint or as the parent for the next level (the joey mkdir_or_open idiom).
// `parent_fd` is T_WALK_OPEN_FROM_ROOT or a prior O_PATH handle. Returns the dir
// fd (>= 0) or -1.
unsafe fn mkdir_or_open(parent_fd: i64, name: &[u8]) -> i64 {
    let cf = t_walk_create(
        parent_fd,
        name.as_ptr(),
        name.len(),
        T_OREAD,
        T_WALK_CREATE_DMDIR | 0o755,
    );
    if cf >= 0 {
        let _ = t_close(cf);
    }
    t_walk_open(parent_fd, name.as_ptr(), name.len(), T_OPATH)
}

// The empty directory /<dir>/<name> a session program mounts onto. login owns the pool root, so
// it makes the directory for a program that runs as the user; idempotent, as the pool persists.
unsafe fn make_mount_point(dir: &[u8], name: &[u8]) {
    let d = mkdir_or_open(T_WALK_OPEN_FROM_ROOT, dir);
    if d >= 0 {
        let n = mkdir_or_open(d, name);
        if n >= 0 {
            let _ = t_close(n);
        }
        let _ = t_close(d);
    }
}

// Drain whatever is currently readable on the proxy's captured stderr to the
// boot log (UART), strictly non-blocking (poll timeout 0). Mirrors joey's
// stratumd stderr drain: surfaces the proxy's startup diagnostics AND keeps the
// pipe buffer from filling (a full buffer would stall the proxy's next stderr
// write). No-op when `fd` < 0.
unsafe fn drain_proxy_stderr(fd: i64) {
    if fd < 0 {
        return;
    }
    loop {
        let mut pfd = TPollFd {
            fd: fd as i32,
            events: T_POLLIN,
            revents: 0,
        };
        let pr = t_poll(&mut pfd as *mut TPollFd, 1, 0);
        if pr <= 0 || (pfd.revents & T_POLLIN) == 0 {
            break;
        }
        let mut chunk = [0u8; 256];
        let r = t_read(fd, chunk.as_mut_ptr(), chunk.len());
        if r <= 0 {
            break;
        }
        if let Ok(s) = core::str::from_utf8(&chunk[..r as usize]) {
            t_putstr(s);
        }
    }
}

// bind_home: spawn the per-user proxy, wait for its /srv/home-<user> post,
// attach it, and mount it at /home/<user>. Returns the session handle (torn down
// at logout) or None on any failure -- a home that cannot be bound is a failed
// login (the boot E2E gates the whole path).
unsafe fn bind_home(
    user: &[u8],
    pid: u32,
    gid: u32,
    supp: &[u32],
    session_account: (u32, u64),
) -> Option<HomeSession> {
    let user_str = core::str::from_utf8(user).ok()?;

    // "/srv/home-<user>" (the proxy's session-namespace service) and the
    // attach aname "ds:<user>" (the Stratum `ds:<name>` child-dataset selector;
    // the dataset NAME = the username, as minted by provision-dek). The same
    // string is the proxy's --datasets-allowed pattern (the I-1 gate).
    let mut listen = String::from("/srv/home-");
    listen.push_str(user_str);
    let mut allowed = String::from("ds:");
    allowed.push_str(user_str);

    // Spawn the proxy AS the user. .perm(MAY_POST_SERVICE) is the one-hop
    // delegation (login holds the bit from joey); .identity stamps the user so
    // the proxy->coordinator SO_PEERCRED is the user; --datasets-allowed scopes
    // the Tattach to users/<user> (the I-1 boundary). stderr is captured for
    // boot-log diagnostics; stdin/stdout inherit login's.
    let mut cmd = Command::new("/bin/stratumd"); // #58: post-pivot /bin bind
    cmd.identity(pid, gid, supp)
        .account(session_account.0, session_account.1)
        // T_CAP_TCB_DIAL (U): the proxy dials the SYSTEM coordinator at
        // COORD_FS_PATH, a TCB byte service. It runs as the USER (below), so
        // identity cannot admit it -- only this capability can, and the user's
        // own shell is spawned without it (SHELL_CAPS). STALK-DESIGN 5.2 / D8.
        .caps(T_CAP_CSPRNG_READ | T_CAP_TCB_DIAL)
        // T_SPAWN_PERM_SEAL ((U) F1/F5): the proxy holds CAP_TCB_DIAL and a live
        // transport to the system coordinator, and it runs as the user -- so the
        // user's own shell is the same principal and the /proc debug surface
        // would admit it on the OWNER axis. Without this the connect gate above
        // is bypassable by attaching to the holder instead of dialling directly.
        .perm(T_SPAWN_PERM_MAY_POST_SERVICE | T_SPAWN_PERM_SEAL)
        .arg("--role")
        .arg("client")
        .arg("--listen")
        .arg(listen.clone())
        .arg("--coordinator-socket")
        .arg(COORD_FS_PATH)
        .arg("--datasets-allowed")
        .arg(allowed.clone())
        .arg("--single-session")
        .stdin(Stdio::Inherit)
        .stdout(Stdio::Inherit)
        .stderr(Stdio::Piped);
    let mut proxy = match cmd.spawn() {
        Ok(c) => c,
        Err(_) => {
            t_putstr("login: home proxy spawn failed\n");
            return None;
        }
    };
    let err_fd = proxy
        .stderr
        .as_ref()
        .map(|f| f.as_raw_fd() as i64)
        .unwrap_or(-1);

    // Wait for the proxy to libsodium-init + dial the coordinator + post
    // /srv/home-<user>, then attach. Between retries, yield the vCPU via a 1 ms
    // torpor timeout (the joey-stratumd pacing: busy-spin starves the proxy's
    // threads under TCG). `pacer` is a never-woken sleep-only sentinel.
    // 3000 * 1 ms = ~3 s outer bound.
    let listen_b = listen.as_bytes();
    let allowed_b = allowed.as_bytes();
    let mut attach_root: i64 = -1;
    let pacer: u32 = 0;
    for _ in 0..3000 {
        let conn = t_open(
            T_WALK_OPEN_FROM_ROOT,
            listen_b.as_ptr(),
            listen_b.len(),
            T_ORDWR,
        );
        if conn >= 0 {
            // attach the proxy's session via the `ds:<user>` child-dataset aname.
            let r = t_attach_9p_srv(conn, allowed_b.as_ptr(), allowed_b.len(), 0, 0);
            let _ = t_close(conn);
            if r >= 0 {
                attach_root = r;
                break;
            }
        }
        drain_proxy_stderr(err_fd);
        if !matches!(proxy.try_wait(), Ok(None)) {
            drain_proxy_stderr(err_fd); // what it said between the two
            t_putstr("login: the home's server ended before the home was there\n");
            return None;
        }
        let _ = t_torpor_wait(&pacer as *const u32, 0, 1000);
    }
    drain_proxy_stderr(err_fd);
    if attach_root < 0 {
        t_putstr("login: home attach failed (proxy never posted /srv/home)\n");
        end_proxy(&mut proxy); // it may wait for its client still
        return None;
    }

    // Mount the attached home at /home/<user>. The mountpoint must exist: mkdir
    // /home then /home/<user> (login runs as SYSTEM and owns the boot-pool root,
    // so these creates are permitted), then graft.
    let home_dir = mkdir_or_open(T_WALK_OPEN_FROM_ROOT, b"home");
    if home_dir < 0 {
        t_putstr("login: /home mkdir failed\n");
        let _ = t_close(attach_root);
        // Closing the attach EOFs the single-session proxy's upstream; reap it so
        // it does not orphan to kproc as a permanent zombie (#828 C-F1). The proxy
        // got its session here (attach_root >= 0), so wait() cannot hang.
        let _ = proxy.wait();
        return None;
    }
    let ud = mkdir_or_open(home_dir, user);
    let _ = t_close(home_dir);
    if ud < 0 {
        t_putstr("login: /home/<user> mkdir failed\n");
        let _ = t_close(attach_root);
        let _ = proxy.wait(); // reap the attached single-session proxy (#828 C-F1)
        return None;
    }
    let _ = t_close(ud);

    let mut mount_path: Vec<u8> = Vec::new();
    mount_path.extend_from_slice(b"/home/");
    mount_path.extend_from_slice(user);
    if t_mount(mount_path.as_ptr(), mount_path.len(), attach_root, T_MREPL) != 0 {
        t_putstr("login: /home/<user> mount failed\n");
        let _ = t_close(attach_root);
        let _ = proxy.wait(); // reap the attached single-session proxy (#828 C-F1)
        return None;
    }

    // Drop login's read end of the proxy stderr pipe now that startup is done:
    // steady-state proxy stderr writes then fail fast (EOF) instead of stalling
    // on a full pipe buffer that nobody drains during the session.
    drain_proxy_stderr(err_fd);
    proxy.stderr = None;

    {
        let mut line: Vec<u8> = Vec::new();
        line.extend_from_slice(b"login: home ");
        line.extend_from_slice(user);
        line.extend_from_slice(b" bound at /home/");
        line.extend_from_slice(user);
        line.push(b'\n');
        if let Ok(s) = core::str::from_utf8(&line) {
            t_putstr(s);
        }
    }

    Some(HomeSession {
        proxy,
        attach_root,
        mount_path,
    })
}

// seed_session_env (Go Stage 6): write the session's ambient environment into
// login's own per-Proc /env device -- open /env O_PATH, walk_create each KEY
// O_WRITE, write the value (the joey go4c-probe pattern). The shell spawned
// below inherits a deep copy (env_clone_into), and every session child
// inherits transitively. The six keys below -- plain, non-secret values.
// PATH mirrors ut's static $path list (/bin authoritative, /goroot/bin last);
// the two are drift-guarded by the go6.exp `which go` leg. Best-effort by
// design: a failure prints one marker and the session proceeds (Go toolchain
// defaults degrade; login itself is unaffected).
unsafe fn seed_session_env(user: &[u8]) {
    let edir = t_open(T_WALK_OPEN_FROM_ROOT, b"/env".as_ptr(), 4, T_OPATH);
    if edir < 0 {
        t_putstr("login: env seed: /env unreachable\n");
        return;
    }
    let mut home_val: Vec<u8> = Vec::with_capacity(6 + user.len());
    home_val.extend_from_slice(b"/home/");
    home_val.extend_from_slice(user);
    // Mirrors the shell's static $path (eval/stmt.rs resolve_command) so `which`
    // and POSIX/Go tools agree with what `ut` runs; drift is a bug. /clade/bin is
    // the Clade C/C++ toolchain (absent when that chunk is off -- a harmless miss).
    // /webkit/bin is the browser. The two /viv entries are the phenotype-BY-LOCATION mounts (git, then the
    // busybox applets): they were the drift this comment warned about -- `git`
    // ran because ut's static list had /viv/bin while `which git` failed because
    // this one did not.
    let path_val: &[u8] = b"/bin:/goroot/bin:/clade/bin:/webkit/bin:/viv/bin:/viv/abin";
    // W1-a (AUX-ROADMAP Stream 0): the shipped Linux git lives at /viv/bin and
    // finds NOTHING without these -- its helpers (git-remote-https,
    // git-upload-pack: the exec closure Design D 13.10.8 requires to sit
    // behind the pheno-mount) resolve through GIT_EXEC_PATH, and the system
    // config (identity, templateDir, sslCAInfo, core.editor=nora, pager) is
    // read only through GIT_CONFIG_SYSTEM. Until now only the container
    // bundles' manifests set them, so an interactive `git clone https://...`
    // from a shell could not exec its transport helper at all.
    // OPENSSL_armcap=0: the shipped git-remote-https (and the static curl)
    // bundle OpenSSL, whose armcap init SIGILL-probes CPU features -- fatal
    // under the phenotype (a snare:ill note is terminal; the 2026-08-25 curl
    // census, wall 1). The container bundles carry this in their manifests;
    // an interactive `git clone https://` from a shell needs it in the
    // session env for exactly the same reason. OpenSSL's own documented
    // override: pure-C crypto paths, no probing.
    // NEVER a credential, token or key here: every session child gets a copy that
    // reads on its own owner axis, and login's seal does not follow a spawn's copy
    // (DEBUG-FS-DESIGN 3.2).
    let pairs: [(&[u8], &[u8]); 6] = [
        (b"HOME", &home_val),
        (b"USER", user),
        (b"PATH", path_val),
        (b"GIT_EXEC_PATH", b"/viv/bin"),
        (b"GIT_CONFIG_SYSTEM", b"/viv/bin/gitconfig"),
        (b"OPENSSL_armcap", b"0"),
    ];
    let mut ok = true;
    for (key, val) in pairs.iter() {
        let kf = t_walk_create(edir, key.as_ptr(), key.len(), T_OWRITE, 0o644);
        if kf < 0 {
            ok = false;
            continue;
        }
        let w = t_write(kf, val.as_ptr(), val.len());
        if w != val.len() as i64 {
            ok = false;
        }
        let _ = t_close(kf);
    }
    let _ = t_close(edir);
    if !ok {
        t_putstr("login: env seed: partial (session env degraded)\n");
    }
}

/// How long a logout waits for the home to be let go of. The programs of the session have
/// ended; the kernel may still be sending the closes of their files.
const HOME_LET_GO: Duration = Duration::from_secs(10);

// unbind_home: logout teardown. Unmount /home/<user> + close login's attach ->
// the proxy's single upstream EOFs -> the proxy returns from serve and exits ->
// reap it. What holds the home past HOME_LET_GO does not hold up the logout: the next
// login and the eviction of the home's key, behind this, wait for nobody.
unsafe fn unbind_home(mut sess: HomeSession) {
    let _ = t_unmount(sess.mount_path.as_ptr(), sess.mount_path.len());
    let _ = t_close(sess.attach_root);
    t_putstr("login: logout: home unmounted; reaping the home proxy\n");
    let since = Instant::now();
    while matches!(sess.proxy.try_wait(), Ok(None)) {
        if since.elapsed() >= HOME_LET_GO {
            // The scenarios take this line for a defect wherever it comes (lib.exp), and the
            // one below for a home that nothing held.
            t_putstr("login: logout: the home is still in use after 10 s; its server is ended\n");
            end_proxy(&mut sess.proxy);
            return;
        }
        let _ = sleep(Duration::from_millis(5));
    }
    t_putstr("login: logout: home proxy reaped\n");
}

// Create the view before authenticating: Corvus itself is charged to this
// session, and neither the boot source nor the factory role goes to children.
unsafe fn private_service_registry(console_place: bool) -> i64 {
    use libthyla_rs::{t_srv_registry_new, SrvRoute};
    const RESIDENT: [&[u8]; 13] = [
        b"corvus",
        b"net",
        b"nocturne",
        b"nocturne-ctl",
        b"lictor",
        b"tapestry",
        b"warp",
        b"stratum-fs",
        b"stratum-ctl",
        b"ptyfs",
        b"diorama",
        b"tapestry-interaction",
        // The line to the Mac (MAC-RUNNER 4.4): newns opens it in the session.
        b"mac",
    ];
    // The console renderer's place channel (HALCYON.md 14.7.2), unless this login would start
    // the session compositor on a successful authentication: on the console its shell is the
    // one the renderer draws. joey's seeded boot logins run theirs on pipes and are routed
    // too: login does not know whether it sits on the console. A session compositor's panes
    // have their own (`halcyon-<user>`), and `view` there must find no console channel to
    // fall back to.
    const CONSOLE_PLACE: &[u8] = b"halcyon";
    let mut routes = [SrvRoute {
        name_len: 0,
        reserved: 0,
        name: [0; 32],
    }; RESIDENT.len() + 1];
    let names = RESIDENT
        .iter()
        .copied()
        .chain(console_place.then_some(CONSOLE_PLACE));
    let count = RESIDENT.len() + usize::from(console_place);
    for (r, name) in routes.iter_mut().zip(names) {
        r.name_len = name.len() as u32;
        r.name[..name.len()].copy_from_slice(name);
    }
    let source = t_open(-1, b"/srv".as_ptr(), 4, T_OPATH);
    if source < 0 {
        return source;
    }
    let root = t_srv_registry_new(source, routes.as_ptr(), count, 0);
    let _ = t_close(source);
    if root < 0 {
        return root;
    }
    let rc = t_mount(b"/srv".as_ptr(), 4, root, T_MREPL);
    let _ = t_close(root);
    rc
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // Secret hygiene (#828 A-F1): login handles the cleartext passphrase + the
    // corvus session token. Forbid core dumps + debug-Spoor attach for this Proc
    // (one-way; matches corvus's startup discipline) so neither secret can leak
    // via a future dump/trace surface. mlockall is intentionally omitted -- it
    // needs CAP_LOCK_PAGES (login holds it only to pass down) and v1.0 has no swap.
    unsafe {
        let _ = t_set_dumpable(0);
        let _ = t_set_traceable(0);
    }
    let consctl_fd = parse_consctl_fd();
    CONSCTL.store(consctl_fd, Ordering::Relaxed);
    // KT-1.5d-1a (HALCYON 14.12): the per-user session compositor. When the
    // device selects the Halcyon session (the /lib/halcyon/session lever),
    // login spawns /bin/halcyond --session AS the user instead of ut on
    // /dev/cons -- a per-user compositor that hosts the session's terminals as
    // kaua-term tiles it spawns as itself (zero identity delegation, I-22
    // clean). Default (absent / any other token) is the proven ut path; the
    // lever gates the in-development session path off the shippable default.
    //
    // --no-session forces the ut path regardless of the lever: joey's seeded
    // boot-test login (do_login_e2e) passes it because that non-interactive
    // login MUST spawn a shell that EXITS so the boot-test completes -- the
    // session halcyond never exits, so a seeded login that entered the session
    // would hang the boot before the interactive getty ever runs. The session
    // is thus reserved for the interactive getty login (which passes no such
    // flag), exactly as the session is an interactive, non-terminating thing.
    let session_halcyon =
        read_session_lever() && !env::args().operands().any(|a| a == b"--no-session");
    // Read before the view is made: which names the view routes depends on what
    // this login will run.
    let registry_rc = unsafe { private_service_registry(!session_halcyon) };
    if registry_rc < 0 {
        no_session("login: private service registry failed\n");
        return 1;
    }
    let mut user: Vec<u8> = Vec::new();
    // With room for a whole line: a vector that moves leaves a copy.
    let mut pass: Vec<u8> = Vec::with_capacity(MAX_LINE);

    // LS-6 (#94-B): cooked + echo for the username read (line editing + visible
    // typing). The first mode-set doubles as the boot-log witness that a
    // non-attached login can drive the INHERITED consctl fd (the #94-B gate drop);
    // the hard regression for the gate is the kernel devdev.cons_gate test.
    if consctl_fd >= 0 {
        if set_console_mode(consctl_fd, MODE_COOKED_ECHO) {
            t_putstr("login: consctl ok (line discipline via inherited fd)\n");
        } else {
            t_putstr("login: consctl unavailable (mode-set rejected)\n");
        }
    }

    let mut console = Console { consctl_fd };
    // Whoever reads that line may type at once: the wait for a screen is over by then.
    let _ = console.screen();
    t_putstr(founding::LOGIN_ASKS);
    let page = GLASS.login(&mut console);
    let named = loop {
        match &page {
            Some(page) => write_out(&page.prompt(0, Ink::Bright, "Thylacine login: ")),
            None => write_out(b"\nThylacine login: "),
        }
        let read = read_line(FD_IN, &mut user);
        // An Enter alone takes nothing away of what the person is still reading on the page.
        if !read || !user.is_empty() || !GLASS.stands(&mut console) {
            break read && !user.is_empty();
        }
    };
    if !named {
        set_console_mode(consctl_fd, MODE_DEFAULT); // restore before exit
        tell(Ink::Wrong, &["login: no username"]);
        return 1;
    }
    // A-5c-c: the `!recover` sentinel enters the passphrase-recovery UX instead
    // of a login -- it resets a user's passphrase from the printed recovery
    // phrase and returns to the getty prompt (no session is created). `!` cannot
    // begin a real corvus username, so this cannot shadow a user.
    if user.as_slice() == RECOVERY_SENTINEL {
        return unsafe { do_recover_flow(consctl_fd) };
    }
    // Mask BEFORE the prompt, never after. A sender that reacts to "password: "
    // -- expect, a paste, a fast typist -- puts bytes on the wire inside any
    // window between the two, and in that window echo is still ON from the
    // username read: the byte is rendered on the trusted path, and then the
    // mode flip discards it (cons_set_mode_cmd starts a fresh canonical line,
    // the TCSAFLUSH discipline), truncating the passphrase to a silent auth
    // failure. Ordering closes both by construction -- there is no window.
    // The username prompt above already had it right; this one did not.
    set_console_mode(consctl_fd, MODE_COOKED_NOECHO); // mask the passphrase (HARD no-echo)
    ask_at(page.as_ref(), 1, "password: ");
    let pw_ok = read_line(FD_IN, &mut pass);
    set_console_mode(consctl_fd, MODE_DEFAULT); // restore for auth + the shell's raw editor
    if page.is_some() {
        GLASS.answered(&mut the_console(), &user);
    }
    if !pw_ok {
        tell(Ink::Wrong, &["login: no passphrase"]);
        // read_line may have partially filled pass before failing; scrub (RW-6 R4-F1).
        unsafe {
            let _ = t_explicit_bzero(pass.as_mut_ptr(), pass.len());
        }
        return 1;
    }

    let conn = connect_corvus();
    if conn < 0 {
        tell(Ink::Wrong, &["login: corvus unavailable"]);
        // This leg never reaches the post-auth scrub below; scrub the cleartext
        // passphrase here too (RW-6 R4-F1 -- the #828 A-F1 "every path" hole).
        unsafe {
            let _ = t_explicit_bzero(pass.as_mut_ptr(), pass.len());
        }
        return 1;
    }

    // Nothing of a passphrase is echoed, so an arrow in it goes unseen.
    let odd = user.contains(&0x1b) || pass.contains(&0x1b);
    let auth_res = unsafe { auth(conn, &user, &pass) };
    // The passphrase is consumed by auth; scrub login's copy on every path (A-F1).
    unsafe {
        let _ = t_explicit_bzero(pass.as_mut_ptr(), pass.len());
    }
    let mut token = match auth_res {
        Ok(t) => t,
        Err(why) => {
            let lines: &[&str] = match why {
                Some(STATUS_UNFOUNDED) => &["login: this system has no owner yet, so nobody can log in"],
                _ if odd => &[
                    "login incorrect",
                    "login: an arrow key, a function key or Alt was pressed in what you typed",
                ],
                _ => &["login incorrect"],
            };
            tell(Ink::Wrong, lines);
            let _ = unsafe { t_close(conn) };
            return 1;
        }
    };

    let (pid, gid) = match unsafe { resolve_name(conn, &user) } {
        Some(x) => x,
        None => {
            tell(Ink::Wrong, &["login: identity resolve failed"]);
            unsafe { session_close(conn, &token) };
            let _ = unsafe { t_close(conn) };
            return 1;
        }
    };
    let supp = unsafe { resolve_supp_gids(conn, pid) };

    // Resolution marker -- emitted via t_putstr (the UART) so it lands in the
    // boot log for the CI E2E to grep AND on the live console (the UART IS the
    // console at v1.0 single-console). Deterministic: "login: <user> uid=N gid=M".
    // (Prompts/errors use write_out(fd 1) -- the tty in the live path; in the
    // seeded E2E fd 1 is the creds read-end so they no-op, which is fine: the
    // CI gate is login's exit code + this marker in the boot log.)
    {
        let mut line: Vec<u8> = Vec::new();
        line.extend_from_slice(b"login: ");
        line.extend_from_slice(&user);
        line.extend_from_slice(b" uid=");
        put_u32(&mut line, pid);
        line.extend_from_slice(b" gid=");
        put_u32(&mut line, gid);
        line.push(b'\n');
        if let Ok(s) = core::str::from_utf8(&line) {
            t_putstr(s);
        }
    }

    // A-5b DEK lifecycle. FATAL: an encrypted home that cannot be provisioned
    // or unlocked is a failed login (pam_mount parity). Because the joey
    // login-E2E gate is login's exit code, making this fatal lets the boot E2E
    // cover the whole DEK path. The /ctl attach is held until logout (the
    // install-dek lease is conn-bound).
    // Why goes to the log (t_putstr), not to fd 1: in the seeded CI path fd 1 is
    // the creds pipe (no console), and these are fatal boot-path diagnostics that
    // must be greppable. The person is told on fd 1 that there is no session.
    let ctl = attach_ctl();
    if ctl < 0 {
        no_session("login: coordinator /ctl unavailable\n");
        unsafe { session_close(conn, &token) };
        let _ = unsafe { t_close(conn) };
        return 1;
    }
    if !unsafe { provision_dek(ctl, pid, gid, &user, &token) } {
        no_session("login: home provisioning failed\n");
        unsafe { dump_ctl_events(ctl) };
        let _ = unsafe { t_close(ctl) };
        unsafe { session_close(conn, &token) };
        let _ = unsafe { t_close(conn) };
        return 1;
    }
    let dsid = match unsafe { resolve_dataset_id(ctl, &user) } {
        Some(id) => id,
        None => {
            no_session("login: home dataset unresolved\n");
            let _ = unsafe { t_close(ctl) };
            unsafe { session_close(conn, &token) };
            let _ = unsafe { t_close(conn) };
            return 1;
        }
    };
    if !unsafe { install_dek(ctl, dsid, &token) } {
        no_session("login: home key install failed\n");
        unsafe { dump_ctl_events(ctl) };
        let _ = unsafe { t_close(ctl) };
        unsafe { session_close(conn, &token) };
        let _ = unsafe { t_close(conn) };
        return 1;
    }
    {
        let mut line: Vec<u8> = Vec::new();
        line.extend_from_slice(b"login: dek ");
        line.extend_from_slice(&user);
        line.extend_from_slice(b" ds=");
        put_u64(&mut line, dsid);
        line.extend_from_slice(b" home provisioned + unlocked\n");
        if let Ok(s) = core::str::from_utf8(&line) {
            t_putstr(s);
        }
    }

    // The session's memory account (SHARED-MEMORY-ACCOUNTING section 13). Everything this
    // session runs is born under it, and this Proc keeps its control, which is why it is
    // made here and not by anything the session runs. Refused only when kernel memory is
    // gone, since login is exempt from the pool, and a session then would be no safer.
    let mut session_incarnation = 0u64;
    let session_account = t_account_child(ACCOUNT_SELF, 0, &mut session_incarnation);
    if session_account < 0 {
        no_session("login: session account failed\n");
        let _ = unsafe { evict_dek(ctl, dsid) };
        let _ = unsafe { t_close(ctl) };
        unsafe { session_close(conn, &token) };
        let _ = unsafe { t_close(conn) };
        return 1;
    }
    let session_account = (session_account as u32, session_incarnation);

    // A-5b: bind the user's encrypted home at /home/<user> BEFORE spawning the
    // shell, so the shell inherits the mount (the kernel deep-copies the mount
    // table on spawn). FATAL: a home that cannot be bound is a failed login.
    let home = match unsafe { bind_home(&user, pid, gid, &supp, session_account) } {
        Some(h) => h,
        None => {
            no_session("login: home bind failed\n");
            unsafe { dump_ctl_events(ctl) };
            let _ = unsafe { evict_dek(ctl, dsid) };
            let _ = unsafe { t_close(ctl) };
            unsafe { session_close(conn, &token) };
            let _ = unsafe { t_close(conn) };
            return 1;
        }
    };

    // Go Stage 6: seed the session's ambient environment into login's own
    // per-Proc /env BEFORE spawning the shell -- the Unix login(1) role. The
    // shell and every session child inherit a deep copy (env_clone_into).
    // Values only, never a secret (the corvus token / DEK lease must NEVER
    // enter /env -- it is readable by every descendant). Best-effort: a
    // failed seed prints a marker and degrades toolchain defaults (Go derives
    // GOCACHE/GOPATH/GOENV from $HOME), never the login.
    unsafe { seed_session_env(&user) };

    // cfg-2b (AURORA-CONFIG.md section 3.2): push the per-user renderer
    // config at session start. aurora-push reads $HOME/lib/aurora (from the
    // /env just seeded -- the child inherits a deep copy) and emits the
    // in-band settings OSC on fd 1 (the console -> the drain -> aurora),
    // ALWAYS reset-first, so every session starts at system defaults + the
    // user's overrides and a stale prior-session push dies here. Runs AS THE
    // USER (the home is user-owned 0700; login-as-SYSTEM would be perm
    // denied -- no ambient authority, I-22). Best-effort + reaped: a missing
    // tool/file or a failed spawn degrades to the system defaults, never the
    // login. Session-scoped by scripture: aurora applies without persisting.
    {
        let mut push_cmd = Command::new("/bin/aurora-push");
        push_cmd
            .identity(pid, gid, &supp)
            .account(session_account.0, session_account.1)
            .caps(0)
            // It has the console and the home, and no login session's number, so no logout
            // would end what another program of the user's made of it with a debugger.
            .perm(T_SPAWN_PERM_SEAL)
            .stdin(Stdio::Inherit)
            .stdout(Stdio::Inherit)
            .stderr(Stdio::Inherit);
        if let Ok(mut c) = push_cmd.spawn() {
            let _ = c.wait();
        }
    }

    // Spawn the shell AS the user. fd 0/1/2 inherit login's (the tty), so the
    // shell reads + writes the same console. The shell gets the user's identity
    // (SPAWN_IDENTITY_SET) but NOT CAP_SET_IDENTITY. It inherits the /home/<user>
    // bind established above. LS-5 (P1): confer CONSOLE_OWNER so the kernel makes
    // `ut` the g_console_owner -- the Proc that receives the `interrupt` note on
    // Ctrl-C. login holds the session factory's role (SESSION_REGISTRY, from joey),
    // which is the gate for CONSOLE_OWNER; the owner bit never confers console-attach
    // (I-27 untouched).
    //
    // The shell starts through newns (vote M13): the spawn below makes the Proc newns, with all of
    // the shell's identity, caps, perms and descriptors, and newns execs ut in place once it has
    // mounted /mnt/mac. exec keeps the perm bits, the console owner (the Proc) and every spawned
    // descriptor (none is close-on-exec), so ut holds what it held when login spawned it.
    // A failure to make the mount point is newns's to report, and only where there is a line.
    unsafe { make_mount_point(b"mnt", b"mac") };
    let mut shell_cmd = Command::new(NEWNS);
    shell_cmd
        .arg(SHELL)
        .identity(pid, gid, &supp)
        .account(session_account.0, session_account.1)
        .caps(SHELL_CAPS)
        // CONSOLE_OWNER: the shell receives Ctrl-C (LS-5). SESSION_HANGUP
        // (arm-6): the shell is the login session leader -- on its exit (logout)
        // the kernel terminates the rest of its session, so no orphaned job
        // keeps the per-user encrypted home mounted and login's home-proxy
        // teardown does not deadlock (IDENTITY-DESIGN §9.9.1).
        .perm(T_SPAWN_PERM_CONSOLE_OWNER | T_SPAWN_PERM_SESSION_HANGUP)
        .stdin(Stdio::Inherit)
        .stdout(Stdio::Inherit)
        .stderr(Stdio::Inherit);
    // #113: tell the shell its home (there is no kernel envp for $HOME). The
    // shell sets $home -- which `cd` with no argument and the prompt's ~ resolve
    // -- and chdirs into /home/<user> at startup, the same path bound above.
    let mut home_path: Vec<u8> = Vec::with_capacity(6 + user.len());
    home_path.extend_from_slice(b"/home/");
    home_path.extend_from_slice(&user);
    if let Ok(h) = core::str::from_utf8(&home_path) {
        shell_cmd.arg("--home").arg(h);
    }
    // #94-B-b: forward the inherited /dev/consctl fd to the session shell so the
    // shell -- not login -- owns the console line discipline (the controlling-
    // terminal termios) for the session. It lands at the child's fd 3 (the first
    // inherited slot after the 3 stdio slots); ut is told its number via
    // --consctl-fd. Neither login nor ut is console-attached -- consctl I/O is
    // ungated (#94-B-a), the attach/SAK gate (I-27) untouched; ut holds it
    // privately (it never re-forwards it to a user child).
    if consctl_fd >= 0 {
        shell_cmd
            .inherit_fd(consctl_fd as i32)
            .arg("--consctl-fd")
            .arg("3");
    }
    // Nothing of a page stands beside what a session shows, nor under it: the prompts would look
    // alive when it goes.
    GLASS.clear(&mut the_console());
    let mut child = if session_halcyon {
        // The per-user compositor: identity ONLY -- no CONSOLE_OWNER (the
        // Ctrl-C axis is each tile's pts fg pgrp, not the /dev/cons owner), no
        // consctl fd (it is not the console renderer), and the SHELL's cap mask
        // (connecting to tapestryd + spawning same-identity children is
        // ungated). The mask is load-bearing: the Command default inherits
        // every cap, and login holds CAP_SET_IDENTITY -- unmasked, every
        // program in every tile could spawn as any principal. Its exit IS
        // logout, exactly as the shell's is.
        let mut hal = Command::new(NEWNS);
        hal.arg("/bin/halcyond")
            .arg("--session")
            .identity(pid, gid, &supp)
            .account(session_account.0, session_account.1)
            .caps(SHELL_CAPS)
            // SESSION_HANGUP (arm-6): halcyond is the graphical login session
            // leader ("its exit IS logout"), so it takes the same session
            // reclamation as the ut path -- on its exit the kernel terminates
            // the rest of the session, closing the same home-proxy deadlock in
            // the graphical path (IDENTITY-DESIGN §9.9.1).
            // MAY_POST_SERVICE (I-47, HALCYON 14.7.2): the one-hop delegation
            // (login holds the bit from joey, as it grants the home proxy) that
            // lets the session compositor post its per-user inline-media service
            // /srv/halcyon-<user>. A fork-grantable perm, never an elevation.
            // SEAL: and because of that perm, not despite it. A perm is authority
            // the I-39 cover rule CANNOT SEE -- cover compares the caps word, and
            // these bits live in proc_flags. halcyond runs AS the user with the
            // SHELL's exact cap mask, and it masks its own tile children with
            // !CAP_SET_IDENTITY, which spawn intersects against the parent's caps
            // -- so a tile program's caps equal the compositor's EXACTLY and cover
            // admits it. Unsealed, any tile could debug-attach halcyond and take
            // the posting bit granted just above (impersonating
            // /srv/halcyon-<user>), the hangup, and every other tile's surface
            // share. This is the checklist the capability model already states:
            // granting a bit to a process that shares a principal with an attacker
            // grants it to the attacker unless something stops the attacker driving
            // that process, so the bit and the seal are ONE step, not two. The home
            // proxy above takes it for the same reason with CAP_TCB_DIAL.
            .perm(T_SPAWN_PERM_SESSION_HANGUP | T_SPAWN_PERM_MAY_POST_SERVICE
                  | T_SPAWN_PERM_SEAL)
            .stdin(Stdio::Inherit)
            .stdout(Stdio::Inherit)
            .stderr(Stdio::Inherit);
        if let Ok(h) = core::str::from_utf8(&home_path) {
            hal.arg("--home").arg(h);
        }
        match hal.spawn() {
            Ok(c) => {
                t_putstr("login: session compositor (halcyond) spawned\n");
                c
            }
            Err(_) => {
                tell(Ink::Wrong, &["login: session halcyond spawn failed"]);
                unsafe { unbind_home(home) };
                let _ = unsafe { evict_dek(ctl, dsid) };
                let _ = unsafe { t_close(ctl) };
                unsafe { session_close(conn, &token) };
                let _ = unsafe { t_close(conn) };
                return 1;
            }
        }
    } else {
        match shell_cmd.spawn() {
            Ok(c) => c,
            Err(_) => {
                tell(Ink::Wrong, &["login: shell spawn failed"]);
                unsafe { unbind_home(home) };
                let _ = unsafe { evict_dek(ctl, dsid) };
                let _ = unsafe { t_close(ctl) };
                unsafe { session_close(conn, &token) };
                let _ = unsafe { t_close(conn) };
                return 1;
            }
        }
    };

    // Session leader: wait the shell/compositor. For the ut path an exit IS
    // logout regardless of status. For the session path a CLEAN logout (the user
    // closed the last tile) returns 0, but a compositor that never came up (no
    // tapestryd -- e.g. a console-mode boot of a session-lever image) or that
    // died mid-session returns non-zero (halcyond session::run: connect-fail /
    // compositor-gone -> 1; clean last-tile logout -> 0).
    let session_status = child.wait();
    clear_after_a_session();
    // The logout's steps SAY themselves: a stall between here and the
    // getty's next prompt has no other witness (the console shows nothing
    // until login exits), and the home proxy's reap below can take HOME_LET_GO.
    match &session_status {
        Ok(st) => {
            let mut m = String::from("login: session ended (code ");
            {
                use core::fmt::Write as _;
                let _ = write!(&mut m, "{})\n", st.raw());
            }
            t_putstr(&m);
        }
        Err(_) => {
            t_putstr("login: session wait failed\n");
        }
    }

    // FALLBACK -- the console-lockout fix. The lever is on but halcyond exited
    // with failure. Without a fallback, login returns and joey's getty respawns
    // it, which re-runs halcyond -> the same failure -> an endless login loop
    // that locks the user out of a session-lever image whenever the compositor
    // cannot come up (console-mode, a headless box, a GPU that never binds).
    // Degrade to the proven console shell -- the default (no-lever) image's exact
    // path, already built above as `shell_cmd` with CONSOLE_OWNER + the consctl
    // fd + --home + the user identity, and inheriting the same /home/<user> bind.
    // A clean logout (status 0) skips this and returns to the getty prompt,
    // unchanged. A wait() error (could not reap) counts as a failed session.
    let session_failed = match &session_status {
        Ok(st) => !st.success(),
        Err(_) => true,
    };
    let mut told = false;
    // A shutdown ends the session too. Nobody is to be told of a text session then: none can start.
    if session_halcyon && session_failed && !machine_is_closing() {
        t_putstr("login: session compositor unavailable -- console shell fallback\n");
        write_out(b"login: the graphical session has ended; this is a text session\n");
        match shell_cmd.spawn() {
            Ok(mut sh) => {
                let _ = sh.wait();
                clear_after_a_session();
            }
            Err(_) => {
                t_putstr("login: fallback console shell spawn failed\n");
                told = true;
                tell(Ink::Wrong, &["login: the text session could not be started; log in again"]);
            }
        }
    }

    // Logout: tear down the home (unmount /home/<user> + close the attach -> the
    // single-session proxy's upstream EOFs -> the proxy exits -> reap it), then
    // evict the session DEK (the conn-bound lease; conn-destroy would also
    // auto-evict, but explicit eviction zeroes promptly), drop the /ctl attach,
    // close the corvus session (zeroes the keypair) + drop the conn.
    unsafe { unbind_home(home) };
    // The kernel ends the session's other programs behind their leader. Now that nothing holds the
    // home they are gone, and what the last of them may still have written goes from the screen too.
    if !told {
        clear_after_a_session();
    }
    let evicted = unsafe { evict_dek(ctl, dsid) };
    if !evicted {
        unsafe { dump_ctl_events(ctl) };
    }
    let _ = unsafe { t_close(ctl) };
    t_putstr(if evicted {
        "login: logout: dek evicted\n"
    } else {
        "login: logout: dek NOT evicted: the file server tries again on its own\n"
    });
    unsafe { session_close(conn, &token) };
    let _ = unsafe { t_close(conn) };
    t_putstr("login: logout: session closed\n");
    // Scrub the session token (#828 A-F1); it is dead once the session is closed.
    unsafe {
        let _ = t_explicit_bzero(token.as_mut_ptr(), token.len());
    }
    0
}
