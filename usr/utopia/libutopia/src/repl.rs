// libutopia::repl -- the read-parse-eval main loop (U-6g).
//
// === Position in the U-* arc ===
//
// U-6g is the "poll() main loop + line-editor integration" step from the
// U-6 sketch (eval/mod.rs) + UTOPIA-SHELL-DESIGN.md section 10.1. It glues
// the three earlier U-* halves into a working REPL:
//
//   U-4 line editor  --(bytes -> EditorAction)-->  this loop
//   U-5 parser       <--(accepted line)-----------  eval_source
//   U-6 evaluator    <--(parsed Script)-----------  eval_source
//
// The `ut` binary owns the actual fd-0 read (and the single-fd poll()); this
// module is the fd-agnostic core so it is testable against in-memory byte
// streams (the boot probe + host cfg(test)).
//
// === Scope boundary (binding -- do not smear later chunks in here) ===
//
//   U-6g (HERE): the read-parse-eval cycle. Feed input bytes to the line
//     editor; evaluate accepted lines via eval::eval_source; render the
//     prompt + echo + completions to the output sink; exit on Ctrl-D /
//     `exit` / input EOF. `Env::interactive == true` (scripture 8.9: at the
//     interactive prompt a non-zero $status does NOT end the session; the
//     fail-fast model is for scripts).
//
//   U-7 (later): the MULTI-FD poll() across the per-child + per-shell notes
//     fds for job control (Ctrl-C/Ctrl-Z, `&`, jobs/fg/bg, `on note` /
//     `mask note`). Per UTOPIA-SHELL-DESIGN.md section 10.2 the Ctrl-C path
//     is predicated on PTY line discipline routing `snare:int` to the notes
//     fd; that fd is what the U-7 loop adds to the poll set. At U-6g the
//     loop reads a single input fd.
//
//   U-PTY (later): the pollable line-discipline substrate -- a real `.poll`
//     hook on the slave + termios (raw/cooked, ECHO, ISIG) + per-Proc fd
//     0/1/2 inheritance. At v1.0 `/dev/cons` is a blocking-read-only Dev
//     with NO `.poll` hook (cons.c), so the `ut` loop blocks in read(); the
//     single-fd poll() there is the U-7 seam, not a load-bearing wait.
//
// === Why fd-agnostic ===
//
// `Repl::feed` consumes an already-read byte chunk and writes its rendering
// to an injected `io::Write` sink, returning `Some(exit_code)` when the
// session should end. The `ut` binary passes `io::stdout()`; `u-repl-test`
// (and the host cfg(test) below) pass a `Vec<u8>` sink and assert on the
// resulting Env state + the return value. Evaluation OUTPUT (echo, external
// command stdout) does NOT flow through the sink -- it goes to fd 1 from the
// builtin / spawned child directly; on a real terminal `out` IS fd 1 so the
// rendering and the eval output interleave correctly.

use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec::Vec;

use libthyla_rs::io::Read as IoRead;
use libthyla_rs::io::Write as IoWrite;
use libthyla_rs::t_putstr;

use crate::ansi;
use crate::completion::ShellCompletionSource;
use crate::eval::{builtin, deliver_pending_notes, eval_source, Env, EvalError, Value};
use crate::line_editor::{EditorAction, LineEditor, PasteRefused};
use crate::palette::{PromptRoles, Role};

/// H-1c: render an exit code decimal into a stack buffer (no_std, no alloc
/// on the hot path -- the mark fires once per command).
fn fmt_exit(buf: &mut [u8; 24], v: i64) -> &str {
    let mut i = buf.len();
    let neg = v < 0;
    let mut u = v.unsigned_abs();
    loop {
        i -= 1;
        buf[i] = b'0' + (u % 10) as u8;
        u /= 10;
        if u == 0 {
            break;
        }
    }
    if neg {
        i -= 1;
        buf[i] = b'-';
    }
    core::str::from_utf8(&buf[i..]).unwrap_or("0")
}

/// IM-4: read + parse THIS Proc's `/proc/<pid>/imperium` (no `/proc/self`, so
/// getpid + format the path). `None` on getpid failure, an unopenable/unreadable
/// file, or a non-legate `scope 0` -- every "not elevated or cannot tell" case
/// collapses to the plain prompt. Shared parse in `fasces::parse_imperium` so
/// the prompt, the `abdicate` builtin, and the `imperium` tool cannot drift on
/// the kernel's line format. `pub(crate)` so the `abdicate` builtin
/// (eval/builtin.rs) shares the exact same read-and-parse.
pub(crate) fn read_own_imperium() -> Option<fasces::Imperium> {
    let pid = unsafe { libthyla_rs::t_getpid() };
    if pid <= 0 {
        return None;
    }
    let mut path = String::new();
    {
        use core::fmt::Write as _;
        let _ = write!(&mut path, "/proc/{}/imperium", pid);
    }
    let mut f = libthyla_rs::fs::File::open(&path).ok()?;
    let mut s = String::new();
    f.read_to_string(&mut s).ok()?;
    fasces::parse_imperium(&s)
}

/// The Utopia read-parse-eval loop driver.
pub struct Repl {
    env: Env,
    editor: LineEditor,
    /// H-2 F10: bumps once per completed command cycle (the accept arm's
    /// fresh prompt). The session shell polls it to re-read the renderer's
    /// tier per prompt -- a renderer swap resets the kernel tier, and a
    /// stale `/env/BEACON` would defeat that reset for every child.
    prompt_cycles: u64,
    /// The session shell has asked for the terminal's width (`probe_winsize`): it is
    /// read again after each command. A bare Repl never looks.
    follows_width: bool,
    /// The columns and rows that `size_there` finds in a test.
    #[cfg(test)]
    screen_is: Option<(u32, u32)>,
    /// Whether the output is a terminal's: a prompt in a file or a pipe erases nothing.
    on_terminal: bool,
    /// The paste key was pressed in the edit in progress. The binary owns the ring.
    paste_wanted: bool,
    /// Moves when an edit ends (accept, cancel, an interrupt). A paste asked for in
    /// one edit must never land in another.
    edit: u64,
    /// #115a: the cached `/bin` external-command scan (the #58 exec namespace,
    /// static for the session). Merged with the live builtins / aliases / funcs
    /// to form the Tab-completion command index. Empty until `install_completion`.
    bin_commands: Vec<String>,
    /// #115a: whether `install_completion` has run. `refresh_command_index` is a
    /// no-op until then, so host tests + the bare-spawn boot check (which never
    /// install) keep the inert-Tab behaviour.
    completion_installed: bool,
    /// #115b: the `~/.ut_history` path once `install_history` has resolved it
    /// from `$home`. `None` keeps history in-memory only (a bare-spawned `ut`
    /// with no home, host tests) -- no append happens.
    history_path: Option<String>,
    /// H-1c (BEACON.md 12.6): emit transcript zone frames. Set by the ut
    /// binary iff the resolved tier is Rich (the binary owns the consctl
    /// read + the fd-class probe + the /env/BEACON export -- Repl only ever
    /// emits bytes, keeping the no-kernel-surfaces layering). At false
    /// (cells / none / host tests) the zone methods emit NOTHING, so every
    /// existing byte-exact test and the serial console are untouched.
    beacon_rich: bool,
    /// HALCYON-INSTRUMENT 7.4 (I-5c): the prompt's three inks from the
    /// session's palette export, handed in by the ut binary (which reads
    /// /env, keeping the layering above). `Some` takes the lambda shape in
    /// those inks; `None` (the console, a legacy-profile session, host
    /// tests) keeps the Bonfire shape byte for byte.
    prompt_roles: Option<PromptRoles>,
    /// IM-4 (IMPERIUM-DESIGN.md 11.6): this shell's own legate scope, read
    /// ONCE from the kernel's `/proc/<pid>/imperium` flag by `probe_imperium`.
    /// `Some` iff the shell is elevated (an `imperium` sub-shell), in which
    /// case `prompt` renders the fasces in place of the `⊢` tack. `None` for a
    /// plain shell (and on any read/parse failure -- fail closed). A shell's
    /// imperium status is fixed for its life, so this is cached, not re-read.
    imperium: Option<fasces::Imperium>,
}

/// Undoes the group that a nested shell made for itself, when it cannot take the terminal.
fn rejoin_group(found: Option<u64>) {
    if let Some(group) = found {
        // SAFETY: the SYS_SETPGID wrapper, on this process itself.
        let _ = unsafe { libthyla_rs::t_setpgid(0, group as i64) };
    }
}

impl Default for Repl {
    fn default() -> Self {
        Self::new()
    }
}

impl Repl {
    /// A fresh interactive REPL. `Env::interactive` is set so a non-zero
    /// `$status` does not end the session (scripture 8.9).
    pub fn new() -> Self {
        let mut env = Env::new();
        env.interactive = true;
        Repl {
            env,
            editor: LineEditor::new(),
            prompt_cycles: 0,
            follows_width: false,
            #[cfg(test)]
            screen_is: None,
            on_terminal: true,
            paste_wanted: false,
            edit: 0,
            bin_commands: Vec::new(),
            completion_installed: false,
            history_path: None,
            beacon_rich: false,
            prompt_roles: None,
            imperium: None,
        }
    }

    /// H-1c: arm the transcript zone frames (the ut binary calls this iff
    /// the resolved Beacon tier is Rich; tests drive it directly to exercise
    /// the rich arm without a renderer).
    pub fn set_beacon_rich(&mut self, on: bool) {
        self.beacon_rich = on;
        self.editor.set_keeps_blanks(on);
    }

    /// I-5c: hand in the prompt's inks from the session's palette export
    /// (all three resolved, or nothing -- `libhalcyon::theme::prompt_roles`
    /// decides that in the binary). Takes effect at the next prompt draw.
    pub fn set_prompt_roles(&mut self, roles: Option<PromptRoles>) {
        self.prompt_roles = roles;
    }

    // The zone emitters. Frames only at rich; the payload around them is
    // exactly the untier'd byte stream (the 12.8 P1 property -- the rich arm
    // of `feed` writes the SAME "\r\n"/prompt/eval bytes it always did, plus
    // brackets). An unclosed zone at session end is fine by grammar (12.1
    // rule 3: the renderer auto-closes at a zone boundary / end-of-stream).
    fn zone_open(&self, out: &mut dyn IoWrite, z: beacon::sink::Zone) {
        if self.beacon_rich {
            let mut v: Vec<u8> = Vec::new();
            let arg = match z {
                beacon::sink::Zone::Prompt => "prompt",
                beacon::sink::Zone::Command => "command",
                beacon::sink::Zone::Output => "output",
            };
            beacon::wire::open(&mut v, beacon::wire::Op::Zone, &[("k", arg)]);
            let _ = out.write_all(&v);
        }
    }

    fn zone_close(&self, out: &mut dyn IoWrite) {
        if self.beacon_rich {
            let mut v: Vec<u8> = Vec::new();
            beacon::wire::close(&mut v, beacon::wire::Op::Zone);
            let _ = out.write_all(&v);
        }
    }

    /// H-3d (BEACON.md 12.11): the working-directory report -- OSC 7 with
    /// the session's cwd as a `file://localhost` URL, at every prompt inside
    /// its zone. The terminal world's de-facto standard, not a Beacon op;
    /// it rides the zones' gate, so a plain sink never sees it.
    fn cwd_report(&self, out: &mut dyn IoWrite) {
        if self.beacon_rich {
            let cwd = self.env.cwd();
            let cwd = if cwd.is_empty() { "/" } else { cwd };
            let mut v: Vec<u8> = Vec::with_capacity(cwd.len() + 32);
            v.extend_from_slice(b"\x1b]7;file://localhost");
            for &b in cwd.as_bytes() {
                // RFC 3986: the unreserved set + the path separator pass;
                // everything else percent-encodes (the sink decodes).
                if b.is_ascii_alphanumeric() || matches!(b, b'-' | b'.' | b'_' | b'~' | b'/') {
                    v.push(b);
                } else {
                    const HEX: &[u8; 16] = b"0123456789ABCDEF";
                    v.push(b'%');
                    v.push(HEX[(b >> 4) as usize]);
                    v.push(HEX[(b & 15) as usize]);
                }
            }
            v.extend_from_slice(b"\x1b\\");
            let _ = out.write_all(&v);
        }
    }

    /// BEACON.md 12.12: the program-name report -- `mark k=prog;text=ut` at
    /// every prompt beside the cwd report, inside the prompt zone. The
    /// tile's name in Halcyon's chrome is what its program calls itself, and
    /// the shell re-asserts its own name at each prompt because a program it
    /// ran may have taken the tile's title while it held it. A Beacon mark,
    /// not OSC 2: a foreign program's OSC title is PAYLOAD in both tiers
    /// (strip keeps it), so a rich-only report on that channel would break
    /// the strip identity; a mark is stripped with the frames by
    /// construction, and a plain sink never sees it.
    fn prog_report(&self, out: &mut dyn IoWrite) {
        if self.beacon_rich {
            let mut v: Vec<u8> = Vec::new();
            beacon::wire::point(
                &mut v,
                beacon::wire::Op::Mark,
                &[("k", "prog"), ("text", "ut")],
            );
            let _ = out.write_all(&v);
        }
    }

    /// H-3d (BEACON.md 12.2, the v1 amendment): the accepted command line as
    /// the output zone's FIRST child (`mark k=cmd`; the exit mark is its
    /// last), so the zone knows what ran and how it ended and a sink never
    /// parses the prompt for it. Truncated at a char boundary to the wire's
    /// value cap (the parser drops an oversize frame whole).
    fn mark_cmd(&self, out: &mut dyn IoWrite, line: &str) {
        if self.beacon_rich {
            let mut end = 0usize;
            let mut acc = 0usize;
            for (i, ch) in line.char_indices() {
                let n = ch.len_utf8();
                let l = beacon::wire::escaped_len(&line[i..i + n]);
                if acc + l > beacon::wire::VALUE_MAX {
                    break;
                }
                acc += l;
                end = i + n;
            }
            let mut v: Vec<u8> = Vec::new();
            beacon::wire::point(
                &mut v,
                beacon::wire::Op::Mark,
                &[("k", "cmd"), ("text", &line[..end])],
            );
            let _ = out.write_all(&v);
        }
    }

