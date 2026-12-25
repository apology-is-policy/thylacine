// kaua::query -- the terminal's size, at launch and after a resize, partly
// audit-bearing.
//
// The rule is ARCH 23.5.3's: read the file that holds the size of the terminal
// on fd 0 (`read_winsize`), and ask the terminal only when it has none, as on a
// serial console. The question is the standard ANSI Cursor-Position
// Report round-trip: write `ESC[s ESC[9999;9999H ESC[6n` to fd 1 (save cursor,
// park it at a far corner -- the terminal clamps to the bottom-right -- then
// ask for its position), read the reply `ESC[<rows>;<cols>R` from fd 0, restore
// the cursor. The clamped position IS the screen size. A caller (nora) uses it
// to size the viewport, falling back to a fixed default on no reply.
//
// SPLIT: `parse_cpr`/`parse_cpr_at` are pure (byte-slice parsers) and
// host-tested; only the fd-0/fd-1 I/O (`terminal_size`) needs libthyla-rs and is
// backend-gated.
//
// CAPABILITY DISCIPLINE (KAUA.md 3.5 / 5; I-27): like kaua::term + kaua::source
// this touches ONLY fd 0 (read; on a pts, its ready sibling for the readiness
// wait) and fd 1 (write) -- never the line discipline
// (consctl), never console-attach. `read_winsize` also opens the file that holds
// the terminal's size, for one read. A pts's is its ctl, which every program on
// that terminal may open and whose modes a read leaves alone; the console's is
// /dev/winsize, not consctl. The probe is a bounded request/reply, not a
// steady-state input path: it is the launch handshake the binary runs ONCE,
// before the PollSource loop, with the console already raw (the caller's job).
//
// LOSSLESS (the #117-audit F2 fix): every byte read from fd 0 that is NOT part
// of the CPR reply -- a keystroke the user typed during the launch window -- is
// returned in `ProbeResult.pending` and fed to the steady-state PollSource
// (`PollSource::with_probe`), so type-ahead at launch is preserved, not
// dropped. The read also STOPS at the `R` terminator, so any byte arriving after
// the reply stays in the kernel ring for the PollSource. Nothing is lost.
//
// BOUNDED (the #117-audit F1 fix, hardened for HVF): a TOTAL deadline bounds the
// probe -- it polls the REMAINING budget for each byte, so a slow/dribbled reply
// (the HVF serial round-trip; the ring empties BETWEEN reply bytes, not a
// one-drain delivery) is still assembled within `timeout_ms`, while a dribbling
// peer cannot multiply the budget by CPR_BUF_CAP (the TOTAL wait is
// <= timeout_ms regardless of byte cadence). The earlier first-poll-then-Zero
// assumed one-drain delivery (true for the local console, KAUA.md 3.5) and gave
// up the instant the ring went empty mid-reply under HVF -- fallback size + a
// late reply leaking into the steady state (bug_nora_hvf_cpr_handshake). A reply
// slower than the whole budget falls back here, but the steady-state parser
// recognizes a LATER CPR as a resize (the backstop), so the size still arrives
// and never mis-keys. The staging buffer is a fixed `[u8; 32]`; the poll + read
// are #811 death-interruptible.

/// Largest reply we stage before giving up. A CPR reply is `ESC[` + <=5 rows
/// digits + `;` + <=5 cols digits + `R` = at most 14 bytes; 32 tolerates minor
/// leading noise (a stray sequence or a type-ahead keystroke) and bounds the
/// read. Only `read_cpr` consumes it, so it is backend-gated like that path.
#[cfg(feature = "backend")]
const CPR_BUF_CAP: usize = 32;

/// Parse a Cursor-Position-Report `ESC[<rows>;<cols>R` out of `buf`, returning
/// `(cols, rows)` = `(width, height)`. Tolerates bytes before the `ESC` (scans
/// for the first well-formed report) and after the `R`. `None` if no
/// well-formed, non-zero report is found.
pub fn parse_cpr(buf: &[u8]) -> Option<(u16, u16)> {
    parse_cpr_at(buf).map(|(cols, rows, _)| (cols, rows))
}