    fn mark_exit(&self, out: &mut dyn IoWrite, code: i64) {
        if self.beacon_rich {
            let mut v: Vec<u8> = Vec::new();
            let mut num = [0u8; 24];
            let s = crate::repl::fmt_exit(&mut num, code);
            beacon::wire::point(
                &mut v,
                beacon::wire::Op::Mark,
                &[("k", "exit"), ("code", s)],
            );
            let _ = out.write_all(&v);
        }
    }

    /// Set whether external commands inherit the shell's fd 1/2 (LS-2).
    /// The session `ut` calls this with `io::stdout_is_live()` after
    /// startup -- it holds the console (login spawned it with fd 0/1/2
    /// inherited), so externals should write there (visible output). A
    /// fd-less harness leaves it false (the default), keeping the
    /// `Stdio::Piped`-then-drop convention.
    pub fn set_stdio_inherit(&mut self, v: bool) {
        self.env.stdio_inherit = v;
    }

    /// Set whether the commands of a script get the input this shell was started with
    /// (`Env::script_input`).
    pub fn set_script_input(&mut self, v: bool) {
        self.env.script_input = v;
    }

    /// #94-B-b: record the inherited `/dev/consctl` fd that login forwarded
    /// (`--consctl-fd N`). A session `ut` -- not login -- owns the console line
    /// discipline for the session; LS-7's editor dance reads it from the Env
    /// (set cooked/raw around a foreground child). No effect beyond holding the
    /// fd until then; a fd-less boot check / host test never calls this.
    pub fn set_consctl_fd(&mut self, fd: i32) {
        self.env.consctl_fd = Some(fd);
    }

    /// #94-B-b: establish ut's prompt-mode line discipline through the
    /// inherited consctl fd -- raw byte-at-a-time, no kernel echo (the line
    /// editor draws its own), ISIG so Ctrl-C cooks to the `interrupt` note the
    /// shell services, no CR/NL translation. Returns true iff the mode write
    /// was accepted; the `ut` binary turns that into the boot-log witness that
    /// the inherited-fd consctl reach extends to a user-identity shell (the
    /// #94-B end of the gate drop). Inert false when no consctl fd was
    /// forwarded -- the shell simply runs in whatever mode login left.
    pub fn console_apply_default(&self) -> bool {
        match self.env.consctl_fd {
            // The ONE prompt-mode vocabulary lives in `eval::console` (shared with
            // the LS-7 raw-mode dance, whose restore must be byte-identical to this
            // -- defining it once removes the drift hazard).
            Some(fd) => crate::eval::console::set_mode(fd, crate::eval::console::PROMPT_MODE),
            None => false,
        }
    }

    pub fn job_control(&self) -> bool {
        self.env.job_control.is_some()
    }

    /// The terminal in the line mode of a command: for the program that a shell was started to
    /// run, and for whatever runs after a shell that leaves. Whether the mode was taken.
    pub fn lend_terminal(&self) -> bool {
        match (&self.env.job_control, self.env.consctl_fd) {
            (Some(_), Some(fd)) => crate::eval::console::set_mode(fd, crate::eval::console::CHILD_MODE),
            _ => false,
        }
    }

    /// A shell that leaves gives the terminal back as a command's, to whatever runs next:
    /// in the line mode of one, and to the group that had it, for this shell's own is then
    /// empty and every reader behind it. Only if it still has it: a shell above this one
    /// takes the terminal back when the program between them stops, and would be put behind
    /// that program.
    pub fn leave_terminal(&self) {
        if let (Some(jc), Some(_)) = (&self.env.job_control, self.env.consctl_fd) {
            // SAFETY: the SYS_TTY_GET_FG wrapper on fd 0, the shell's terminal.
            if unsafe { libthyla_rs::t_tty_get_fg(0) } != jc.own_pgid as i64 {
                return;
            }
            self.lend_terminal();
            if let Some(group) = jc.found_pgid {
                // The mode went to a server, and this shell can have lost the terminal since.
                // SAFETY: the SYS_TTY_SET_FG wrapper on fd 0, the shell's terminal.
                let _ = unsafe { libthyla_rs::t_tty_set_fg_if(0, group as u32, jc.own_pgid as u32) };
            }
        }
    }

    /// PTY-4b: the pts session dance. If fd 0 is a pts SLAVE (the shell was
    /// spawned by a session host -- `ptyhost` -- with the slave as its
    /// stdio), become the pts's controlling session and activate job
    /// control: `setsid` (the host spawned us into ITS group, so we are not
    /// a group leader and this cannot fail on the hosted path) ->
    /// `t_tty_acquire(0)` (seat this session on the pts) ->
    /// `t_tty_set_fg(0, own_pgid)` (the shell starts as the foreground) ->
    /// open `/dev/pts/<n>ctl` as the LINE-DISCIPLINE fd (the consctl slot;
    /// one grammar, PTY-2c == LS-8b). Returns true iff the WHOLE dance
    /// landed -- job control keys on that, and any partial failure (a
    /// respawned leader, a dead ptyfs, a missing ctl) degrades to the plain
    /// console path: no jc, no ldisc fd, the shell still runs. NOTE: the
    /// caller must `open_notes` FIRST -- once the shell is the seated
    /// foreground, a `^C` posts `interrupt`, and an un-self-managing shell
    /// would be default-terminated by its very first keystroke signal.
    pub fn init_pts_session(&mut self) -> bool {
        use crate::eval::console;
        let n = match console::pts_slave_n_of_fd0() {
            Some(n) => n,
            None => return false,
        };
        // A nested interactive shell (including Imperium's elevated shell)
        // must stay in the terminal's existing session. setsid would detach
        // it, after which tty_acquire correctly refuses the already-owned PTY.
        // GET_FG on a slave is kernel-gated by controlling-session membership.
        // Only an already-foreground caller may seat a nested shell; it gets
        // its own group so ^C does not also terminate the waiting parent tool.
        let mut foreground = unsafe { libthyla_rs::t_tty_get_fg(0) };
        let mut found_pgid = None;
        let own_pgid = if foreground >= 0 {
            // ut's own jobs have the terminal from birth, but a parent that hands it
            // over after the start (as a fork-and-exec shell may) can be late: a
            // nested shell that samples once would read the PARENT's group and
            // refuse itself.
            // A background start never converges and is refused at the bound.
            let mut group = unsafe { libthyla_rs::t_getpgid(0) };
            for _ in 0..50 {
                if group > 0 && foreground == group { break; }
                let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(10));
                group = unsafe { libthyla_rs::t_getpgid(0) };
                foreground = unsafe { libthyla_rs::t_tty_get_fg(0) };
            }
            if group <= 0 || foreground != group {
                t_putstr("ut: pts session: nested shell is not foreground\n");
                return false;
            }
            let pid = unsafe { libthyla_rs::t_getpid() };
            if group != pid {
                if unsafe { libthyla_rs::t_setpgid(0, 0) } < 0 {
                    t_putstr("ut: pts session: nested group creation failed\n");
                    return false;
                }
                found_pgid = Some(group as u64);
            }
            pid as u64
        } else {
            // First shell created by the terminal host: establish the session.
            let sid = unsafe { libthyla_rs::t_setsid() };
            if sid <= 0 {
                t_putstr("ut: pts session: setsid failed\n");
                return false;
            }
            if unsafe { libthyla_rs::t_tty_acquire(0) } < 0 {
                t_putstr("ut: pts session: tty_acquire failed\n");
                return false;
            }
            sid as u64
        };
        // The terminal is taken last: a step that fails before leaves it with the group that has it.
        let mut path = String::new();
        {
            use core::fmt::Write as _;
            let _ = write!(&mut path, "/dev/pts/{}ctl", n);
        }
        // SAFETY: t_open is the SYS_OPEN SVC wrapper; path is a valid
        // NUL-free byte slice.
        let ctl = unsafe {
            libthyla_rs::t_open(
                libthyla_rs::T_WALK_OPEN_FROM_ROOT,
                path.as_ptr(),
                path.len(),
                libthyla_rs::T_ORDWR,
            )
        };
        if ctl < 0 {
            t_putstr("ut: pts session: ctl open failed\n");
            rejoin_group(found_pgid);
            return false;
        }
        // Opening the ctl went to a server, and in that time a `^Z` can have stopped the program
        // this shell was started by. Its parent has the terminal then, and must not lose it to a
        // shell that nobody waits for. The group in front is the one this shell was started in, or
        // its own where it leads that one: a job's first program, and the terminal's first shell.
        // The kernel compares and seats in one step.
        let expected = found_pgid.unwrap_or(own_pgid);
        // SAFETY: the SYS_TTY_SET_FG wrapper on fd 0, the shell's terminal.
        if unsafe { libthyla_rs::t_tty_set_fg_if(0, own_pgid as u32, expected as u32) } < 0 {
            t_putstr("ut: pts session: tty_set_fg failed\n");
            // SAFETY: closes the fd opened above, which nobody else has.
            let _ = unsafe { libthyla_rs::t_close(ctl) };
            rejoin_group(found_pgid);
            return false;
        }
        // Open the poll-readiness sibling (item 10): ut POLLS this for fd-0 input
        // readiness. It dates from when a poll of the slave itself was always
        // ready; the slave answers now, from the same queue, so a failed open
        // degrades to polling fd 0 and does NOT fail the dance (job control is
        // unaffected).
        let mut rpath = String::new();
        {
            use core::fmt::Write as _;
            let _ = write!(&mut rpath, "/dev/pts/{}ready", n);
        }
        // SAFETY: t_open SVC wrapper; rpath is a valid NUL-free byte slice.
        let ready = unsafe {
            libthyla_rs::t_open(
                libthyla_rs::T_WALK_OPEN_FROM_ROOT,
                rpath.as_ptr(),
                rpath.len(),
                libthyla_rs::T_OREAD,
            )
        };
        let poll_in_fd = if ready >= 0 {
            Some(ready as i32)
        } else {
            t_putstr("ut: pts session: ready open failed (poll degrades to fd 0)\n");
            None
        };
        self.env.consctl_fd = Some(ctl as i32);
        self.env.job_control = Some(crate::eval::env::JobControlState {
            own_pgid,
            found_pgid,
            pts_n: n,
            poll_in_fd,
        });
        true
    }

    /// #113: record the session user's home directory (login forwards it via
    /// `--home <path>`, since there is no kernel envp). Sets `$home` -- which
    /// `cd` with no argument resolves to, and the prompt abbreviates to `~` --
    /// and chdirs into it so a session `ut` starts in the user's home, syncing
    /// `$cwd` to the kernel cwd on success. A home that cannot be entered
    /// (absent / no search permission) leaves `ut` where it started rather
    /// than failing startup; a bare-spawned `ut` (the boot check) is given no
    /// `--home` and never calls this.
    pub fn set_home(&mut self, path: String) {
        self.env.assign("home", Value::scalar(path.clone()));
        if libthyla_rs::env::set_current_dir(&path).is_ok() {
            self.env.cwd_set(path);
        }
    }

    /// Take `$cwd` from the kernel: the directory this `ut` inherited from
    /// whatever spawned it. `Env` starts `$cwd` at `/`, but `cd`, a relative
    /// glob and the prompt all read `$cwd`, so a shell spawned elsewhere
    /// without `--home` (imperium's sub-shell, haul's, a nested `ut`, a `#!`
    /// script) would join a relative `cd` onto `/` and glob the root. Syncs
    /// the variable only; it does not chdir. A failed read keeps `/`.
    pub fn adopt_kernel_cwd(&mut self) {
        if let Ok(cwd) = libthyla_rs::env::current_dir() {
            self.env.cwd_set(cwd);
        }
    }

    /// #115a: install namespace-driven Tab completion. Scans the static `$path`
    /// dirs ONCE (`/bin` + `/goroot/bin` + `/clade/bin` + `/viv/bin` + `/viv/abin` -- the #58 exec
    /// namespace, matching `resolve_command`'s search list so a resolvable command
    /// is a completable one; static for a session) and builds the initial command
    /// index, then installs the production `ShellCompletionSource` into the editor.
    /// Called by the consumer ON-TARGET (gated on a live console, like `open_notes`)
    /// -- `new()` stays syscall-free so host tests + the bare-spawn boot check
    /// pay nothing. A failed scan degrades to builtins + aliases + funcs only
    /// (Tab still completes those; `/goroot/bin` + `/clade/bin` + `/viv/*` are
    /// absent on a non-bake / non-clade / non-viv image); it never fails startup.
    /// Idempotent (a re-call re-scans). `/viv/bin` is the shipped Linux binaries
    /// (git), run under the Linux phenotype by the MPHENO_LINUX mount (section 13).
    pub fn install_completion(&mut self) {
        self.bin_commands.clear();
        for dir in ["/bin", "/goroot/bin", "/clade/bin", "/viv/bin", "/viv/abin"] {
            if let Ok(rd) = libthyla_rs::fs::read_dir(dir) {
                for ent in rd.flatten() {
                    if ent.is_file() {
                        self.bin_commands.push(ent.into_file_name());
                    }
                }
            }
        }
        self.completion_installed = true;
        self.refresh_command_index();
    }

    /// Rebuild the Tab-completion command index (builtins + aliases + funcs +
    /// the cached `/bin` scan) and re-install it into the editor's completion
    /// source. Cheap -- no syscall (the `/bin` scan is cached in `bin_commands`),
    /// just two small map walks + a sort. Run after each accepted line so an
    /// interactively-defined `fn` / alias becomes completable at the next prompt.
    /// A no-op until `install_completion` has run.
    fn refresh_command_index(&mut self) {
        if !self.completion_installed {
            return;
        }
        let mut names: Vec<String> = Vec::new();
        for b in builtin::builtin_names() {
            names.push(String::from(*b));
        }
        for a in self.env.alias_names() {
            names.push(String::from(a));
        }
        for f in self.env.fn_names() {
            names.push(String::from(f));
        }
        names.extend(self.bin_commands.iter().cloned());
        names.sort();
        names.dedup();
        // #115c: the SAME sorted index drives command-line validity coloring.
        self.editor.set_known_commands(names.clone());
        self.editor
            .set_completion_source(Box::new(ShellCompletionSource::new(names)));
    }

    /// #115b: load + enable on-disk command history at `~/.ut_history` (the
    /// per-user encrypted home, A-5b -- private by construction). Reads any
    /// existing file into the editor's in-memory history (capped at the
    /// editor's HISTORY_CAP via `push_history` eviction, newest kept) and
    /// records the path so subsequent accepted lines are appended. Called
    /// ON-TARGET after `set_home` (gated on a live console, like
    /// `install_completion`); a home that is unset or unreadable leaves history
    /// in-memory only (no path recorded -> no append) and never fails startup.
    pub fn install_history(&mut self) {
        let path = match self.history_file_path() {
            Some(p) => p,
            None => return,
        };
        // Load existing entries (best-effort; an absent file = empty history).
        if let Ok(mut f) = libthyla_rs::fs::File::open(&path) {
            let mut text = String::new();
            if f.read_to_string(&mut text).is_ok() {
                for line in text.lines() {
                    if !line.is_empty() {
                        self.editor.push_history(String::from(line));
                    }
                }
            }
        }
        self.history_path = Some(path);
    }

    /// The history file path (`$home/.ut_history`), or `None` when `$home` is
    /// unset (a bare-spawned `ut`).
    fn history_file_path(&self) -> Option<String> {
        let mut p = self.env.get("home").as_scalar();
        if p.is_empty() {
            return None;
        }
        if !p.ends_with('/') {
            p.push('/');
        }
        p.push_str(".ut_history");
        Some(p)
    }

    /// #115b: append one accepted command line to the history file. Single-line
    /// commands only -- a multi-line command's embedded newlines would split
    /// into separate entries on reload (v1.x escapes them). A missing path
    /// (history disabled / no home) or any write failure is silently ignored:
    /// history is a convenience, never load-bearing. Append-only, so a torn
    /// write loses at most the trailing line (the file is never rewritten).
    fn append_history(&mut self, line: &str) {
        if line.contains('\n') {
            return;
        }
        let path = match &self.history_path {
            Some(p) => p,
            None => return,
        };
        if let Ok(mut f) = libthyla_rs::fs::OpenOptions::new()
            .write(true)
            .append(true)
            .create(true)
            // Owner-only (0600): command history can contain sensitive args
            // (matches bash's HISTFILE). The encrypted home (A-5b) already
            // gates access, but a per-file 0600 is the defense-in-depth norm.
            .mode(0o600)
            .open(path)
        {
            let mut buf = String::with_capacity(line.len() + 1);
            buf.push_str(line);
            buf.push('\n');
            let _ = f.write_all(buf.as_bytes());
        }
    }

    /// Borrow the evaluator state (tests + callers that inspect `$status`).
    pub fn env(&self) -> &Env {
        &self.env
    }

    /// Mutable evaluator state (callers that pre-seed variables / source an
    /// rc file before the loop starts).
    pub fn env_mut(&mut self) -> &mut Env {
        &mut self.env
    }

    /// The current prompt. Mirrors the default `prompt` function shipped in
    /// `/etc/utopia/utopia.rc` (UTOPIA-SHELL-DESIGN.md section 11.1):
    /// path-coloured cwd, then the glyph-orange right-tack. The render path
    /// strips the SGR escapes for width (ansi::visible_width), so the
    /// colour does not disturb cursor positioning.
    ///
    /// Under a Halcyon session that handed down the prompt's inks
    /// (HALCYON-INSTRUMENT 7.4, the Instrument profile) the shape is
    /// `λ <cwd> ⊢ `: the lambda the one amber glyph of the prompt, the cwd in
    /// the session's path ink, the turnstile a delimiter in its secondary
    /// ink. The console has no export (no ancestor of a console `ut` is a
    /// session), so it keeps the shape below -- a recorded residue with the
    /// two renderers' divergence (I-7).
    ///
    /// This is the prompt, not a default: operator vote 78 struck the `prompt`
    /// shell function and the `palette` builtin from scripture, so nothing
    /// captures a function's output here.
    fn prompt(&self) -> String {
        let cwd = self.env.cwd();
        let cwd = if cwd.is_empty() { "/" } else { cwd };
        // #118: abbreviate a leading $home to `~` (the canonical Pale Fire
        // display, UTOPIA-VISUAL.md 3.1). `$home` is empty for a bare-spawned
        // `ut` (no `--home`), where abbreviate_home returns the cwd unchanged.
        let home = self.env.get("home").as_scalar();
        // A directory's name may hold anything: here it neither moves the cursor nor
        // imitates the rest of the prompt.
        let shown = ansi::shown(&crate::path::abbreviate_home(cwd, &home));
        if let Some(im) = &self.imperium {
            let mut p = ansi::fg(Role::Path, &shown);
            let role = if im.axe { Role::Sand } else { Role::Glyph };
            p.push(' ');
            p.push_str(&ansi::fg(role, &fasces::render_fasces(im)));
            p.push(' ');
            return p;
        }
        match self.prompt_roles {
            Some(r) => {
                let mut p = ansi::fg_rgb(r.glyph, "\u{3bb} "); // GREEK SMALL LETTER LAMDA
                p.push_str(&ansi::fg_rgb(r.path, &shown));
                p.push_str(&ansi::fg_rgb(r.delim, " \u{22a2} ")); // RIGHT TACK
                p
            }
            None => {
                let mut p = ansi::fg(Role::Path, &shown);
                p.push_str(&ansi::fg(Role::Glyph, " \u{22a2} ")); // RIGHT TACK
                p
            }
        }
    }

    /// IM-4 (IMPERIUM-DESIGN.md 11.6): read this shell's own legate scope from
    /// the kernel's unforgeable `/proc/<pid>/imperium` flag and cache the
    /// fasces for the prompt. Run ONCE, gated on a live session (like
    /// `open_notes` / `install_completion`): a shell is born into a scope (an
    /// `imperium` sub-shell) or never in one (a plain login shell), and
    /// `abdicate`/exit ENDS the elevated shell rather than de-escalating in
    /// place, so the status never changes mid-life. A read/parse failure or a
    /// non-legate `scope 0` leaves the prompt plain -- the fasces is a
    /// convenience mirror the design says to distrust in favor of the SAK, so
    /// failing closed is the correct posture.
    pub fn probe_imperium(&mut self) {
        self.imperium = read_own_imperium();
    }

    /// H-2 F10: how many command cycles have completed (each one drew a
    /// fresh prompt). The session shell re-reads `/dev/beacon` when this
    /// moves, so a renderer swap's tier reset reaches `/env/BEACON` at the
    /// next prompt instead of never.
    pub fn prompt_cycles(&self) -> u64 {
        self.prompt_cycles
    }

    fn end_edit(&mut self) {
        self.edit = self.edit.wrapping_add(1);
        self.paste_wanted = false;
    }

    /// Whether the paste key was pressed since the last ask, and is still wanted.
    pub fn take_paste_wanted(&mut self) -> bool {
        core::mem::take(&mut self.paste_wanted)
    }

    /// Which edit is in progress: unchanged means the prompt is the one the user
    /// asked from.
    pub fn edit(&self) -> u64 {
        self.edit
    }

    /// Fetched clipboard bytes, into the edit in progress, or a refusal above it.
    pub fn paste(&mut self, bytes: &[u8], out: &mut dyn IoWrite) {
        if bytes.is_empty() {
            self.notice("clipboard: it is empty, nothing pasted", out);
            return;
        }
        let refused = match core::str::from_utf8(bytes) {
            Ok(text) => self.editor.paste_text(text).err(),
            Err(_) => Some(PasteRefused::Unprintable),
        };
        match refused {
            None => self.emit_prompt(out),
            Some(PasteRefused::TooLong) => self.notice("clipboard: too long for this line, nothing pasted", out),
            Some(PasteRefused::Unprintable) => self.notice("clipboard: a tab or control character, nothing pasted", out),
            Some(PasteRefused::NoMemory) => self.notice("clipboard: no memory for the paste, nothing pasted", out),
        }
    }

    /// One line above the prompt, for a refusal the user is owed.
    pub fn notice(&mut self, line: &str, out: &mut dyn IoWrite) {
        self.leave_edit(out);
        let _ = out.write_all(line.as_bytes());
        let _ = out.write_all(b"\r\n");
        self.emit_prompt(out);
    }

    /// Onto the row below the whole of the line being edited, wherever in it the
    /// cursor stands.
    fn leave_edit(&mut self, out: &mut dyn IoWrite) {
        let down = self.editor.leave_block();
        let _ = out.write_all(down.as_bytes());
        let _ = out.write_all(b"\r\n");
    }

    /// Emit the current prompt + buffer to `out`. Call once before the first
    /// `feed` to draw the initial prompt.
    pub fn draw_prompt(&mut self, out: &mut dyn IoWrite) {
        // H-1c: the initial prompt opens the first prompt zone. Redraws
        // (emit_prompt via EditorAction::Redraw / Cancel) stay INSIDE the
        // open zone -- only this entry point and the accept arm's tail open
        // one, so line editing never spawns zones per keystroke.
        self.fresh_row(out);
        self.zone_open(out, beacon::sink::Zone::Prompt);
        self.cwd_report(out);
        self.prog_report(out);
        // render() borrows the editor mutably (it tracks the wrapped-render
        // cursor row), so compute the prompt string first.
        let p = self.prompt();
        let _ = out.write_all(self.editor.render(&p).as_bytes());
        let _ = out.flush();
    }

    pub fn set_on_terminal(&mut self, on: bool) {
        self.on_terminal = on;
    }

    /// The prompt erases the row it begins on, and with it the last line of a
    /// command that ended without a line break. So it begins on a row of its
    /// own. The shell does not see what its children write and cannot know the
    /// column: a row's width of blanks and a `\r` end at the start of the next
    /// row if the cursor was in the middle of one, and of the same row if not,
    /// on a screen as wide as the shell takes it to be.
    /// Without a known width nothing is written, nor for one that no screen has:
    /// a width can be what a terminal answered. Nor to a file or a pipe, nor on
    /// a console that draws zones: its screen is a transcript without a right
    /// edge, which ends the line where the output's zone ends.
    /// True when it was written. What follows has to erase from there, as the
    /// prompt does: that is what tells a terminal that the line above has ended
    /// and that the blanks behind it are no text.
    fn fresh_row(&self, out: &mut dyn IoWrite) -> bool {
        const WIDEST: usize = 4096;
        if !self.on_terminal || (self.beacon_rich && self.env.job_control.is_none()) {
            return false;
        }
        let Some(cols) = self.editor.cols().filter(|c| *c <= WIDEST) else {
            return false;
        };
        // The colours a command left behind are not painted across the row, and
        // margins that it switched off would stop the blanks at the edge.
        let mut v: Vec<u8> = Vec::with_capacity(cols + 9);
        v.extend_from_slice(b"\x1b[m\x1b[?7h");
        v.resize(v.len() + cols, b' ');
        v.push(b'\r');
        let _ = out.write_all(&v);
        true
    }

    /// DISPLAY-MODES.md section 3.4: learn the terminal width for the
    /// visual-wrapped-row line editor. The per-deployment display authority
    /// (one primary display per mode -> one CPR answerer) makes a single
    /// deterministic rule correct:
    ///   - On a pts (a job-control session), read THIS pts's own winsize from
    ///     the ldisc ctl the session dance already opened -- tmux/ssh set it via
    ///     TIOCSWINSZ. `/dev/winsize` is the CONSOLE leaf, not the pts geometry,
    ///     so it must not be read here; and the pts owner is authoritative, so
    ///     no CPR probe (a fresh, unset pts stays width-unknown -> no-wrap).
    ///   - On the console, read `/dev/winsize`. A live renderer (aurora) reports
    ///     its cell grid there; the serial posture is `winsize 0 0`, and only
    ///     then do we ask the terminal directly with a CPR probe. The reply
    ///     (`ESC[<rows>;<cols>R`) flows back through the normal input path and
    ///     the editor's CSI parser takes it for the size.
    /// A wrong width is strictly worse than none (wrong cursor-up counts corrupt
    /// the display), so every parse/read failure leaves `cols` `None` -- the
    /// byte-identical no-wrap fallback. Session-only: the caller gates on a live
    /// stdout, exactly like `open_notes` / `install_completion`, so the
    /// bare-spawn boot check + host tests never probe.
    pub fn probe_winsize(&mut self, out: &mut dyn IoWrite) {
        self.follows_width = true;
        if self.learn_width() || self.env.job_control.is_some() {
            return;
        }
        // Ask the terminal: save cursor, jump to the far corner (clamps to
        // the screen's bottom-right cell), request the position, restore.
        // Emitted before the first prompt draw, so any residual cursor
        // motion is undone by the prompt's own `\r` + clear.
        self.editor.asks_size();
        let _ = out.write_all(b"\x1b[s\x1b[9999;9999H\x1b[6n\x1b[u");
        let _ = out.flush();
    }

    /// Take the terminal's size from the file that holds it. False when it has none,
    /// and the size stays what it was.
    fn learn_width(&mut self) -> bool {
        match self.size_there() {
            Some((c, r)) if c > 0 && r > 0 => {
                self.editor.set_size(c as usize, r as usize);
                true
            }
            _ => false,
        }
    }

    /// What the ctl of this session's pts says of its size, or the console's
    /// `/dev/winsize`.
    fn size_there(&self) -> Option<(u32, u32)> {
        #[cfg(test)]
        if self.screen_is.is_some() {
            return self.screen_is;
        }
        let mut buf = [0u8; 128];
        let n = if self.env.job_control.is_some() {
            // The fd the dance opened was already read at offset 0 by the startup
            // probe (its offset is advanced), and ptyfs re-renders the ctl per
            // read, so read at 0 EXPLICITLY: t_pread does not consume the offset.
            match self.env.consctl_fd {
                // SAFETY: SVC wrapper over this frame's own buffer.
                Some(fd) => unsafe {
                    libthyla_rs::t_pread(fd as i64, buf.as_mut_ptr(), buf.len(), 0)
                },
                None => return None,
            }
        } else {
            let path = "/dev/winsize";
            // SAFETY: SVC wrappers over a valid path and this frame's own buffer;
            // the fd is closed here.
            unsafe {
                let fd = libthyla_rs::t_open(
                    libthyla_rs::T_WALK_OPEN_FROM_ROOT,
                    path.as_ptr(),
                    path.len(),
                    libthyla_rs::T_OREAD,
                );
                if fd < 0 {
                    return None;
                }
                let n = libthyla_rs::t_read(fd, buf.as_mut_ptr(), buf.len());
                let _ = libthyla_rs::t_close(fd);
                n
            }
        };
        if n <= 0 {
            return None;
        }
        parse_winsize(&buf[..n as usize])
    }

    /// Feed one chunk of input bytes through the editor + evaluator.
    ///
    /// Returns `Some(exit_code)` iff the session should terminate: the user
    /// ran `exit`, or pressed Ctrl-D on an empty buffer. The caller (the
    /// `ut` binary's read loop) treats a read of 0 bytes (input EOF) as the
    /// same terminate signal and stops calling `feed`. A normal return
    /// (`None`) means "read more input".
    pub fn feed(&mut self, input: &[u8], out: &mut dyn IoWrite) -> Option<i32> {
        self.feed_announcing(input, out, &mut || {})
    }

    /// `feed`, calling `accepted` when a line is accepted and before it runs: a foreground
    /// command keeps the binary's loop from turning, however long it takes.
    pub fn feed_announcing(
        &mut self,
        input: &[u8],
        out: &mut dyn IoWrite,
        accepted: &mut dyn FnMut(),
    ) -> Option<i32> {
        // A console's read brings an Enter together with its line. What was typed
        // is drawn before a byte that can take it away, and those are all control
        // bytes or begin with one; between them the last draw shows all that the
        // others would have shown.
        let mut owed = false;
        for &byte in input {
            if owed && byte.is_ascii_control() {
                self.emit_prompt(out);
                owed = false;
            }
            let action = self.editor.feed_byte(byte);
            // D4: the editor draws the completion-menu strip below its block
            // and knows where it is. Any action that leaves the menu erases it
            // first, before this loop moves the cursor itself (an accepted
            // line's `\r\n`), so it never lingers under a fresh prompt.
            // MenuShow redraws it in place; NoChange means the editor stayed in
            // the menu (e.g. an unknown CSI byte) -- both keep the strip.
            if !matches!(
                action,
                EditorAction::MenuShow { .. } | EditorAction::NoChange
            ) {
                let clear = self.editor.clear_menu();
                let _ = out.write_all(clear.as_bytes());
            }
            match action {
                EditorAction::NoChange => {}
                EditorAction::Redraw => owed = true,
                EditorAction::PasteWanted => {
                    self.paste_wanted = true;
                    self.emit_prompt(out);
                }
                EditorAction::Accept(line) => {
                    self.end_edit();
                    // Before anything else this line does. A spawn takes a while, and
                    // what is typed during it belongs to the command: left raw, its
                    // Enter would stay a bare CR, which no line reader ever ends on.
                    self.set_line_running(true);
                    accepted();
                    // The user pressed Enter; move the terminal past the
                    // edited line before any eval output or the next prompt.
                    self.leave_edit(out);
                    // H-1c: the accepted line ends the prompt zone (prompt +
                    // line-editing echo are one region, the OSC 133 A..C
                    // shape); everything from here to the exit mark is the
                    // command's output zone. Children write the console
                    // directly, so their bytes land inside the bracket
                    // without ut ever touching them.
                    self.zone_close(out);
                    self.zone_open(out, beacon::sink::Zone::Output);
                    self.mark_cmd(out, &line);
                    // R3-F1: drain notes BEFORE evaluating the line. A Ctrl-C
                    // pressed while idle at the prompt queues an `interrupt`
                    // note; left in the queue, the next command's
                    // wait_pids_interruptible would forward that stale note to
                    // the just-spawned child and spuriously kill it. Draining
                    // here fires any `on note` handler for the idle note and
                    // discards an unhandled idle interrupt (benign at a sync
                    // point), so the new command starts from a clean queue.
                    self.deliver_notes();
                    if !line.trim().is_empty() {
                        self.editor.push_history(line.clone());
                        // #115b: persist to ~/.ut_history (no-op until
                        // install_history; single-line commands only).
                        self.append_history(&line);
                    }
                    self.run_line(&line, out);
                    // #115a: a `fn` / alias the line just defined should be
                    // completable at the next prompt -- rebuild the index (cheap;
                    // no-op until completion is installed).
                    self.refresh_command_index();
                    // `exit` (directly, or via a function / sourced / eval'd
                    // sub-script) sets the exit request; honour it now.
                    if let Some(code) = self.env.exit_requested() {
                        return Some(code);
                    }
                    // U-7a: reclaim + report any background jobs that finished
                    // (including ones that exited WHILE the just-run command
                    // was foreground-waiting), bash-style: `[N]+ Done` BEFORE
                    // the fresh prompt.
                    let report = self.reap_jobs_lines();
                    if !report.is_empty() {
                        if self.follows_width {
                            self.learn_width();
                        }
                        if self.fresh_row(out) {
                            let _ = out.write_all(b"\x1b[J");
                        }
                        let _ = out.flush();
                    }
                    for line in &report {
                        self.env.emit_line(line);
                    }
                    // U-7c: drain the shell's note queue + fire any `on note`
                    // handlers whose note arrived during the just-run command.
                    // LS-8c also delivers notes ASYNCHRONOUSLY while idle at the
                    // prompt (`on_notes_ready`); this post-command sync-point
                    // drain still catches notes that arrived while a foreground
                    // command held the loop. An idle interrupt drained here is
                    // discarded (benign at a sync point) -- the bool is ignored.
                    self.deliver_notes();
                    // A handler's `exit`, or a hangup with none, raised in that drain.
                    if let Some(code) = self.env.exit_requested() {
                        return Some(code);
                    }
                    // H-1c: the command's completion mark + the output zone
                    // close, then the NEXT prompt zone opens around the fresh
                    // prompt. Job-reap lines + note output above land inside
                    // the output zone (they are this cycle's aftermath). The
                    // `exit` early-return above leaves the zone open -- the
                    // renderer auto-closes at end-of-stream (12.1 rule 3).
                    // The terminal can have been resized while the command ran. Its
                    // note went to the foreground group: to a job's own, or to this
                    // shell, whose drain above has dropped it.
                    if self.follows_width {
                        self.learn_width();
                    }
                    self.fresh_row(out);
                    self.mark_exit(out, self.env.status() as i64);
                    self.zone_close(out);
                    self.zone_open(out, beacon::sink::Zone::Prompt);
                    self.cwd_report(out);
                    self.prog_report(out);
                    self.set_line_running(false);
                    self.emit_prompt(out);
                    // H-2 F10: one completed cycle -- the caller's cue to
                    // re-check the renderer tier before this fresh prompt
                    // takes input.
                    self.prompt_cycles = self.prompt_cycles.wrapping_add(1);
                }
                EditorAction::Cancel => {
                    // Ctrl-C: discard the edit, fresh prompt. The editor has
                    // already reset its buffer.
                    self.end_edit();
                    self.leave_edit(out);
                    self.emit_prompt(out);
                }
                EditorAction::Eof => {
                    // Ctrl-D on an empty buffer -> end the session
                    // (UTOPIA-SHELL-DESIGN.md section 10.4). Exit with the
                    // last command's status, shell tradition.
                    self.leave_edit(out);
                    return Some(self.env.status());
                }
                EditorAction::ClearScreen => {
                    let _ = out.write_all(b"\x1b[2J\x1b[H");
                    // The terminal cursor is now home (0,0); the editor did
                    // not see that move, so drop its stale block-row before
                    // the fresh redraw.
                    self.editor.reset_render_position();
                    self.emit_prompt(out);
                }
                EditorAction::MenuShow { .. } => {
                    // D4: the editor has applied candidates[selected] to the
                    // buffer, and in Menu mode its render draws the candidate
                    // strip below the block (selected highlighted) and returns
                    // the cursor to the prompt.
                    self.emit_prompt(out);
                }
            }
        }
        if owed {
            self.emit_prompt(out);
        }
        None
    }

    /// The exit code to return when the input stream ends (EOF) without an
    /// explicit `exit`: the last command's `$status`.
    pub fn exit_code(&self) -> i32 {
        self.env.exit_requested().unwrap_or_else(|| self.env.status())
    }

    /// PTY-4e F5: whether an exit is already pending (an idle-serviced
    /// exit-class note -- tty:hup -> 129 -- or a handler's `exit`). The ut
    /// main loop checks this after `on_notes_ready` so a hup at the prompt
    /// ends the session immediately instead of at the next Accept.
    pub fn env_exit_requested(&self) -> Option<i32> {
        self.env.exit_requested()
    }

    /// Evaluate a whole script `src` non-interactively (the `ut SCRIPT` mode,
    /// D2). Binds the positional parameters ($0 = `arg0`, $1.. = `args`, $* =
    /// all args) at the script's global scope, switches the Env to script mode
    /// (fail-fast on a non-zero $status, scripture 8.9), evaluates the source,
    /// and returns the exit code: an explicit `exit N` wins, else the last
    /// statement's $status. A parse/eval error is reported on stderr and
    /// yields a non-zero code (the script's `$status` if it already failed,
    /// else 1). No line editor / prompt / notes loop -- a script reads no fd 0.
    pub fn run_script(&mut self, arg0: &str, args: &[String], src: &str) -> i32 {
        self.env.interactive = false;
        // A `#!` spawn passes no `--home`, so nothing else seeds `$cwd`.
        self.adopt_kernel_cwd();
        self.bind_positionals(arg0, args);
        self.env.errstr_mark();
        if let Err(e) = eval_source(&mut self.env, src) {
            self.env.emit_err(&(self.error_line(&e) + "\n"));
            if self.env.status() == 0 {
                self.env.status_set(1);
            }
        }
        self.exit_code()
    }

    /// Run one program that this shell was started for (`ut --run`), before the first
    /// prompt, with all that a typed command gets. `Some` is its status, and the shell's.
    /// `None`: it was stopped. It is in the list of jobs then, and the caller goes on as a
    /// session, since a terminal with a stopped program and no prompt could only be closed.
    pub fn run_program(&mut self, argv: &[String], out: &mut dyn IoWrite) -> Option<i32> {
        self.set_line_running(true);
        self.zone_open(out, beacon::sink::Zone::Output);
        self.mark_cmd(out, &argv.join(" "));
        let _ = out.flush();
        crate::eval::run_program(&mut self.env, argv);
        let stopped = !self.env.jobs().is_empty();
        self.deliver_notes();
        let status = self.exit_code();
        let _ = out.flush();
        self.mark_exit(out, status as i64);
        self.zone_close(out);
        let _ = out.flush();
        if stopped && self.env.exit_requested().is_none() {
            self.set_line_running(false);
            return None;
        }
        Some(status)
    }

    /// Bind a script's positional parameters at the current (global) scope,
    /// mirroring `invoke_function`'s function-scope binding: $0 = the script
    /// path, $1..$N = `args`, $* = the whole args list.
    fn bind_positionals(&mut self, arg0: &str, args: &[String]) {
        self.env.let_set("0", Value::scalar(String::from(arg0)));
        for (i, a) in args.iter().enumerate() {
            let mut name = String::new();
            let _ = core::fmt::write(&mut FmtSink(&mut name), format_args!("{}", i + 1));
            self.env.let_set(name, Value::scalar(a.clone()));
        }
        self.env.let_set("*", Value::list(args.to_vec()));
    }

    /// Only job control hands the terminal over: a console session's children see no
    /// discipline, so its mode never moves here.
    fn set_line_running(&mut self, running: bool) {
        if self.env.job_control.is_none() {
            return;
        }
        self.env.line_running = running;
        if let Some(fd) = self.env.consctl_fd {
            let mode = if running {
                crate::eval::console::CHILD_MODE
            } else {
                crate::eval::console::PROMPT_MODE
            };
            crate::eval::console::set_mode(fd, mode);
        }
    }

    fn emit_prompt(&mut self, out: &mut dyn IoWrite) {
        let p = self.prompt();
        let _ = out.write_all(self.editor.render(&p).as_bytes());
        let _ = out.flush();
    }

    /// Parse + evaluate one accepted line. An error is reported and the
    /// session continues (interactive policy, scripture 8.9). The error
    /// detail lives in `$errstr` (eval_source records parse failures there);
    /// the StatementFlow result is irrelevant at the top level.
    fn run_line(&mut self, line: &str, out: &mut dyn IoWrite) {
        self.env.errstr_mark();
        if let Err(e) = eval_source(&mut self.env, line) {
            let _ = out.write_all((self.error_line(&e) + "\r\n").as_bytes());
            let _ = out.flush();
        }
        // R2-F3: a Ctrl-C that broke a runaway loop set the one-shot
        // interrupt flag, which unwound the eval to here. Clear it so the
        // next command starts clean, and report it in $status (130 = 128 +
        // interrupt, the shell convention).
        if self.env.take_interrupt() {
            self.env.status_set(130);
        }
    }

    /// What the shell says of `e`, typed or in a script: the rich `$errstr` when this error
    /// wrote it (`eval_source` on a parse error, and many evaluator paths). What an earlier
    /// error left there is not this one's message.
    fn error_line(&self, e: &EvalError) -> String {
        let mut line = String::from("ut: ");
        if self.env.errstr_is_fresh() {
            line.push_str(&ansi::shown(self.env.errstr()));
        } else {
            let _ = core::fmt::write(&mut FmtSink(&mut line), format_args!("{:?}", e.kind));
        }
        line
    }

    /// Reclaim finished background jobs and emit their `[N]+ Done` lines
    /// (U-7a). Drives the pure `JobTable` with real reaps: WNOHANG-poll every
    /// live bg pid (the U-7-pre `wait_pid_for` ground truth), feed the
    /// results back via `mark_reaped`, then drain + print the notifications.
    ///
    /// This is the syscall-driven half of job tracking (the table itself is
    /// pure). It runs once per prompt cycle -- ONE WNOHANG poll per live pid,
    /// never a busy-loop, so it cannot starve a child (U-7-pre F1). A bg job
    /// that finishes while the user is idle at the prompt is reported at the
    /// next accepted line; the async-while-idle path (the notes fd in the
    /// poll set) lands at U-7c.
    ///
    /// Public so a non-interactive probe can drive the real reap path
    /// (`/u-job-test`); the interactive shell calls it from `feed`.
    pub fn reap_jobs(&mut self) {
        for line in self.reap_jobs_lines() {
            self.env.emit_line(&line); // PTY-4b: the session terminal, not the UART
        }
    }

    /// `reap_jobs`'s poll-and-mark half with the notification lines RETURNED
    /// rather than printed, so the idle prompt can decide before it prints.
    fn reap_jobs_lines(&mut self) -> Vec<String> {
        // The WNOHANG poll-and-mark half is shared with the `jobs` builtin's
        // refresh (`builtin::reap_background`); the drain-and-print half is the
        // prompt-cycle's own. One poll per live pid -- never a busy-loop.
        builtin::reap_background(&mut self.env);
        self.env.jobs_mut().take_notifications()
    }

    /// Open the shell's own note queue so `on note` / `mask note` handlers
    /// fire and (U-7c-b) Ctrl-C can be forwarded. Best-effort: a failed open
    /// simply leaves note delivery inert (the shell degrades to U-7b
    /// behaviour). Called by the consumer ON-TARGET after `new()` -- `new()`
    /// stays syscall-free so host tests + the bare-spawn boot check pay
    /// nothing. Idempotent in effect (a second open replaces the fd).
    pub fn open_notes(&mut self) {
        if let Ok(n) = libthyla_rs::notes::Notes::open_self() {
            self.env.set_notes(Some(n));
        }
    }

    /// Drain the shell's note queue + fire any `on note` handler whose note
    /// arrived since the last prompt cycle (U-7c). Returns true iff an
    /// unhandled `interrupt` was drained (the LS-8c reactive-cancel signal):
    /// the sync-point callers in `feed` ignore it; `on_notes_ready` uses it.
    /// No-op until `open_notes` runs. Public so a probe can drive delivery
    /// directly.
    pub fn deliver_notes(&mut self) -> bool {
        deliver_pending_notes(&mut self.env)
    }

    /// The raw note-fd index, if the shell's note queue is open (`open_notes`).
    /// The `ut` binary adds this to its poll set (LS-8c) so an async note -- a
    /// finished background job, a Ctrl-C while idle -- wakes the loop. `None` on
    /// the bare-spawn boot check / host paths that never opened the queue.
    pub fn notes_fd(&self) -> Option<i32> {
        use libthyla_rs::poll::AsFd;
        self.env.notes().map(|n| n.as_raw_fd())
    }

    /// The fd the shell's idle loop should POLL for fd-0 input readiness
    /// (item 10). Some(`/dev/pts/<n>ready`) when pts-hosted; None otherwise, so
    /// the caller polls fd 0 itself (the slave answers a poll too, and LS-8a made
    /// the console do so). ut always READS fd 0 regardless.
    pub fn poll_in_fd(&self) -> Option<i32> {
        self.env.job_control.as_ref().and_then(|jc| jc.poll_in_fd)
    }

    /// Service an async wake of the shell's note fd while idle at the prompt
    /// (LS-8c). The `ut` binary's multi-fd poll loop calls this when poll()
    /// reports the note fd ready and no foreground command is running (that
    /// path is `wait_pids_interruptible`, which forwards interrupts to the
    /// child). It reaps any finished background job (`[N]+ Done`), drains the
    /// note queue (firing `on note` handlers), and on an UNHANDLED `interrupt`
    /// abandons the in-progress edit -- the same disposition as the editor's
    /// own 0x03 Cancel -- before repainting the prompt + preserved buffer. A
    /// caught interrupt (an `on note interrupt` body) fires the handler and
    /// leaves the edit intact (the LS-5 catchable-interrupt semantics). The
    /// leading `\r\n` mirrors the Cancel/Accept idiom: it moves off the
    /// in-progress line so the notification + fresh prompt land cleanly.
    pub fn on_notes_ready(&mut self, out: &mut dyn IoWrite) {
        // Decide BEFORE printing what this batch will do. Reap finished bg
        // jobs first (so an `on note child_exit` handler, if any, observes
        // current job state), matching the prompt-cycle order.
        let lines = self.reap_jobs_lines();
        let notes = crate::eval::stmt::drain_pending_notes(&mut self.env);
        let winch = notes.iter().any(|n| n.name == "tty:winch");
        let silent = lines.is_empty()
            && notes
                .iter()
                .all(|n| crate::eval::stmt::note_is_silent(&self.env, n));
        if silent {
            // Nothing to print, nothing to cancel: the prompt stays where it
            // is. (Every pts-hosted shell drew its prompt TWICE at session
            // start: the tile's first CONFIGURE resized the pts, the kernel
            // posted `tty:winch`, and the fresh block below moved the prompt
            // to a new line for a note that printed nothing.) A resize
            // re-learns the width and redraws the prompt in place -- the
            // editor had no resize consumer before.
            let _ = crate::eval::stmt::dispatch_notes(&mut self.env, &notes);
            if winch {
                self.probe_winsize(out);
                self.emit_prompt(out);
            }
            return;
        }
        // The terminal has cut the edit's rows anew already.
        if winch && self.follows_width {
            self.learn_width();
        }
        self.leave_edit(out);
        for line in &lines {
            self.env.emit_line(line); // PTY-4b: the session terminal, not the UART
        }
        // A handler may run a job, and a job writes its own modes once it is running.
        self.set_line_running(true);
        let interrupted = crate::eval::stmt::dispatch_notes(&mut self.env, &notes);
        self.set_line_running(false);
        if interrupted {
            self.end_edit();
            self.editor.reset();
        }
        // The batch may hold a tty:winch beside what was printed.
        if self.follows_width {
            self.learn_width();
        }
        // The leading `\r\n` + any notification moved the cursor to a fresh
        // line the editor did not see -> redraw the prompt as a fresh block.
        // A handler can have left the last line of its output unfinished.
        self.fresh_row(out);
        self.editor.reset_render_position();
        self.emit_prompt(out);
    }
}