/// Like `parse_cpr` but also returns the byte index of the matched report's
/// `ESC` -- so the caller can split the bytes BEFORE the report (type-ahead
/// keystrokes) from the report itself. `(cols, rows, esc_index)`.
pub fn parse_cpr_at(buf: &[u8]) -> Option<(u16, u16, usize)> {
    let mut i = 0;
    while i + 1 < buf.len() {
        if buf[i] == 0x1b && buf[i + 1] == b'[' {
            if let Some((cols, rows)) = parse_cpr_body(&buf[i + 2..]) {
                return Some((cols, rows, i));
            }
        }
        i += 1;
    }
    None
}

/// Parse `<rows>;<cols>R` (the CSI body after `ESC[`). `(cols, rows)` on
/// success.
fn parse_cpr_body(s: &[u8]) -> Option<(u16, u16)> {
    let mut idx = 0;
    let rows = parse_num(s, &mut idx)?;
    if s.get(idx) != Some(&b';') {
        return None;
    }
    idx += 1;
    let cols = parse_num(s, &mut idx)?;
    if s.get(idx) != Some(&b'R') {
        return None;
    }
    // A key typed at launch is not the answer (F3 with a modifier has its shape).
    if rows == 0 || cols == 0 || crate::input::is_modified_f3(&s[..idx]) {
        return None;
    }
    Some((cols, rows))
}

/// Parse a run of ASCII digits at `*idx`, advancing it. `None` if no digit is
/// present. The value saturates at `u16::MAX` (the caller clamps to a sane
/// viewport bound) so a long digit run can never overflow.
fn parse_num(s: &[u8], idx: &mut usize) -> Option<u16> {
    let start = *idx;
    let mut n: u32 = 0;
    while let Some(&c) = s.get(*idx) {
        if c.is_ascii_digit() {
            n = n.saturating_mul(10).saturating_add((c - b'0') as u32);
            if n > u16::MAX as u32 {
                n = u16::MAX as u32;
            }
            *idx += 1;
        } else {
            break;
        }
    }
    if *idx == start {
        return None;
    }
    Some(n as u16)
}

/// The result of a size probe: the parsed size (or `None` to fall back) plus any
/// bytes read from fd 0 that were NOT part of the reply (type-ahead keystrokes
/// the caller must feed to the steady-state reader -- `PollSource::with_probe`
/// -- so they are not lost), and, on a pts, the ready fd the probe polled, which
/// the source keeps rather than opening another.
#[cfg(feature = "backend")]
pub struct ProbeResult {
    pub size: Option<(u16, u16)>,
    pub pending: alloc::vec::Vec<u8>,
    pub(crate) ready: Option<crate::source::ReadyFd>,
}

/// The terminal's size at launch: from its file, else via a CPR round-trip,
/// waiting up to `timeout_ms` in all for the reply (see the module header).
/// Returns `(cols, rows)` (or `None` on timeout / EOF / a malformed reply -- the
/// caller then uses a fixed default) plus any pre-reply type-ahead bytes. With a
/// file nothing is written and nothing read, so no answer is left to come late.
///
/// Must be called with the console already in raw mode (the caller's job) and
/// before entering the alternate screen; the cursor is saved/restored so the
/// visible screen is undisturbed.
#[cfg(feature = "backend")]
pub fn terminal_size(timeout_ms: u32) -> ProbeResult {
    use crate::encode::{PARK_CURSOR_FAR, REQUEST_CURSOR_POS, RESTORE_CURSOR, SAVE_CURSOR};
    use libthyla_rs::io::{stdout, Write};

    // On a pts slave the data fd polls as always readable (kernel/dev9p_poll.c),
    // so a read would wait for a reply or a key past the deadline: the probe
    // polls the ready sibling, as kaua::source does, and hands it on.
    let ready = crate::source::pts_ready_fd();
    if let Some(size) = read_winsize() {
        return ProbeResult {
            size: Some(size),
            pending: alloc::vec::Vec::new(),
            ready,
        };
    }
    let mut out = stdout();
    // Save the cursor, park it far (clamps to the bottom-right), request its
    // position. The restore runs after, on every path.
    let sent = out.write_all(SAVE_CURSOR).is_ok()
        && out.write_all(PARK_CURSOR_FAR).is_ok()
        && out.write_all(REQUEST_CURSOR_POS).is_ok()
        && out.flush().is_ok();
    let (size, pending) = if sent {
        read_cpr(timeout_ms, ready.as_ref().map(|r| r.raw()))
    } else {
        (None, alloc::vec::Vec::new())
    };
    let _ = out.write_all(RESTORE_CURSOR);
    let _ = out.flush();
    ProbeResult {
        size,
        pending,
        ready,
    }
}