// DISPLAY-MODES.md section 3.4: pull the trailing `winsize <cols> <rows>` out
// of a cons/ptyfs ctl render. Both surfaces share the token by design
// (kernel/cons.c:2176 "parser parity, pouch 0021's strstr(buf, "winsize ")"),
// so one parser serves the console `/dev/winsize` line ("winsize C R\n") and
// the pts ctl line ("+icanon ... +onlcr winsize C R\n"). Returns the first
// pair; None if the token or either decimal is absent/malformed. `pub` so the
// in-guest /u-repl-test gate can exercise it (this crate's #[cfg(test)] cases
// document but do not execute -- they are no_std).
pub fn parse_winsize(buf: &[u8]) -> Option<(u32, u32)> {
    let needle = b"winsize ";
    let pos = buf.windows(needle.len()).position(|w| w == needle)?;
    let rest = &buf[pos + needle.len()..];
    let mut toks = rest.split(|&b| b == b' ' || b == b'\n' || b == b'\r');
    let cols = scan_u32(toks.next()?)?;
    let rows = scan_u32(toks.next()?)?;
    Some((cols, rows))
}

// Decimal ASCII -> u32, rejecting empty / non-digit / overflow (a malformed
// winsize must leave the width unknown, never guess).
fn scan_u32(tok: &[u8]) -> Option<u32> {
    if tok.is_empty() {
        return None;
    }
    let mut v: u32 = 0;
    for &b in tok {
        if !b.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((b - b'0') as u32)?;
    }
    Some(v)
}

// core::fmt::Write adapter so error_line can format an EvalErrorKind (Debug)
// into the diagnostic String without pulling alloc::format into every path.
struct FmtSink<'a>(&'a mut String);
impl core::fmt::Write for FmtSink<'_> {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        self.0.push_str(s);
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec::Vec;

    // Feed a script through a fresh REPL, capturing rendering into a Vec.
    // Returns (exit_code_option, sink_bytes).
    fn drive(chunks: &[&[u8]]) -> (Repl, Option<i32>, Vec<u8>) {
        let mut repl = Repl::new();
        let mut sink: Vec<u8> = Vec::new();
        let mut exit = None;
        for ch in chunks {
            if let Some(code) = repl.feed(ch, &mut sink) {
                exit = Some(code);
                break;
            }
        }
        (repl, exit, sink)
    }

    // DISPLAY-MODES.md section 3.4: parse_winsize serves BOTH ctl renders.
    #[test]
    fn parse_winsize_console_and_pts_and_malformed() {
        // The console `/dev/winsize` line.
        assert_eq!(parse_winsize(b"winsize 80 24\n"), Some((80, 24)));
        // The serial posture -- 0 0 parses (the caller treats it as unknown).
        assert_eq!(parse_winsize(b"winsize 0 0\n"), Some((0, 0)));
        // The pts ldisc ctl render -- winsize is the TRAILING token.
        assert_eq!(
            parse_winsize(b"+icanon +echo +isig +icrnl +onlcr winsize 132 43\n"),
            Some((132, 43))
        );
        // No token at all -> unknown.
        assert_eq!(parse_winsize(b"+icanon +echo +isig +icrnl +onlcr\n"), None);
        // A non-digit / empty second field -> unknown, never a guess.
        assert_eq!(parse_winsize(b"winsize 80 x\n"), None);
        assert_eq!(parse_winsize(b"winsize 80 \n"), None);
        assert_eq!(parse_winsize(b"winsize  24\n"), None);
        // u16 max fits; a value past u32 rejects rather than wrapping.
        assert_eq!(parse_winsize(b"winsize 65535 65535\n"), Some((65535, 65535)));
        assert_eq!(parse_winsize(b"winsize 99999999999 24\n"), None);
    }

    /// What a command wrote, and then the prompt after it, on a screen of
    /// `cols`x4: the rows, the cursor's row, and which rows run into the next.
    fn prompt_after(said: &[u8], cols: usize, width: Option<usize>) -> (Vec<String>, usize, Vec<bool>) {
        let mut repl = Repl::new();
        if let Some(w) = width {
            repl.editor.set_cols(w);
        }
        let mut sink: Vec<u8> = Vec::new();
        repl.fresh_row(&mut sink);
        repl.emit_prompt(&mut sink);
        let mut vt = vt::Vt::new(cols, 4);
        vt.feed(said);
        vt.feed(&sink);
        let rows = (0..vt.rows)
            .map(|r| {
                let s: String = vt.cells[r * cols..(r + 1) * cols].iter().map(|c| c.ch).collect();
                String::from(s.trim_end())
            })
            .collect();
        (rows, vt.cy, vt.wrapped().to_vec())
    }

    /// A session of `cols` columns (a screen of 80 where the shell knows none), fed
    /// `reads` one after the other: the rows, the cursor, and what was written.
    fn screen_after(reads: &[&[u8]], width: Option<usize>) -> (Vec<String>, (usize, usize), Vec<u8>) {
        let mut repl = Repl::new();
        if let Some(w) = width {
            repl.editor.set_cols(w);
        }
        let mut sink: Vec<u8> = Vec::new();
        repl.draw_prompt(&mut sink);
        for r in reads {
            if repl.feed(r, &mut sink).is_some() {
                break;
            }
        }
        let cols = width.unwrap_or(80);
        let mut vt = vt::Vt::new(cols, 12);
        vt.feed(&sink);
        let row = |r: usize| -> String { vt.cells[r * cols..(r + 1) * cols].iter().map(|c| c.ch).collect() };
        ((0..vt.rows).map(|r| String::from(row(r).trim_end())).collect(), (vt.cx, vt.cy), sink)
    }

    #[test]
    fn a_line_that_comes_with_its_enter_is_on_the_screen() {
        for width in [None, Some(40)] {
            let prompt = screen_after(&[], width).0[0].clone();
            let (rows, (_, cy), _) = screen_after(&[b"let x = 1\rlet y = 2\r"], width);
            for (row, typed) in [(0, "let x = 1"), (1, "let y = 2")] {
                assert!(rows[row].starts_with(&prompt) && rows[row].ends_with(typed), "{width:?}: {rows:?}");
            }
            assert_eq!((rows[2].as_str(), cy), (prompt.as_str(), 2), "{width:?}: {rows:?}");
        }
    }

    #[test]
    fn a_read_of_many_bytes_leaves_the_screen_of_as_many_reads() {
        let typed: [&[u8]; 14] = [
            b"let x = 1",
            b"let x = 1\r",
            b"let a = 1\nlet b = 2\rlet c",
            "let p = \u{17e}lu\u{165}\u{fd}\r".as_bytes(),
            b"let long = aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\rlet d = 4",
            b"let x = 1\r\x1b[A\r",
            b"let x = 1\r\x1b[A\x1b[D2\r",
            b"gone\x03let y = 2\r",
            b"abcd\x7f\x7f\x01le\x05\x15let z = 3\r",
            b"let x = 1\rabc\x0cdef",
            b"abc\x1bpdef",
            b"let x = 1\r\x12let\r",
            b"let x = 1\r\x12le\x07t\x03",
            b"let x = 1\rexit\r",
        ];
        for width in [None, Some(20), Some(40)] {
            for t in typed {
                let single: Vec<&[u8]> = t.chunks(1).collect();
                let (one, many) = (screen_after(&[t], width), screen_after(&single, width));
                let said = String::from_utf8_lossy(t);
                assert_eq!((&one.0, one.1), (&many.0, many.1), "{width:?} {said:?}");
                assert!(one.2.len() <= many.2.len(), "{width:?} {said:?}: it writes more");
            }
        }
    }

    const WIDE: &[u8] = b"let x = aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

    fn joined(parts: &[&[u8]]) -> Vec<u8> {
        parts.concat()
    }

    #[test]
    fn what_follows_an_edit_begins_below_all_of_it() {
        // (the edit, from where in it, the width, and the rows that it takes)
        let edits: [(&[u8], &[u8], Option<usize>, usize); 5] = [
            (WIDE, b"\x01", Some(20), 3),
            (WIDE, b"\x01\x06\x06", Some(40), 2),
            (WIDE, b"", Some(20), 3),
            (b"let l = 'a\rb\rc'", b"\x1b[A\x1b[A", Some(20), 3),
            (b"let l = 'a\rb\rc'", b"\x1b[A", None, 3),
        ];
        for (typed, back, width, rows) in edits {
            let (before, (_, cy), _) = screen_after(&[&joined(&[typed, back])], width);
            assert_eq!(before.iter().rposition(|r| !r.is_empty()), Some(rows - 1), "{width:?}: {before:?}");
            assert!(back.is_empty() || cy + 1 < rows, "premise: the cursor stands above the last of {rows} rows");
            let prompt = screen_after(&[], width).0[0].clone();
            for end in [b"\r", b"\x03"] {
                let (after, (_, cy), _) = screen_after(&[&joined(&[typed, back, end])], width);
                assert_eq!(after[..rows], before[..rows], "{width:?} {end:?}: the command is written over");
                assert_eq!((after[rows].as_str(), cy), (prompt.as_str(), rows), "{width:?} {end:?}: {after:?}");
            }
        }
    }

    #[test]
    fn an_edit_that_gets_shorter_takes_its_rows_away() {
        for width in [None, Some(20)] {
            let (one, at, _) = screen_after(&[b"let l = 'a"], width);
            for keys in [&b"\rb\x7f\x7f"[..], b"\rb\rc\x7f\x7f\x7f\x7f", b"\r\r\r\x7f\x7f\x7f"] {
                let (rows, back, _) = screen_after(&[&joined(&[b"let l = 'a", keys])], width);
                assert_eq!((&rows, back), (&one, at), "{width:?} {:?}", String::from_utf8_lossy(keys));
            }
            // The search is one row over what were three, and gives them back.
            let (three, at, _) = screen_after(&[b"let l = 'a\rb\rc"], width);
            let (found, _, _) = screen_after(&[b"let l = 'a\rb\rc\x12"], width);
            assert!(found.iter().all(|r| !r.contains("let l")), "{width:?}: {found:?}");
            let (rows, back, _) = screen_after(&[b"let l = 'a\rb\rc\x12\x03"], width);
            assert_eq!((rows, back), (three, at), "{width:?}");
        }
    }

    #[test]
    fn a_notice_stands_below_the_edit_and_the_edit_is_drawn_again() {
        let mut repl = Repl::new();
        repl.editor.set_cols(20);
        let mut sink: Vec<u8> = Vec::new();
        repl.draw_prompt(&mut sink);
        let _ = repl.feed(&joined(&[WIDE, b"\x01"]), &mut sink);
        repl.notice("said", &mut sink);
        let mut vt = vt::Vt::new(20, 12);
        vt.feed(&sink);
        let row = |r: usize| -> String { vt.cells[r * 20..(r + 1) * 20].iter().map(|c| c.ch).collect() };
        assert_eq!(row(3).trim_end(), "said");
        for r in 0..3 {
            assert!(!row(r).trim_end().is_empty() && row(r) == row(r + 4), "row {r} of the edit, above and below");
        }
        assert_eq!(vt.cy, 4, "and the cursor is where it was in it");
    }

    #[test]
    fn a_window_that_changes_its_width_keeps_what_stands_above_the_edit() {
        for (rich, from, to) in [(false, 40, 20), (true, 40, 20), (false, 20, 40), (true, 20, 40), (true, 27, 20)] {
            // An edit that a note takes away is left from its last row; the cursor stands in its first.
            for (notes, end) in [(&["tty:winch"][..], &b""[..]), (&["tty:winch", "interrupt"], b"\x01")] {
                // The blanks at its end are text to a terminal that is sent frames, and none to another.
                for blanks in 0..=20 {
                    let typed = joined(&[b"let x = aaaaaaaaaaaaaaaaaaaa", &b" ".repeat(blanks), end]);
                    let mut repl = Repl::new();
                    repl.set_beacon_rich(rich);
                    (repl.follows_width, repl.screen_is) = (true, Some((from as u32, 24)));
                    repl.editor.set_cols(from);
                    let mut vt = vt::Vt::new(from, 24);
                    vt.set_capture_events(rich);
                    vt.feed(b"above\r\n");
                    let mut sink: Vec<u8> = Vec::new();
                    repl.draw_prompt(&mut sink);
                    let _ = repl.feed(&typed, &mut sink);
                    vt.feed(&sink);
                    vt.resize(to, 24);
                    let rows = |vt: &vt::Vt| -> Vec<String> {
                        let row = |r: usize| vt.cells[r * to..(r + 1) * to].iter().map(|c| c.ch).collect::<String>();
                        (0..24).map(|r| String::from(row(r).trim_end())).collect()
                    };
                    let cut = rows(&vt);
                    let used = cut.iter().rposition(|r| !r.is_empty()).unwrap() + 1;
                    repl.screen_is = Some((to as u32, 24));
                    notes.iter().for_each(|n| repl.env_mut().defer_note(note(n)));
                    sink.clear();
                    repl.on_notes_ready(&mut sink);
                    vt.feed(&sink);
                    let (now, case) = (rows(&vt), alloc::format!("rich {rich}, {from} to {to}, {notes:?}, {blanks} blanks"));
                    assert_eq!(now[..used], cut[..used], "{case}");
                    let prompt = &cut[1][..cut[1].find("let").unwrap()];
                    let prompts = now.iter().filter(|r| r.starts_with(prompt.trim_end())).count();
                    assert_eq!(prompts, notes.len(), "{case}: {now:?}");
                }
            }
        }
    }

    #[test]
    fn a_search_wider_than_the_screen_leaves_nothing_behind() {
        let ran = joined(&[WIDE, b"\r"]);
        let (start, (_, top), _) = screen_after(&[&ran], Some(20));
        for keys in [&b"\x12"[..], b"\x12l", b"\x12let x", b"\x12let xyz", b"\x12let x\x7f\x7f"] {
            let (rows, _, _) = screen_after(&[&joined(&[&ran, keys])], Some(20));
            assert_eq!(rows[..top], start[..top], "{keys:?}: what stood above it");
            let text: String = rows[top..].concat();
            assert_eq!(text.matches("reverse-i-search").count(), 1, "{keys:?}: {rows:?}");
        }
        // Left again, it gives the edit back as it was, also one of several rows.
        for typed in [&b"abc"[..], WIDE, b"let l = 'a\rb\rc"] {
            let (before, at, _) = screen_after(&[&joined(&[&ran, typed])], Some(20));
            let (after, back, _) = screen_after(&[&joined(&[&ran, typed, b"\x12let\x03"])], Some(20));
            assert_eq!((after, back), (before, at), "{:?}", String::from_utf8_lossy(typed));
        }
        // Its Enter runs the match, and what follows begins below all its rows.
        let (seen, _, _) = screen_after(&[&joined(&[&ran, b"\x12let"])], Some(20));
        let rows = seen.iter().rposition(|r| !r.is_empty()).unwrap() + 1;
        let (after, (_, cy), _) = screen_after(&[&joined(&[&ran, b"\x12let\r"])], Some(20));
        assert_eq!((&after[..rows], cy), (&seen[..rows], rows));
        assert_eq!(after[rows], start[top]);
    }

    /// A screen of `cols` by `rows` that says its size, with `above` lines on it, and
    /// `keys` typed at the prompt below them: its rows, the cursor's, and the session.
    fn screen_of(cols: usize, rows: usize, above: usize, keys: &[u8]) -> (Vec<String>, usize, Repl) {
        let mut repl = Repl::new();
        let mut sink: Vec<u8> = (0..above).flat_map(|n| alloc::format!("above {n}\r\n").into_bytes()).collect();
        repl.editor.asks_size();
        let _ = repl.feed(alloc::format!("\x1b[{rows};{cols}R").as_bytes(), &mut sink);
        assert_eq!(repl.editor.cols(), Some(cols));
        repl.draw_prompt(&mut sink);
        let _ = repl.feed(keys, &mut sink);
        let mut vt = vt::Vt::new(cols, rows);
        vt.feed(&sink);
        (rows_of(&vt), vt.cy, repl)
    }

    fn rows_of(vt: &vt::Vt) -> Vec<String> {
        let row = |r: usize| vt.cells[r * vt.cols..(r + 1) * vt.cols].iter().map(|c| c.ch).collect::<String>();
        (0..vt.rows).map(|r| String::from(row(r).trim_end())).collect()
    }

    #[test]
    fn a_low_screen_shows_the_last_rows_of_a_high_one() {
        let mut taller = 0;
        for edit in [&b"let x = 1"[..], WIDE, b"let l = 'a\rb\rc\rd\re"] {
            for end in [&b""[..], b"\x01", b"\x01\x03", b"\x1b[A\x1b[A\x03", b"\x03let y = 2\r"] {
                for (rows, above) in [(3, 0), (3, 5), (4, 1), (6, 3), (6, 5), (12, 12)] {
                    let keys = joined(&[edit, end]);
                    let (high, at, _) = screen_of(20, 60, above, &keys);
                    let (low, cy, _) = screen_of(20, rows, above, &keys);
                    let used = high.iter().rposition(|r| !r.is_empty()).unwrap() + 1;
                    let top = used.saturating_sub(rows);
                    let case = alloc::format!("{:?}, {rows} rows, {above} above", String::from_utf8_lossy(&keys));
                    assert_eq!(low[..], high[top..top + rows], "{case}");
                    taller += usize::from(at < top);
                    assert_eq!(cy, at.saturating_sub(top), "{case}: the cursor");
                }
            }
        }
        assert!(taller > 0, "premise: an edit that is higher than its screen");
    }

    #[test]
    fn a_row_that_is_full_keeps_its_last_letter_when_the_edit_gets_shorter() {
        let full = joined(&[b"let l = 'q\r", &[b'z'; 75], b"!"]);
        let (two, _, _) = screen_after(&[&full], None);
        assert!(two[1].ends_with("z!") && two[1].chars().count() == 80, "premise: a full row: {two:?}");
        let (rows, _, _) = screen_after(&[&joined(&[&full, b"\r\x7f"])], None);
        assert_eq!(rows, two);
        // The same for a search over an edit of more rows.
        let head = "(reverse-i-search)`end': ".len();
        let ran = joined(&[b"let v = ", &alloc::vec![b'v'; 80 - head - 11], b"end\r"]);
        let (rows, _, _) = screen_after(&[&joined(&[&ran, b"let l = 'a\rb\rc\x12end"])], None);
        assert!(rows[1].ends_with("vend") && rows[1].chars().count() == 80, "{rows:?}");
        assert!(rows[2..].iter().all(|r| r.is_empty()), "{rows:?}");
    }

    #[test]
    fn a_search_shows_what_fits_and_says_what_is_missing() {
        let ran = b"let many = 'to 0\rline 1\rline 2\rline 3\rline 4\rline 5\rline 6\rline 7'\r";
        let whole = screen_of(60, 40, 0, &joined(&[ran, b"\x12to"])).0;
        let query = |rows: &[String]| rows.iter().position(|r| r.starts_with("(reverse-i-search)`to'"));
        let at = query(&whole).unwrap();
        assert!((0..8).all(|n| whole[at + n].contains(if n == 0 { "to 0" } else { "line" })), "{whole:?}");
        for rows in 1..=12 {
            let (seen, cy, _) = screen_of(60, rows, 3, &joined(&[ran, b"\x12to"]));
            let top = query(&seen).unwrap_or_else(|| panic!("{rows} rows, and no query: {seen:?}"));
            assert_eq!(cy, top, "{rows} rows: the cursor is in the query");
            let last = seen[top..].iter().rposition(|r| !r.is_empty()).unwrap();
            let text: String = seen[top..].join("\n");
            assert_eq!(text.matches("line ").count() + 1, (last + 1).min(8), "{rows} rows: {seen:?}");
            match 7 - last {
                0 => assert!(!text.contains("[+") && text.ends_with("line 7'") || rows > 8, "{seen:?}"),
                1 => assert!(text.ends_with(" [+1 line]"), "{seen:?}"),
                n => assert!(text.ends_with(&alloc::format!(" [+{n} lines]")), "{seen:?}"),
            }
            assert_eq!(last + 1, rows.min(8), "{rows} rows: no more than needed is left out");
        }
        // Where the mark itself goes over a row's end it has its room too.
        for cols in 36..60 {
            for rows in 2..=8 {
                let (seen, _, _) = screen_of(cols, rows, 3, &joined(&[ran, b"\x12to"]));
                let top = query(&seen).unwrap_or_else(|| panic!("{cols}x{rows}: no query: {seen:?}"));
                let text = seen[top..].concat().replace(' ', "");
                let shown = text.matches("line").count() + 1 - usize::from(text.contains("[+"));
                let said = match 8 - shown {
                    0 => String::from("line7'"),
                    1 => String::from("[+1line]"),
                    n => alloc::format!("[+{n}lines]"),
                };
                assert!(text.ends_with(&said), "{cols}x{rows}, {shown} shown: {seen:?}");
            }
        }
        // A line that alone has no room goes on with dots, and a wide letter or one with a mark is not cut.
        for unit in ["abcdefg", "\u{4e2d}", "e\u{301}x"] {
            let long = joined(&[b"let one = 'to ", unit.repeat(120).as_bytes(), b"\rx'\r\x12to"]);
            for (cols, rows) in [(40, 2), (40, 3), (39, 3), (41, 4)] {
                let (seen, _, _) = screen_of(cols, rows, 3, &long);
                assert_eq!(query(&seen), Some(0), "{seen:?}");
                let text: String = seen.concat();
                assert!(text.ends_with("... [+1 line]"), "{unit} {cols}x{rows}: {seen:?}");
                assert!(seen[rows - 1].chars().count() > 1, "{unit} {cols}x{rows}: the rows are used");
            }
        }
        // Without a width: the first line, and how many it goes on for.
        let (seen, _, _) = screen_after(&[&joined(&[ran, b"\x12to"])], None);
        let row = seen.iter().find(|r| r.starts_with("(reverse-i-search)`to'")).unwrap();
        assert!(row.ends_with("to 0 [+7 lines]"), "{row}");
        assert_eq!(seen.iter().filter(|r| r.contains("line 1")).count(), 1, "the command that ran, and no more");
    }

    #[test]
    fn a_window_that_gets_lower_keeps_the_search_on_it() {
        let ran = b"let many = 'to 0\rline 1\rline 2\rline 3\rline 4\rline 5\rline 6\rline 7'\r";
        let mut repl = Repl::new();
        (repl.follows_width, repl.screen_is) = (true, Some((60, 24)));
        let mut sink: Vec<u8> = Vec::new();
        assert!(repl.learn_width());
        repl.draw_prompt(&mut sink);
        let _ = repl.feed(&joined(&[ran, b"\x12to"]), &mut sink);
        let mut vt = vt::Vt::new(60, 24);
        vt.feed(&sink);
        assert!(rows_of(&vt).iter().any(|r| r.contains("line 7'")) && !rows_of(&vt).concat().contains("[+"));
        vt.resize(60, 5);
        repl.screen_is = Some((60, 5));
        repl.env_mut().defer_note(note("tty:winch"));
        sink.clear();
        repl.on_notes_ready(&mut sink);
        vt.feed(&sink);
        let rows = rows_of(&vt);
        assert!(rows.iter().any(|r| r.starts_with("(reverse-i-search)`to'")), "{rows:?}");
        assert!(rows.concat().ends_with("[+3 lines]"), "{rows:?}");
    }

    #[test]
    fn a_job_that_ends_during_an_edit_is_reported_below_all_of_it() {
        let mut repl = Repl::new();
        repl.editor.set_cols(20);
        let mut sink: Vec<u8> = Vec::new();
        repl.draw_prompt(&mut sink);
        let _ = repl.feed(&joined(&[WIDE, b"\x01"]), &mut sink);
        let mut vt = vt::Vt::new(20, 12);
        vt.feed(&sink);
        let before = rows_of(&vt);
        assert!(vt.cy == 0 && !before[2].is_empty(), "premise: three rows, and the cursor in the first: {before:?}");
        // Pid 1 is no child of the tests, so the shell takes it for gone.
        repl.env_mut().jobs_mut().add(alloc::vec![1], String::from("sleep 1"));
        repl.env_mut().defer_note(note("child_exit"));
        sink.clear();
        repl.on_notes_ready(&mut sink);
        vt.feed(&sink);
        let after = rows_of(&vt);
        assert!(repl.env_mut().jobs_mut().is_empty(), "the job was reported");
        assert_eq!(after[..3], before[..3], "the edit is written over");
        let again = (3..12).rfind(|r| after[*r] == before[0]).expect("the edit is drawn again");
        assert_eq!((&after[again..again + 3], vt.cy), (&before[..3], again), "{after:?}");
    }

    #[test]
    fn a_menus_strip_goes_with_the_menu() {
        let screen = |keys: &[u8], notice: bool| {
            let (mut repl, mut sink) = (Repl::new(), Vec::new());
            repl.editor.set_cols(40);
            let names = ["apple", "apricot"].map(String::from).to_vec();
            let source = crate::line_editor::StaticCompletionSource::new(names);
            repl.editor.set_completion_source(alloc::boxed::Box::new(source));
            repl.draw_prompt(&mut sink);
            let _ = repl.feed(keys, &mut sink);
            if notice {
                repl.notice("said", &mut sink);
            }
            let mut vt = vt::Vt::new(40, 8);
            vt.feed(&sink);
            rows_of(&vt)
        };
        let strips = |rows: &[String]| rows.iter().filter(|r| r.contains("apple  apricot")).count();
        let open = screen(b"ap\t", false);
        assert_eq!((strips(&open), open[0].ends_with("apple")), (1, true), "premise: {open:?}");
        // A key that leaves the menu, also one that has nothing to do at the line's end.
        for key in [&b"\x1b[C"[..], b"\x05", b"\x1b[3~", b"\x1b[D", b"x"] {
            let rows = screen(&joined(&[b"ap\t", key]), false);
            assert_eq!(strips(&rows), 0, "{key:?}: {rows:?}");
            assert!(rows[0].contains("apple"), "{key:?}: {rows:?}");
        }
        // What is said during the menu takes the row of its strip, which is drawn again below.
        let rows = screen(b"ap\t", true);
        assert_eq!((rows[1].as_str(), strips(&rows)), ("said", 1), "{rows:?}");
        assert_eq!((&rows[2], &rows[3]), (&open[0], &open[1]), "{rows:?}");
    }

    #[test]
    fn a_long_read_without_a_control_byte_is_drawn_once() {
        let draws = |typed: &[u8]| {
            let (idle, said) = (screen_after(&[], Some(40)), screen_after(&[typed], Some(40)));
            // The prompt is painted in pieces: count its last sign.
            let sign = idle.0[0].chars().last().unwrap();
            assert!(!sign.is_alphanumeric() && said.2.starts_with(&idle.2));
            String::from_utf8_lossy(&said.2[idle.2.len()..]).matches(sign).count()
        };
        assert_eq!(draws(&[b'x'; 200]), 1);
        assert_eq!(draws(b"xxxx\x05yyyy"), 2, "what stands before the key, and the whole");
        assert_eq!(draws(b"let x = 1\r"), 2, "the line, and the next prompt");
        assert_eq!(draws(b""), 0);
    }

    #[test]
    fn a_last_line_without_a_line_break_stays_above_the_prompt() {
        let prompt = prompt_after(b"", 20, Some(20)).0[0].clone();
        assert!(!prompt.is_empty() && prompt.len() < 20, "premise: a prompt of one row");
        // (what the command wrote, the rows above the prompt)
        let cases: [(&[u8], &[&str]); 8] = [
            (b"", &[]),
            (b"one\r\n", &["one"]),
            (b"one", &["one"]),
            (b"one\r\ntwo", &["one", "two"]),
            (b"x", &["x"]),
            (b"1234567890123456789", &["1234567890123456789"]),
            // A row filled to its edge, and one that has gone round it.
            (b"12345678901234567890", &["12345678901234567890"]),
            (b"12345678901234567890ab", &["12345678901234567890", "ab"]),
        ];
        for (said, above) in cases {
            let (rows, cy, wrapped) = prompt_after(said, 20, Some(20));
            let mut want: Vec<String> = above.iter().map(|s| String::from(*s)).collect();
            want.push(prompt.clone());
            assert_eq!(&rows[..want.len()], &want[..], "after {:?}", String::from_utf8_lossy(said));
            assert_eq!(cy, above.len(), "the cursor is on the prompt's row");
            assert!(rows[want.len()..].iter().all(|r| r.is_empty()));
            // The prompt is no part of the line above it.
            assert!(above.is_empty() || !wrapped[above.len() - 1], "after {:?}", said);
        }
        // Margins that a program switched off and left so.
        assert_eq!(prompt_after(b"one\x1b[?7l", 20, Some(20)).0[..2], [String::from("one"), prompt]);
        // A row that went round its edge is still one line with its rest.
        assert!(prompt_after(b"12345678901234567890ab", 20, Some(20)).2[0]);
    }

    #[test]
    fn a_last_line_at_the_bottom_of_the_screen_scrolls_up_for_the_prompt() {
        let (rows, cy, wrapped) = prompt_after(b"a\r\nb\r\nc\r\nlast", 20, Some(20));
        assert_eq!(&rows[..3], ["b", "c", "last"]);
        assert_eq!((cy, wrapped[2]), (3, false));
        // One that ended with a line break leaves no empty row behind it.
        let (rows, cy, _) = prompt_after(b"a\r\nb\r\nc\r\n", 20, Some(20));
        assert_eq!(&rows[..3], ["a", "b", "c"]);
        assert_eq!(cy, 3);
    }

    #[test]
    fn colours_that_a_command_left_behind_do_not_fill_the_row() {
        let mut repl = Repl::new();
        repl.editor.set_cols(20);
        let mut sink: Vec<u8> = Vec::new();
        repl.fresh_row(&mut sink);
        let mut vt = vt::Vt::new(20, 4);
        let plain = vt.cells[19].bg;
        vt.feed(b"\x1b[41mred");
        assert_ne!(vt.cells[0].bg, plain, "premise: the command's own cells have it");
        vt.feed(&sink);
        assert!(vt.cells[3..].iter().all(|c| c.bg == plain));
    }

    #[test]
    fn the_terminals_answer_to_the_shells_question_is_its_size() {
        let (mut repl, mut sink) = (Repl::new(), Vec::new());
        repl.probe_winsize(&mut sink);
        assert!(sink.ends_with(b"\x1b[6n\x1b[u"), "no file has the size, so the terminal is asked");
        let _ = repl.feed(b"\x1b[24;80R", &mut sink);
        assert_eq!(repl.editor.cols(), Some(80));
        let _ = repl.feed(b"\x1b[7;9R", &mut sink);
        assert_eq!(repl.editor.cols(), Some(80), "nobody asked for this one");
    }

    #[test]
    fn an_unknown_width_or_one_that_no_screen_has_writes_nothing() {
        let mut sink: Vec<u8> = Vec::new();
        let mut repl = Repl::new();
        repl.fresh_row(&mut sink);
        repl.editor.set_cols(4097);
        repl.fresh_row(&mut sink);
        repl.editor.set_cols(usize::MAX);
        repl.fresh_row(&mut sink);
        assert!(sink.is_empty());
        repl.editor.set_cols(4096);
        repl.fresh_row(&mut sink);
        assert_eq!(sink.len(), 4096 + 9);
    }

    fn pts_session() -> crate::eval::env::JobControlState {
        crate::eval::env::JobControlState { own_pgid: 7, found_pgid: None, pts_n: 0, poll_in_fd: None }
    }

    #[test]
    fn only_a_screen_with_a_right_edge_gets_blanks() {
        let blanks = |rich: bool, session: bool, terminal: bool| {
            let mut repl = Repl::new();
            repl.editor.set_cols(20);
            repl.set_beacon_rich(rich);
            repl.set_on_terminal(terminal);
            repl.env.job_control = session.then(pts_session);
            let mut sink: Vec<u8> = Vec::new();
            repl.fresh_row(&mut sink);
            !sink.is_empty()
        };
        assert!(blanks(false, false, true), "the console's grid, a serial terminal");
        assert!(blanks(false, true, true) && blanks(true, true, true), "a terminal of its own, a tile");
        assert!(!blanks(true, false, true), "the console's screen is a transcript");
        assert!(!blanks(false, false, false) && !blanks(true, true, false), "a file");
    }

    #[test]
    fn a_job_that_is_done_is_reported_on_a_row_of_its_own() {
        let mut repl = Repl::new();
        repl.editor.set_cols(20);
        let mut quiet: Vec<u8> = Vec::new();
        let _ = repl.feed(b"x = 1\r", &mut quiet);
        // Pid 1 is no child of the tests, so the shell takes it for gone.
        repl.env_mut().jobs_mut().add(alloc::vec![1], String::from("sleep 1"));
        let mut out: Vec<u8> = Vec::new();
        let _ = repl.feed(b"x = 1\r", &mut out);
        let blanks = alloc::format!("{}\r", " ".repeat(20));
        let count = |v: &[u8], s: &str| String::from_utf8_lossy(v).matches(s).count();
        assert_eq!((count(&quiet, &blanks), count(&out, &blanks)), (1, 2), "before the report, and before the prompt");
        // The prompt begins with a `\r` of its own; the report does not erase.
        let erased = alloc::format!("{blanks}\x1b[J");
        assert_eq!((count(&quiet, &erased), count(&out, &erased)), (0, 1), "the blanks before a report are no text");
        // Where no blanks are written, the report brings no erase of its own.
        repl.set_on_terminal(false);
        let mut plain: Vec<u8> = Vec::new();
        let _ = repl.feed(b"x = 1\r", &mut plain);
        repl.env_mut().jobs_mut().add(alloc::vec![1], String::from("sleep 1"));
        let mut file: Vec<u8> = Vec::new();
        let _ = repl.feed(b"x = 1\r", &mut file);
        assert!(repl.env_mut().jobs_mut().is_empty(), "the job was reported");
        assert_eq!((count(&file, &blanks), count(&file, "\x1b[J")), (0, count(&plain, "\x1b[J")));
    }

    #[test]
    fn what_a_notes_handler_wrote_is_not_erased_either() {
        let mut repl = Repl::new();
        repl.editor.set_cols(20);
        repl.env_mut().defer_note(note("interrupt"));
        let mut out: Vec<u8> = Vec::new();
        repl.on_notes_ready(&mut out);
        let s = String::from_utf8_lossy(&out).into_owned();
        let blanks = alloc::format!("{}\r", " ".repeat(20));
        assert_eq!(s.matches(&blanks).count(), 1, "{s:?}");
        assert!(s.find(&blanks) < s.find("\r\x1b[J"), "before the prompt: {s:?}");
    }

    #[test]
    fn the_fresh_row_belongs_to_the_command_and_not_to_the_prompt() {
        let blanks = alloc::format!("\x1b[m\x1b[?7h{}\r", " ".repeat(30));
        let mut repl = Repl::new();
        repl.set_beacon_rich(true);
        repl.env.job_control = Some(pts_session());
        repl.editor.set_cols(30);
        let mut out: Vec<u8> = Vec::new();
        let _ = repl.feed(b"x = 1\r", &mut out);
        let s = String::from_utf8_lossy(&out).into_owned();
        let at = |needle: &str| s.find(needle).unwrap_or_else(|| panic!("{needle:?} in {s:?}"));
        assert_eq!(s.matches(&blanks).count(), 1, "once for a command, not at each key");
        assert!(at("zone;k=output") < at(&blanks) && at(&blanks) < at("mark;k=exit"));
        assert!(at("mark;k=exit") < s.rfind("zone;k=prompt").unwrap());
        // The first prompt, which no command of this shell stands before.
        let mut first: Vec<u8> = Vec::new();
        repl.draw_prompt(&mut first);
        let first = String::from_utf8_lossy(&first).into_owned();
        assert!(first.starts_with(&blanks) && first.matches(&blanks).count() == 1, "{first:?}");
        // A plain sink gets the same bytes without the frames.
        let mut plain = Repl::new();
        plain.editor.set_cols(30);
        let mut bare: Vec<u8> = Vec::new();
        let _ = plain.feed(b"x = 1\r", &mut bare);
        assert!(String::from_utf8_lossy(&bare).contains(&blanks));
    }

    #[test]
    fn a_rich_prompt_reports_the_cwd_as_osc7_inside_its_zone() {
        // H-3d: the report follows the prompt zone's open (inside it) and
        // names the session's cwd as a file://localhost URL; a plain-tier
        // sink sees neither.
        let mut repl = Repl::new();
        repl.set_beacon_rich(true);
        let mut sink: Vec<u8> = Vec::new();
        repl.draw_prompt(&mut sink);
        let s = String::from_utf8_lossy(&sink).into_owned();
        let zone = s.find("\x1b]1936;v1;zone;k=prompt\x1b\\").expect("the prompt zone");
        let osc7 = s.find("\x1b]7;file://localhost").expect("the cwd report");
        assert!(osc7 > zone, "the report rides inside the prompt zone");
        let cwd = repl.env().cwd();
        let want = if cwd.is_empty() { "/" } else { cwd };
        let tail = &s[osc7..];
        assert!(
            tail.starts_with(&alloc::format!("\x1b]7;file://localhost{}\x1b\\", want)),
            "report {:?} names the cwd {:?}",
            &tail[..tail.len().min(48)],
            want
        );
        let mut plain = Repl::new();
        let mut psink: Vec<u8> = Vec::new();
        plain.draw_prompt(&mut psink);
        assert!(!String::from_utf8_lossy(&psink).contains("\x1b]7;"), "plain tier: no report");
    }

    #[test]
    fn a_rich_prompt_names_the_program_and_reasserts_it_after_a_command() {
        // BEACON.md 12.12: the shell says what it is (`mark k=prog`) at
        // every prompt (the initial one and the accept tail), inside the
        // prompt zone; a plain-tier sink never sees it.
        let mark = "\x1b]1936;v1;mark;k=prog;text=ut\x1b\\";
        let mut repl = Repl::new();
        repl.set_beacon_rich(true);
        let mut sink: Vec<u8> = Vec::new();
        repl.draw_prompt(&mut sink);
        let s = String::from_utf8_lossy(&sink).into_owned();
        let zone = s.find("\x1b]1936;v1;zone;k=prompt\x1b\\").expect("the prompt zone");
        let prog = s.find(mark).expect("the program-name report");
        assert!(prog > zone, "the report rides inside the prompt zone");
        let mut sink2: Vec<u8> = Vec::new();
        let _ = repl.feed(b"let x = 1\n", &mut sink2);
        let s2 = String::from_utf8_lossy(&sink2).into_owned();
        let exit = s2.find("mark;k=exit").expect("the exit mark");
        let again = s2.rfind(mark).expect("re-asserted at the next prompt");
        assert!(again > exit, "after the command's exit mark");
        let mut plain = Repl::new();
        let mut psink: Vec<u8> = Vec::new();
        plain.draw_prompt(&mut psink);
        let _ = plain.feed(b"let x = 1\n", &mut psink);
        assert!(!String::from_utf8_lossy(&psink).contains("k=prog"), "plain tier: no report");
    }

    #[test]
    fn accept_marks_the_command_first_in_the_output_zone() {
        // H-3d: `mark k=cmd;text=<line>` is the output zone's FIRST child
        // (the exit mark is its last): the zone knows what ran.
        let mut repl = Repl::new();
        repl.set_beacon_rich(true);
        let mut sink: Vec<u8> = Vec::new();
        let _ = repl.feed(b"let x = 1\n", &mut sink);
        let s = String::from_utf8_lossy(&sink).into_owned();
        let open = "\x1b]1936;v1;zone;k=output\x1b\\";
        let at = s.find(open).expect("the output zone");
        let mark = s.find("\x1b]1936;v1;mark;k=cmd;text=let x = 1\x1b\\").expect("the cmd mark");
        assert_eq!(mark, at + open.len(), "the first child of the output zone");
        let mut plain = Repl::new();
        let mut psink: Vec<u8> = Vec::new();
        let _ = plain.feed(b"let x = 1\n", &mut psink);
        assert!(!String::from_utf8_lossy(&psink).contains("k=cmd"), "plain tier: no mark");
    }

    #[test]
    fn an_error_prints_its_own_text_and_no_older_text() {
        let (_, _, sink) = drive(&[b"nosuchcommand; (( 1 / 0 ))\n"]);
        let seen = alloc::string::String::from_utf8_lossy(&sink);
        assert!(seen.contains("DivByZero"), "{seen}");
        assert!(!seen.contains("spawn failed"), "{seen}");
    }

    #[test]
    fn a_parse_error_prints_what_it_wrote() {
        let (_, _, sink) = drive(&[b"(( 1 + ))\n"]);
        let seen = alloc::string::String::from_utf8_lossy(&sink);
        assert!(seen.contains("parse error: unexpected end of expression"), "{seen}");
    }

    #[test]
    fn accepts_and_evaluates_assignment() {
        let (repl, exit, _) = drive(&[b"let greeting = hello\n"]);
        assert_eq!(exit, None);
        assert_eq!(repl.env().get("greeting").as_scalar(), "hello");
    }

    #[test]
    fn console_apply_default_is_inert_without_a_forwarded_fd() {
        // #94-B-b: a fd-less `ut` (the bare-spawn boot check, or any host test)
        // never received a consctl fd. console_apply_default MUST report false,
        // so the shell silently runs in whatever mode it started in (no panic,
        // no false `ut: consctl ok` witness). A freshly-built Repl has no consctl
        // fd (set_consctl_fd is the only path to a `Some`). The `None` arm returns
        // before any t_write, which this test cannot see: under the host stubs a
        // t_write fails too. The `Some(fd)` path is the boot-log E2E witness's.
        let repl = Repl::new();
        assert!(!repl.console_apply_default());
    }

    #[test]
    fn input_accumulates_across_feeds() {
        // A line split across two reads (the realistic byte-at-a-time / chunked
        // arrival) must accumulate in the editor before the trailing newline
        // submits it.
        let (repl, exit, _) = drive(&[b"let part", b" = abc\n"]);
        assert_eq!(exit, None);
        assert_eq!(repl.env().get("part").as_scalar(), "abc");
    }

    #[test]
    fn exit_builtin_terminates_with_code() {
        let (_, exit, _) = drive(&[b"exit 5\n"]);
        assert_eq!(exit, Some(5));
    }

    #[test]
    fn ctrl_d_on_empty_buffer_ends_session() {
        // 0x04 = Ctrl-D. On an empty buffer the editor returns Eof.
        let (repl, exit, _) = drive(&[b"\x04"]);
        assert_eq!(exit, Some(repl.env().status()));
    }

    #[test]
    fn ctrl_c_discards_line_and_recovers() {
        // 0x03 = Ctrl-C: the partial edit is discarded (no exit); a fresh line
        // then evaluates normally -- proving the editor recovered.
        let (repl, exit, _) = drive(&[b"junk text", b"\x03", b"let after = ok\n"]);
        assert_eq!(exit, None);
        assert_eq!(repl.env().get("after").as_scalar(), "ok");
        // The cancelled line left nothing behind.
        assert!(!repl.env().defined("junk"));
    }

    #[test]
    fn redraw_emits_to_the_sink() {
        // A printable keystroke produces a Redraw; the loop must render the
        // prompt + buffer to the sink.
        let (_, exit, sink) = drive(&[b"a"]);
        assert_eq!(exit, None);
        assert!(!sink.is_empty(), "Redraw should have rendered the prompt+buffer");
    }

    #[test]
    fn parse_error_does_not_end_interactive_session() {
        // A malformed line surfaces a diagnostic but the session continues
        // (scripture 8.9), and a subsequent good line still evaluates.
        let (repl, exit, _) = drive(&[b")\n", b"let recovered = yes\n"]);
        assert_eq!(exit, None);
        assert_eq!(repl.env().get("recovered").as_scalar(), "yes");
    }

    #[test]
    fn prompt_abbreviates_home_to_tilde() {
        // #118: with $home set, the prompt's path segment renders ~-relative
        // (the Pale Fire display, UTOPIA-VISUAL.md 3.1), not the literal cwd.
        let mut repl = Repl::new();
        repl.env_mut()
            .assign("home", Value::scalar(String::from("/home/cora")));
        repl.env_mut().cwd_set("/home/cora/src");
        let p = repl.prompt();
        assert!(p.contains("~/src"), "prompt should abbreviate $home: {:?}", p);
        assert!(!p.contains("/home/cora/src"));
    }

    #[test]
    fn prompt_without_home_shows_cwd() {
        // A bare-spawned ut has no $home: the cwd renders verbatim (no ~).
        let mut repl = Repl::new();
        repl.env_mut().cwd_set("/etc");
        let p = repl.prompt();
        assert!(p.contains("/etc"));
        assert!(!p.contains('~'));
    }

    #[test]
    fn a_directory_s_name_drives_no_terminal_from_the_prompt() {
        for roles in [false, true] {
            let mut repl = Repl::new();
            if roles {
                let ink = crate::palette::Rgb::new(1, 2, 3);
                repl.set_prompt_roles(Some(PromptRoles { glyph: ink, path: ink, delim: ink }));
            }
            repl.env_mut().cwd_set("/a-b-c-d");
            let plain = repl.prompt();
            repl.env_mut().cwd_set("/a\u{1b}b\nc\u{9b}d");
            assert_eq!(repl.prompt(), plain.replace('-', "?"), "{roles}");
        }
    }

    #[test]
    fn an_error_s_text_drives_no_terminal() {
        let mut repl = Repl::new();
        repl.env_mut().assign("x", Value::scalar(String::from("\u{1b}")));
        let mut said: Vec<u8> = Vec::new();
        repl.feed(b"eval $x\n", &mut said);
        let said = String::from_utf8_lossy(&said).into_owned();
        assert!(said.contains("\r\nut: parse error: unexpected character `?`\r\n"), "{said:?}");
    }

    // I-5c (HALCYON-INSTRUMENT 7.4): with the session's three inks handed in
    // the prompt is `λ <cwd> ⊢ ` -- each segment in the RESOLVED ink it was
    // given, none of the Bonfire roles; without them the legacy shape stands
    // byte for byte (no lambda, the Bonfire path and glyph escapes).
    // The wiring's live witness is ls-halcyon-session-instrument's prompt leg.
    #[test]
    fn prompt_takes_the_lambda_shape_with_the_session_inks() {
        let mut repl = Repl::new();
        repl.env_mut().cwd_set("/etc");
        let roles = PromptRoles {
            glyph: crate::palette::Rgb::new(0xc7, 0xb9, 0x8b),
            path: crate::palette::Rgb::new(0x96, 0xaa, 0xa6),
            delim: crate::palette::Rgb::new(0xaf, 0xb4, 0xb0),
        };
        repl.set_prompt_roles(Some(roles));
        let p = repl.prompt();
        let mut want = ansi::fg_rgb(roles.glyph, "\u{3bb} ");
        want.push_str(&ansi::fg_rgb(roles.path, "/etc"));
        want.push_str(&ansi::fg_rgb(roles.delim, " \u{22a2} "));
        assert_eq!(p, want);
        assert!(!p.contains(&ansi::fg_seq(crate::palette::GLYPH)), "no Bonfire ember");
        assert_eq!(ansi::visible_width(&p), 2 + 4 + 3, "lambda, space, cwd, space, turnstile, space");
        repl.set_prompt_roles(None);
        let legacy = repl.prompt();
        assert!(!legacy.contains('\u{3bb}'));
        let mut want = ansi::fg(Role::Path, "/etc");
        want.push_str(&ansi::fg(Role::Glyph, " \u{22a2} "));
        assert_eq!(legacy, want);
    }

    // LS-8c: `on_notes_ready` is the idle-prompt wake of the multi-fd poll loop.
    // Driven on the host via the deferred-note path (no kernel queue), the
    // canonical in-QEMU coverage is u-job-test (real per-Proc note queue).
    fn note(name: &str) -> libthyla_rs::notes::Note {
        libthyla_rs::notes::Note {
            name: alloc::string::String::from(name),
            arg: 0,
            from: None,
            timestamp_ns: 0,
        }
    }

    #[test]
    fn on_notes_ready_interrupt_cancels_the_edit() {
        // The note-path analogue of ctrl_c_discards_line_and_recovers: an
        // UNHANDLED `interrupt` delivered while a partial line is in the editor
        // cancels the edit; a fresh line then evaluates cleanly.
        let mut repl = Repl::new();
        let mut sink: Vec<u8> = Vec::new();
        let _ = repl.feed(b"let before = bad", &mut sink);
        repl.env_mut().defer_note(note("interrupt"));
        repl.on_notes_ready(&mut sink);
        let _ = repl.feed(b"let after = ok\n", &mut sink);
        assert_eq!(repl.env().get("after").as_scalar(), "ok");
        assert!(!repl.env().defined("before"));
    }

    #[test]
    fn on_notes_ready_child_exit_preserves_the_edit() {
        // A non-interrupt async wake (`child_exit` -- a finished bg job) leaves
        // the in-progress edit intact: the partial line completes normally.
        let mut repl = Repl::new();
        let mut sink: Vec<u8> = Vec::new();
        let _ = repl.feed(b"let kept = ye", &mut sink);
        repl.env_mut().defer_note(note("child_exit"));
        repl.on_notes_ready(&mut sink);
        let _ = repl.feed(b"s\n", &mut sink);
        assert_eq!(repl.env().get("kept").as_scalar(), "yes");
    }

    // ----- D2: `ut SCRIPT` non-interactive execution --------------------

    #[test]
    fn run_script_binds_positional_params() {
        // $0 = script path, $1.. = args -- bound at the script's global scope
        // (read directly, independent of the `$1` reference syntax).
        let mut repl = Repl::new();
        let code = repl.run_script(
            "/s.ut",
            &[String::from("foo"), String::from("bar")],
            "let x = ok\n",
        );
        assert_eq!(code, 0);
        assert_eq!(repl.env().get("0").as_scalar(), "/s.ut");
        assert_eq!(repl.env().get("1").as_scalar(), "foo");
        assert_eq!(repl.env().get("2").as_scalar(), "bar");
    }

    /// `let` in a loop's body sets the variable the condition reads.
    #[test]
    fn a_counted_loop_ends_at_its_count() {
        let mut repl = Repl::new();
        let src = "let i = 0; while ($i < 100) { let i = (( $i + 1 )) }; exit $i\n";
        assert_eq!(repl.run_script("/s.ut", &[], src), 100);
    }

    #[test]
    fn run_script_returns_exit_builtin_code() {
        // An explicit `exit N` wins the script's exit code.
        let mut repl = Repl::new();
        assert_eq!(repl.run_script("/s.ut", &[], "exit 7\n"), 7);
    }

    #[test]
    fn run_script_switches_to_script_mode() {
        // Script mode (fail-fast on a non-zero $status, scripture 8.9) is the
        // opposite of the interactive REPL's policy.
        let mut repl = Repl::new();
        let _ = repl.run_script("/s.ut", &[], "let x = 1\n");
        assert!(!repl.env().interactive);
    }

    #[test]
    fn a_script_s_error_is_said_like_a_typed_one() {
        let mut repl = Repl::new();
        repl.env_mut().assign("x", Value::scalar(String::from("\u{1b}[2J")));
        repl.env.errstr_mark();
        let e = eval_source(&mut repl.env, "eval $x\n").unwrap_err();
        assert_eq!(repl.error_line(&e), "ut: parse error: unexpected character `?`");
        repl.env.errstr_mark();
        let e = eval_source(&mut repl.env, "(( 1 / 0 ))\n").unwrap_err();
        assert_eq!(repl.error_line(&e), "ut: DivByZero");
    }

    #[test]
    fn run_script_parse_error_is_nonzero_without_panic() {
        // A malformed script reports + yields a non-zero code; it must not
        // panic (no_std panic=abort would kill the shell).
        let mut repl = Repl::new();
        let code = repl.run_script("/s.ut", &[], ")\n");
        assert_ne!(code, 0);
    }
}