/// The size of the terminal on fd 0, read from the file that holds it: what a
/// `tty:winch` consumer asks (#55). A pts's is in its own `/dev/pts/<n>ctl`,
/// where whoever hosts the terminal writes it before the note goes out
/// (PTY-DESIGN 5, HALCYON 14.6: a Halcyon tile's kaua-term). `/dev/winsize` is
/// the CONSOLE's grid and says nothing about a pts (ARCH 23.5.3).
///
/// `None` when the file is unreachable (a narrow namespace, or a ptyfs whose fid
/// table is full), malformed or UNSET (`winsize 0 0`: a serial console, whose
/// host terminal owns the geometry). Then ask the terminal: `terminal_size` at
/// launch, `request_resize_probe()` after a `tty:winch`, whose answer the
/// PollSource delivers as `Event::Resize`. A serial console raises no
/// `tty:winch`, so there the launch question is the only one.
#[cfg(feature = "backend")]
pub fn read_winsize() -> Option<(u16, u16)> {
    use libthyla_rs::fs::File;
    use libthyla_rs::io::Read;

    // Opened for the one read and closed again: ptyfs counts on that.
    let mut f = match crate::source::pts_slave_n() {
        Some(n) => File::open(alloc::format!("/dev/pts/{}ctl", n).as_str()),
        None => File::open("/dev/winsize"),
    }
    .ok()?;
    let mut buf = [0u8; 128];
    let n = f.read(&mut buf).ok()?;
    parse_winsize(&buf[..n])
}

/// `(cols, rows)` out of `winsize <cols> <rows>\n`, which is the whole of
/// `/dev/winsize` and the end of a pts ctl's line. `None` for anything that is
/// not two decimals in 1..=65535: a size nobody has set is `0 0`.
pub fn parse_winsize(s: &[u8]) -> Option<(u16, u16)> {
    let tag = b"winsize ";
    let at = s.windows(tag.len()).position(|w| w == tag)?;
    let mut fields = s[at + tag.len()..].split(|&b| b == b' ' || b == b'\n');
    let mut next = || -> Option<u16> {
        let f = core::str::from_utf8(fields.next()?).ok()?;
        if !f.bytes().all(|b| b.is_ascii_digit()) {
            return None;
        }
        f.parse().ok().filter(|&n: &u16| n != 0)
    };
    Some((next()?, next()?))
}

/// #55: emit the CPR re-probe REQUEST only (save + park-far + `[6n` +
/// restore) without reading the reply — the steady-state path of a pts whose
/// size file will not open: the
/// reply arrives on fd 0 where the PollSource's unsolicited-CPR backstop
/// parses it into `Event::Resize` (input.rs: a CPR never surfaces as a
/// key). Used on `tty:winch` when `read_winsize` answers `None`. Single-threaded
/// callers only — the park/restore pair must not interleave with a concurrent
/// frame emit — and only while this program reads fd 0: the answer goes to
/// whoever reads there next.
#[cfg(feature = "backend")]
pub fn request_resize_probe() {
    use crate::encode::{PARK_CURSOR_FAR, REQUEST_CURSOR_POS, RESTORE_CURSOR, SAVE_CURSOR};
    use libthyla_rs::io::{stdout, Write};

    let mut out = stdout();
    let _ = out.write_all(SAVE_CURSOR);
    let _ = out.write_all(PARK_CURSOR_FAR);
    let _ = out.write_all(REQUEST_CURSOR_POS);
    let _ = out.write_all(RESTORE_CURSOR);
    let _ = out.flush();
}

/// Read the CPR reply from fd 0. Polls the remaining budget before each byte,
/// so a read never blocks and the whole wait is at most `timeout_ms`; on a pts
/// the poll is of `ready`, the ready sibling. Stops at the `R` terminator
/// (post-reply bytes stay in the kernel ring for PollSource). Returns the parsed
/// size plus any pre-reply bytes (F2: type-ahead is preserved, not dropped).
/// Drains on `readable` even if HUP is co-reported (F3).
#[cfg(feature = "backend")]
fn read_cpr(timeout_ms: u32, ready: Option<i32>) -> (Option<(u16, u16)>, alloc::vec::Vec<u8>) {
    use libthyla_rs::err::Error;
    use libthyla_rs::io::stdin;
    use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
    use libthyla_rs::time::{Duration, Instant};

    let mut poll = PollSet::new();
    let mut inp = stdin();
    let rfd = match ready {
        Some(fd) => {
            poll.add_raw(fd, PollEvents::READ);
            fd
        }
        None => {
            poll.add(&inp, PollEvents::READ);
            0
        }
    };

    let mut buf = [0u8; CPR_BUF_CAP];
    let mut len = 0usize;
    // A TOTAL deadline, not a first-byte timeout (the #117-F1 fix, hardened for
    // HVF): poll the REMAINING budget for EACH byte. Under a hypervisor the
    // serial round-trip (fd 1 -> HVF serial -> host TTY -> fd 0) is slow and
    // DRIBBLED -- the kernel ring is momentarily empty BETWEEN reply bytes, not
    // a one-drain delivery -- so the old first-poll-then-Zero gave up the instant
    // the ring went empty mid-reply (-> fallback size + a late reply leaking into
    // the steady state as phantom keys; bug_nora_hvf_cpr_handshake). The deadline
    // keeps polling within the budget so a dribbled reply is assembled, while the
    // F1 anti-dribble bound still holds: the TOTAL wait is <= timeout_ms
    // regardless of byte cadence (a slow peer cannot multiply the budget by
    // CPR_BUF_CAP). The loop bound == the buffer bound, so each `buf[len]` write
    // is in range and a reply with no `R` falls through to the None return.
    let start = Instant::now();
    let budget = Duration::from_millis(timeout_ms as u64);
    while len < CPR_BUF_CAP {
        let elapsed = start.elapsed();
        if elapsed >= budget {
            break; // the total budget is spent
        }
        let remaining_ms = (budget - elapsed).as_millis().min(u32::MAX as u128) as u32;
        let mut readable = false;
        match poll.poll(PollTimeout::Millis(remaining_ms.max(1))) {
            Ok(results) => {
                for ev in results {
                    if ev.fd == rfd && ev.is_readable() {
                        readable = true;
                    }
                }
            }
            Err(_) => break,
        }
        // Not readable: the remaining budget elapsed with no further byte (no
        // reply / a bare HUP) -> stop. Reading on `readable` even when HUP is
        // co-reported (F3) drains a fully-buffered reply before honoring a HUP.
        if !readable {
            break;
        }
        match crate::source::take_byte(&mut inp, ready.is_some()) {
            Ok(None) => break, // EOF
            // Another job had the byte: started behind the shell, this program was
            // stopped by the read, and it is gone after `fg`.
            Err(Error::WouldBlock) => {}
            Ok(Some(b)) => {
                buf[len] = b;
                len += 1;
                if b == b'R' {
                    if let Some((cols, rows, esc)) = parse_cpr_at(&buf[..len]) {
                        // The bytes before the report are type-ahead.
                        return (Some((cols, rows)), buf[..esc].to_vec());
                    }
                    // An 'R' that does not complete a CPR (a stray keystroke):
                    // keep reading for the real reply within the budget.
                }
            }
            Err(_) => break,
        }
    }
    // No usable reply: every byte read is type-ahead to preserve. The
    // steady-state parser also recognizes a LATER CPR as a resize (the backstop),
    // so even a reply slower than the whole budget still fixes the size + never
    // mis-keys (bug_nora_hvf_cpr_handshake).
    (None, buf[..len].to_vec())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_a_well_formed_report() {
        // ESC[<rows>;<cols>R -> (cols, rows).
        assert_eq!(parse_cpr(b"\x1b[24;80R"), Some((80, 24)));
        assert_eq!(parse_cpr(b"\x1b[50;200R"), Some((200, 50)));
        assert_eq!(parse_cpr(b"\x1b[1;1R"), Some((1, 1)));
        // Shift+F3 in front of the answer.
        assert_eq!(parse_cpr_at(b"\x1b[1;2R\x1b[24;80R"), Some((80, 24, 6)));
    }

    #[test]
    fn a_size_is_read_from_the_consoles_file_and_from_a_ptss() {
        assert_eq!(parse_winsize(b"winsize 128 36\n"), Some((128, 36)));
        // A pts ctl has the line's modes in front (ptyfs, ctl_render).
        assert_eq!(
            parse_winsize(b"-icanon -echo -isig -icrnl -onlcr winsize 65535 1\n"),
            Some((65535, 1))
        );
        // Unset, one half unset, cut off, too large, signed, nothing at all.
        for s in [
            &b"winsize 0 0\n"[..],
            b"winsize 80 0\n",
            b"winsize 80",
            b"winsize 80 ",
            b"winsize 65536 24\n",
            b"winsize +80 24\n",
            b"winsize  80 24\n",
            b"+icanon +echo\n",
            b"",
        ] {
            assert_eq!(parse_winsize(s), None);
        }
    }

    #[test]
    fn tolerates_leading_noise_and_trailing_bytes() {
        // A stray byte before the ESC; junk after the R is ignored (the caller
        // stops reading at R, but the parser must also not choke on it).
        assert_eq!(parse_cpr(b"x\x1b[40;132R"), Some((132, 40)));
        assert_eq!(parse_cpr(b"\x1b[24;80Rabc"), Some((80, 24)));
    }

    #[test]
    fn skips_a_non_cpr_csi_before_the_report() {
        // A DEC private-mode set then the real CPR: the first ESC[ body fails to
        // parse (no leading digit), the scan finds the second.
        assert_eq!(parse_cpr(b"\x1b[?1h\x1b[10;20R"), Some((20, 10)));
    }

    #[test]
    fn rejects_malformed_reports() {
        assert_eq!(parse_cpr(b""), None);
        assert_eq!(parse_cpr(b"\x1b["), None);
        assert_eq!(parse_cpr(b"\x1b[24;80"), None); // no terminator
        assert_eq!(parse_cpr(b"\x1b[2480R"), None); // no separator
        assert_eq!(parse_cpr(b"\x1b[;80R"), None); // missing rows
        assert_eq!(parse_cpr(b"\x1b[24;R"), None); // missing cols
        assert_eq!(parse_cpr(b"\x1b[0;0R"), None); // zero size
    }

    #[test]
    fn clamps_absurd_values_to_u16_max() {
        // A digit flood cannot overflow; it saturates (the caller bounds it
        // further to a sane viewport).
        assert_eq!(parse_cpr(b"\x1b[99999;99999R"), Some((65535, 65535)));
    }

    #[test]
    fn parse_cpr_at_reports_the_report_offset() {
        // The esc index lets the reader split pre-reply type-ahead (F2). With no
        // leading bytes the report starts at 0; with a typed 'i' before it, at 1.
        assert_eq!(parse_cpr_at(b"\x1b[24;80R"), Some((80, 24, 0)));
        assert_eq!(parse_cpr_at(b"i\x1b[24;80R"), Some((80, 24, 1)));
        // -> the caller takes buf[..1] = "i" as pending type-ahead.
        assert_eq!(parse_cpr_at(b"abc\x1b[5;5R"), Some((5, 5, 3)));
    }
}
