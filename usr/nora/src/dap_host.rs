// nora's Ambush session (Stage 8e-3e) -- the binary-side glue between
// `parley::dapc` (the pure DAP client) and `parley::transport` (the persistent
// child). The DAP twin of `lsp_host.rs`: everything protocol-shaped lives in
// parley, everything terminal-shaped lives in main.rs, this file owns the
// debugger process lifetime and turns DAP state into a status line / scratch
// buffer.
//
// HEADLESS BY DESIGN (NORA-IDE-UX section 9): the debugger is driven from `:`
// commands and reports through the status line (state, stops, evaluate results)
// and a `*backtrace*` scratch buffer (the call stack). The dashboard -- the
// Variables / Call-Stack / Console tiles -- is 8f; this sub-chunk proves the
// debugger LOOP inside the editor first.
//
// DESIGN NOTES a reader will want:
//
//   * The editor NEVER blocks on Ambush. A `:cont` fires a request and returns;
//     the `stopped` event lands on a later poll-wake and marks the frame dirty.
//     There is no tick, so an event nothing polls for never repaints -- the DAP
//     pipe fds are registered in the SAME poll(2) as fd 0 (main.rs), exactly
//     like gopls's.
//
//   * The launch is a HANDSHAKE, not a single call: initialize -> (Initialized)
//     -> launch(stopOnEntry) -> (the `initialized` EVENT) -> breakpoints +
//     configurationDone -> the entry stop. The user's `:break`/`:cont` verbs
//     interleave with it; a `:break` issued before the session can accept
//     breakpoints is QUEUED and sent at the `initialized` event.
//
//   * On every stop the host auto-fetches the call stack: it gives both the
//     "stopped at <func>" status and the frame id that `:print` evaluates in,
//     and caches the frames for `:bt`. No live-watch faster than a step
//     (NORA-IDE-UX section 7): the stack refreshes on stop, never continuously.
//
//   * A session ENDS through Ambush, not around it. `:kill`, a new `:debug`
//     and a quit send `disconnect(terminateDebuggee)`; Delve answers only after
//     it has killed and reaped the debuggee, then exits, and the session is
//     reaped at its stdout EOF. Killing Ambush first would leave the debuggee
//     to the kernel's die-with-launcher rule (EXITKILL, I-39) and orphan it to
//     init. A debugger that has not exited `END_GRACE` after the disconnect is
//     killed, and EXITKILL ends the debuggee.

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use libthyla_rs::fs::{self, File};
use libthyla_rs::io::slurp_capped;
use libthyla_rs::poll::PollTimeout;
use libthyla_rs::process::Command;
use libthyla_rs::time::{self, Duration, Instant};

use parley::dap;
use parley::dapc::{self, Action, StackFrame};
use parley::transport::{Mux, Ready, Server, Tag};

use nora::cells;
use nora::debug::{DebugView, GoroutineRow, StackRow};
use nora::editor::{DapRequest, Editor};
use nora::vartree::{self, VarNode};

/// Build a tree node from a DAP variable (the bin-side bridge -- `vartree` is
/// parley-free so it stays host-testable).
fn var_node_from(v: &dapc::Variable) -> VarNode {
    VarNode::new(v.name.clone(), v.value.clone(), v.variables_reference)
}

/// Where the Ambush debugger ships in the default image (Stage 8e-3e) -- baked
/// to the pool beside the Go toolchain (`/goroot/bin`, on the login PATH), like
/// gopls: a post-login dev tool coupled to the toolchain it debugs, disk-backed
/// so its bytes never bloat the memory-resident initrd.
const AMBUSH_PATH: &str = "/goroot/bin/ambush";

/// The DAP adapter type reported to Ambush (`"go"`).
const ADAPTER: &str = "go";

/// How many stack frames to fetch on a stop -- enough for a full `:bt` on any
/// realistic Go stack, bounded so a runaway unwinder cannot flood the pipe.
const MAX_FRAMES: i64 = 64;

/// The scratch buffer `:bt` writes the call stack into.
const BACKTRACE_BUF: &str = "*backtrace*";

/// Console scrollback the dashboard retains (older lines drop past it) -- a
/// bounded window so a chatty debuggee cannot grow the buffer without limit.
const CONSOLE_MAX: usize = 200;

/// Read cap for `/proc/<pid>/kstack` -- the kernel bounds the file to
/// `DEBUG_KSTACK_MAX_FRAMES` symbolized lines, comfortably under this.
const KSTACK_CAP: usize = 16 * 1024;

/// How long an ending session may take to exit after its disconnect before it
/// is killed. Delve's part is one kill and one reap, milliseconds; the bound
/// only matters for a wedged debugger.
const END_GRACE: Duration = Duration::from_millis(2000);
/// Polls in a row across which the clock reads the same, taken as the grace
/// spent at exit: a clock that does not advance must not let a debugger that
/// keeps writing hold nora's exit for good.
const STALL_POLLS: u32 = 10_000;
/// The wait before retrying a failed poll at exit.
const POLL_RETRY_NAP: Duration = Duration::from_millis(5);

/// Poll tags. fd 0 is TAG_STDIN (0) and gopls owns 1/2 (lsp_host); the DAP pipes
/// take 3/4 so all four sources share one poll(2).
pub const TAG_DAP_OUT: Tag = 3;
pub const TAG_DAP_ERR: Tag = 4;
pub const TAG_DAP_IN: Tag = 7;

/// Where the session is in the launch + run cycle.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Phase {
    /// Sent `initialize`, awaiting its response.
    Initializing,
    /// Sent `launch`, awaiting the `initialized` event.
    Launching,
    /// Sent `configurationDone`, awaiting the entry stop.
    Configuring,
    /// Continued or stepping, awaiting the next stop.
    Running,
    /// The target is halted; inspect / step / continue.
    Stopped,
    /// The debuggee finished; `:debug` restarts.
    Exited,
}

/// A live Ambush session.
pub struct Dap {
    srv: Server,
    cl: dapc::Client,
    phase: Phase,
    /// The debuggee path, for status messages.
    program: String,
    /// True once the `initialized` event arrived -- breakpoints may be sent.
    /// Before it, a `:break` is queued in `func_bps` and flushed then.
    configured: bool,
    /// The stopped thread and its top frame (valid in `Phase::Stopped`).
    thread_id: i64,
    frame_id: i64,
    /// The frames from the last stop, for `:bt` (refreshed each stop).
    frames: Vec<StackFrame>,
    /// The current frame's variable tree (dashboard Variables tile): the frame's
    /// top-level locals as roots, each expandable node's children fetched lazily
    /// on expand. Flattened to `DebugView.locals` on publish.
    var_tree: Vec<VarNode>,
    /// The `variablesReference` of the current frame's Locals scope, so a
    /// `variables` response routes to the top-level locals (reference == this) vs
    /// a node's children (reference == that node's `var_ref`). 0 = none yet.
    scope_ref: i64,
    /// The debuggee's goroutines (dashboard Goroutines tile), fetched via
    /// `threads` after each stop.
    goroutines: Vec<GoroutineRow>,
    /// The dashboard Console scrollback (bounded by `CONSOLE_MAX`).
    console: Vec<String>,
    /// The reason from the last `stopped` event, held until the auto-stack lands
    /// so the status can read "stopped: <reason> at <func>".
    last_reason: String,
    /// The `description`/`text` of the last `stopped` event when it was an
    /// exception (a failed step, a panic, a fatal error) -- surfaced in the
    /// status so the user sees WHY, not just "exception".
    exc_detail: Option<String>,
    /// The expression a pending `:print` asked about (evaluate carries the
    /// result, not the request), so the reply can read "<expr> = <value>".
    print_expr: Option<String>,
    /// The accumulated FUNCTION breakpoints. DAP `setFunctionBreakpoints`
    /// REPLACES the whole set each call, so the host keeps the list and re-sends
    /// it in full on every change.
    func_bps: Vec<String>,
    /// Source-line breakpoints as `(file, line)`. `setBreakpoints` replaces a
    /// FILE's set, so a new line breakpoint re-sends all of that file's lines.
    line_bps: Vec<(String, i64)>,
    /// The session died / its stream broke: stop polling it and drop it. The
    /// editor keeps working.
    dead: bool,
    /// When the disconnect was sent: the session is ending, and only its exit
    /// or `END_GRACE` matters. `None` while live.
    ending: Option<Instant>,
    /// Ambush answered the disconnect, so it has ended the debuggee itself.
    disconnected: bool,
    /// A `:debug` issued while this session was live, started once it is reaped.
    relaunch: Option<String>,
    /// The debuggee's OS pid (from the DAP `process` event), the handle for
    /// reading its `/proc/<pid>/kstack`. `None` until the event lands.
    debuggee_pid: Option<i64>,
    /// The kernel half of the unified stack (section 5): the debuggee's
    /// symbolized kernel frames, read from `/proc/<pid>/kstack` on each stop and
    /// appended after the Go frames on publish. Empty when there is no pid /
    /// nothing to show.
    kernel_frames: Vec<StackRow>,
}

impl Dap {
    /// Spawn Ambush for `program` and fire `initialize`. Sets the editor status
    /// either way, so the caller does not.
    ///
    /// `None` (a reported state, not an error to dismiss) when the debugger is
    /// not installed or the spawn/handshake could not start -- editing is
    /// unaffected.
    pub fn start(program: &str, ed: &mut Editor) -> Option<Dap> {
        if !fs::exists(AMBUSH_PATH) {
            ed.set_status(format!(
                "debugger not installed ({} absent)",
                AMBUSH_PATH
            ));
            return None;
        }
        let mut cmd = Command::new(AMBUSH_PATH);
        cmd.arg("dap-stdio");
        // No env plumbing: Ambush inherits nora's environment wholesale (v1.0
        // Command has no envp), which is what we want -- Ambush needs the same
        // PATH + CAP_CSPRNG_READ gopls needs, all arriving login->ut->nora by
        // inheritance (the 8d finding).
        let srv = match Server::spawn(&mut cmd) {
            Ok(s) => s,
            Err(_) => {
                ed.set_status(String::from("could not start the debugger"));
                return None;
            }
        };
        let mut cl = dapc::Client::new();
        let init = cl.initialize(ADAPTER);
        let mut d = Dap {
            srv,
            cl,
            phase: Phase::Initializing,
            program: program.to_string(),
            configured: false,
            thread_id: 0,
            frame_id: 0,
            frames: Vec::new(),
            var_tree: Vec::new(),
            scope_ref: 0,
            goroutines: Vec::new(),
            console: Vec::new(),
            last_reason: String::new(),
            exc_detail: None,
            print_expr: None,
            func_bps: Vec::new(),
            line_bps: Vec::new(),
            dead: false,
            ending: None,
            disconnected: false,
            relaunch: None,
            debuggee_pid: None,
            kernel_frames: Vec::new(),
        };
        if d.send(&init).is_err() {
            ed.set_status(String::from("debugger handshake failed"));
            return None;
        }
        ed.set_status(format!("debugging {} ...", program));
        // Expand the dashboard the instant the session starts (empty tiles +
        // a "launching" status), then fill it at the entry stop -- NORA-IDE-UX
        // section 2.2 (start expands, end collapses).
        d.publish(ed);
        Some(d)
    }

    /// The `(fd, tag)` pairs to register this round -- empty once dead, so a
    /// dead session's fds are never polled again (safe by construction: the mux
    /// rebuilds its poll set each round).
    pub fn poll_fds(&self) -> Vec<(i32, Tag)> {
        if self.dead {
            return Vec::new();
        }
        alloc::vec![
            (self.srv.stdout_fd(), TAG_DAP_OUT),
            (self.srv.stderr_fd(), TAG_DAP_ERR),
        ]
    }

    /// Ambush's stdin while bytes wait behind it, to ask the poll for room.
    pub fn write_fds(&self) -> Vec<(i32, Tag)> {
        if self.dead {
            return Vec::new();
        }
        alloc::vec![(self.srv.stdin_pending_fd(), TAG_DAP_IN)]
    }

    pub fn is_dead(&self) -> bool {
        self.dead
    }

    fn send(&mut self, msg: &parley::json::Value) -> Result<(), ()> {
        if self.dead {
            return Err(());
        }
        match self.srv.send(msg) {
            Ok(()) => Ok(()),
            // A dead session is dropped and never polled again, so a broken
            // pipe is the last chance to collect Ambush.
            Err(_) => {
                self.reap();
                Err(())
            }
        }
    }

    /// Handle a readiness report for one of the DAP fds. Returns true when the
    /// editor should repaint. Mirrors `Lsp::on_ready`.
    pub fn on_ready(&mut self, r: &Ready, ed: &mut Editor) -> bool {
        match r.tag {
            TAG_DAP_IN => {
                if self.srv.flush().is_err() {
                    self.reap();
                }
                false
            }
            TAG_DAP_ERR => {
                if r.readable || r.hup {
                    let _ = self.srv.drain_stderr();
                }
                false
            }
            TAG_DAP_OUT => {
                let mut dirty = false;
                if r.readable {
                    match self.srv.pump() {
                        Ok(false) => {}
                        // EOF or a read error: the debugger exited.
                        Ok(true) | Err(_) => {
                            self.on_exit(ed);
                            return true;
                        }
                    }
                    loop {
                        match self.srv.next_frame() {
                            Ok(Some(body)) => dirty |= self.dispatch(&body, ed),
                            Ok(None) => break,
                            // A malformed stream is unrecoverable -- we cannot
                            // find the next frame boundary; tear it down.
                            Err(_) => {
                                ed.set_status(String::from("debugger stream error"));
                                ed.set_debug_view(None);
                                self.reap();
                                return true;
                            }
                        }
                    }
                }
                if r.hup && !self.dead {
                    self.on_exit(ed);
                    return true;
                }
                // One dashboard refresh per wake (not per message): the tiles
                // fill incrementally as the stack/scopes/threads replies land
                // (NORA-IDE-UX section 7, coalesce to one frame per poll-wake).
                if dirty {
                    self.publish(ed);
                }
                dirty
            }
            _ => false,
        }
    }

    /// Parse + classify one framed DAP message and act on it.
    fn dispatch(&mut self, body: &[u8], ed: &mut Editor) -> bool {
        let value = match parley::json::Value::parse(body) {
            Ok(v) => v,
            // Framing is still in sync (exactly Content-Length bytes consumed);
            // skip one unparseable message rather than resynchronizing.
            Err(_) => return false,
        };
        let msg = match dap::classify(value) {
            Ok(m) => m,
            Err(_) => return false,
        };
        let act = self.cl.handle(msg);
        if self.ending.is_some() {
            self.on_ending_action(act);
            return false;
        }
        self.on_action(act, ed)
    }

    /// While ending, only the disconnect's answer matters: Ambush has ended the
    /// debuggee, and closing stdin covers a server that waits for EOF before
    /// exiting. Stops, stacks and the trailing `terminated` are dropped.
    fn on_ending_action(&mut self, act: Action) {
        if act == Action::Ack("disconnect") {
            self.disconnected = true;
            self.srv.close_stdin();
        }
    }

    /// Advance the session for one classified action. Returns repaint-worthy.
    fn on_action(&mut self, act: Action, ed: &mut Editor) -> bool {
        match act {
            // A reverse-request we declined -- forward the reply so Ambush does
            // not block (it should never send one; we advertised no support).
            Action::Send(reply) => {
                let _ = self.send(&reply);
                false
            }

            // The `initialize` RESPONSE: launch the target, stopping at entry so
            // breakpoints can be armed before it runs.
            Action::Initialized(_) => {
                let launch = self.cl.launch("exec", &self.program, true);
                if self.send(&launch).is_ok() {
                    self.phase = Phase::Launching;
                }
                false
            }

            // The `initialized` EVENT: the server is ready for configuration.
            // Flush any queued breakpoints, then configurationDone.
            Action::ConfigureBreakpoints => {
                self.configured = true;
                if !self.func_bps.is_empty() {
                    // Direct field access so the borrow checker sees `func_bps`
                    // (read) and `cl` (mutated) are disjoint fields.
                    let refs: Vec<&str> = self.func_bps.iter().map(|s| s.as_str()).collect();
                    let msg = self.cl.set_function_breakpoints(&refs);
                    let _ = self.send(&msg);
                }
                self.send_all_line_breakpoints();
                let done = self.cl.configuration_done();
                let _ = self.send(&done);
                self.phase = Phase::Configuring;
                false
            }

            // A breakpoint set was verified.
            Action::Breakpoints(bl) => {
                let ok = bl.iter().filter(|b| b.verified).count();
                let msg = format!("breakpoints: {}/{} verified", ok, bl.len());
                self.console_push(msg.clone());
                ed.set_status(msg);
                true
            }

            Action::Stopped(s) => {
                self.thread_id = s.thread_id;
                self.last_reason = s.reason.clone();
                self.exc_detail = stop_detail(&s);
                self.phase = Phase::Stopped;
                ed.clear_debug_line(); // re-followed when the stack lands
                self.console_push(self.stopped_head());
                // The previous stop's variables/goroutines are stale until the
                // refetch below lands; clear them so a tile never shows a
                // different frame's data during the window.
                self.var_tree.clear();
                self.scope_ref = 0;
                self.goroutines.clear();
                self.kernel_frames.clear(); // refreshed when the stack lands
                // Auto-fetch the stack (stop location + the `:print` frame id +
                // the `:bt` cache) and the goroutines (the dashboard tile).
                let st = self.cl.stack_trace(self.thread_id, MAX_FRAMES);
                let _ = self.send(&st);
                let th = self.cl.threads();
                let _ = self.send(&th);
                // A preliminary status in case the stack fetch turns up nothing.
                ed.set_status(self.stopped_head());
                true
            }

            Action::StackTrace(frames) => {
                // The auto-stack after a stop. If the user continued in the tiny
                // window before it landed (phase is now Running), it is stale --
                // drop it so a "stopped at ..." status never paints over a
                // running target; the next stop re-fetches.
                if self.phase != Phase::Stopped {
                    return false;
                }
                self.frames = frames;
                // The target is settled -- read its kernel stack for the unified
                // Call Stack (section 5). Best-effort: any failure leaves the
                // kernel half empty, the Go frames render alone.
                self.refresh_kernel_frames();
                if let Some(top) = self.frames.first() {
                    self.frame_id = top.id;
                    ed.set_status(format!(
                        "{} at {}{}",
                        self.stopped_head(),
                        top.name,
                        location_suffix(top)
                    ));
                    // Follow + highlight the stopped line. dlv's DWARF path is the
                    // host build path, so match the open buffer by basename.
                    if let Some(path) = &top.source_path {
                        if top.line > 0 {
                            ed.follow_debug(basename(path), (top.line - 1) as usize);
                        }
                    }
                }
                // Chain the locals fetch (scopes -> variables) for the top frame.
                if !self.frames.is_empty() {
                    let sc = self.cl.scopes(self.frame_id);
                    let _ = self.send(&sc);
                }
                true
            }

            // The scopes response: fetch the FIRST scope's variables (Delve puts
            // "Locals" first). A stop that resumed before this landed is stale.
            // Remember the scope's reference so its `variables` response is
            // routed to the tree roots (not mistaken for a node's children).
            Action::Scopes(scopes) => {
                if self.phase != Phase::Stopped {
                    return false;
                }
                if let Some(reference) = scopes.first().map(|s| s.variables_reference) {
                    self.scope_ref = reference;
                    let vars = self.cl.variables(reference);
                    let _ = self.send(&vars);
                }
                false
            }

            // A variables response routes by its reference (8f-2b-3): the Locals
            // scope's reference rebuilds the tree roots; any other reference is a
            // node's lazily-fetched children. A reference matching neither (a
            // stale reply after a resume rebuilt the tree) is ignored.
            Action::Variables { reference, variables: vars } => {
                if reference == 0 {
                    // We never request `variables(0)`; ignore a stray 0-reference
                    // reply so it cannot match a leaf (var_ref 0) in find_by_ref.
                    false
                } else if reference == self.scope_ref {
                    self.var_tree = vars.iter().map(var_node_from).collect();
                    true
                } else if let Some(node) = vartree::find_by_ref_mut(&mut self.var_tree, reference) {
                    node.children = vars.iter().map(var_node_from).collect();
                    node.fetched = true;
                    true
                } else {
                    false
                }
            }

            // The threads response: the debuggee's goroutines.
            Action::Threads(threads) => {
                self.goroutines = threads
                    .iter()
                    .map(|t| GoroutineRow {
                        id: t.id,
                        state: t.name.clone(),
                    })
                    .collect();
                true
            }

            Action::Evaluate(er) => {
                let expr = self.print_expr.take().unwrap_or_default();
                ed.set_status(format!("{} = {}", expr, er.result));
                true
            }

            // The debuggee's own output -- one line to the status + the Console.
            Action::Output(o) => {
                let line: String = o.output.trim_end().chars().take(200).collect();
                if !line.is_empty() {
                    self.console_push(format!("[program] {}", line));
                    ed.set_status(format!("[program] {}", line));
                    return true;
                }
                false
            }

            Action::Exited(code) => {
                self.phase = Phase::Exited;
                ed.clear_debug_line();
                let msg = format!("debuggee exited (code {})", code);
                self.console_push(msg.clone());
                ed.set_status(msg);
                true
            }

            Action::Terminated => {
                ed.clear_debug_line();
                ed.set_status(String::from("debug session ended"));
                ed.set_debug_view(None); // collapse the dashboard
                self.reap();
                true
            }

            Action::Failed(msg) => {
                ed.set_status(format!("debug: {}", msg));
                true
            }

            Action::Process { pid } => {
                // The debuggee's pid -- the handle for /proc/<pid>/kstack. The
                // stack itself is read on each stop (the target must be settled);
                // nothing to repaint now.
                self.debuggee_pid = if pid > 0 { Some(pid) } else { None };
                false
            }

            Action::Continued => {
                // The target is running -- it is not stopped anywhere, so drop the
                // stopped-line highlight (re-set at the next stop).
                ed.clear_debug_line();
                true
            }

            // thread / acks: no dashboard surface consumes them.
            _ => false,
        }
    }

    /// Act on a user `:` debug command. `Launch` is handled by the binary (it
    /// creates the session); everything here operates on the live one.
    pub fn command(&mut self, req: DapRequest, ed: &mut Editor) {
        if self.ending.is_some() {
            ed.set_status(String::from("debug session ending"));
            return;
        }
        match req {
            // Handled at the binary level; a defensive no-op if it reaches here.
            DapRequest::Launch(_) => {}

            DapRequest::Break(spec) => self.set_breakpoint(&spec, ed),

            DapRequest::Continue => self.resume("continue", ed, |c, t| c.continue_(t)),
            DapRequest::Next => self.resume("stepping over", ed, |c, t| c.next(t)),
            DapRequest::Step => self.resume("stepping into", ed, |c, t| c.step_in(t)),
            DapRequest::StepOut => self.resume("stepping out", ed, |c, t| c.step_out(t)),

            DapRequest::Backtrace => {
                if self.frames.is_empty() {
                    ed.set_status(String::from("no stack (run to a breakpoint first)"));
                } else {
                    ed.open_scratch(BACKTRACE_BUF, &self.format_backtrace());
                }
            }

            DapRequest::Print(expr) => {
                if self.phase != Phase::Stopped || self.frames.is_empty() {
                    ed.set_status(String::from("not stopped (nothing to evaluate)"));
                    return;
                }
                let msg = self.cl.evaluate(&expr, self.frame_id, "repl");
                if self.send(&msg).is_ok() {
                    self.print_expr = Some(expr);
                }
            }

            DapRequest::SelectFrame(idx) => self.select_frame(idx, ed),
            DapRequest::SelectGoroutine(idx) => self.select_goroutine(idx, ed),
            DapRequest::ExpandVar(idx) => self.expand_var(idx),
            DapRequest::CollapseVar(idx) => self.collapse_var(idx),

            DapRequest::Kill => {
                self.end();
                ed.set_debug_view(None); // collapse the dashboard
                ed.set_status(String::from(if self.dead {
                    "debugger exited"
                } else {
                    "ending debugging ..."
                }));
            }
        }
        // Reflect the command in the dashboard (running/stopped, a new
        // breakpoint). Not once `:kill` has begun the end.
        if !self.dead && self.ending.is_none() {
            self.publish(ed);
        }
    }

    /// Add + arm a breakpoint. A `<file>:<line>` spec is a source-line
    /// breakpoint; anything else is a function-name breakpoint (the E2E-verified
    /// path -- Thylacine resolves these to entry PCs and arms kernel hardware
    /// breakpoints).
    fn set_breakpoint(&mut self, spec: &str, ed: &mut Editor) {
        if self.dead || self.phase == Phase::Exited {
            ed.set_status(String::from("no live debuggee (:debug to start)"));
            return;
        }
        if let Some((file, line)) = parse_file_line(spec) {
            if !self.line_bps.iter().any(|(f, l)| f == file && *l == line) {
                self.line_bps.push((file.to_string(), line));
            }
            if self.configured {
                self.send_line_breakpoints_for(file);
                ed.set_status(format!("breakpoint set: {}", spec));
            } else {
                ed.set_status(format!("breakpoint queued: {}", spec));
            }
            return;
        }
        if !self.func_bps.iter().any(|f| f == spec) {
            self.func_bps.push(spec.to_string());
        }
        if self.configured {
            let refs: Vec<&str> = self.func_bps.iter().map(|s| s.as_str()).collect();
            let msg = self.cl.set_function_breakpoints(&refs);
            let _ = self.send(&msg);
            ed.set_status(format!("breakpoint set: {} ({} total)", spec, self.func_bps.len()));
        } else {
            ed.set_status(format!("breakpoint queued: {}", spec));
        }
    }

    /// Issue an execution-control request; requires a stopped target.
    fn resume(
        &mut self,
        verb: &str,
        ed: &mut Editor,
        build: impl FnOnce(&mut dapc::Client, i64) -> parley::json::Value,
    ) {
        if self.phase != Phase::Stopped {
            ed.set_status(String::from("not stopped (nothing to run)"));
            return;
        }
        let msg = build(&mut self.cl, self.thread_id);
        if self.send(&msg).is_ok() {
            self.phase = Phase::Running;
            // The stack/variables/goroutines describe where we WERE stopped; a
            // running target has none, so clear them until the next stop
            // refetches (the caller republishes -> the tiles show "running").
            self.frames.clear();
            self.var_tree.clear();
            self.scope_ref = 0;
            self.goroutines.clear();
            ed.set_status(verb.to_string());
        }
    }

    /// Select call-stack frame `idx` (a dashboard row, resolved against the
    /// cached frames): jump the editor to its source, make it the frame that
    /// `:print` + the Variables tile evaluate in, and re-fetch its locals
    /// (scopes -> variables, landing async + republishing via `on_ready`). A
    /// non-stopped target or a stale/out-of-range index is a reported no-op --
    /// never a wrong-frame jump. The frame's own values are copied out before the
    /// send so the borrow does not outlive it.
    fn select_frame(&mut self, idx: usize, ed: &mut Editor) {
        if self.phase != Phase::Stopped {
            ed.set_status(String::from("not stopped (no frame to select)"));
            return;
        }
        let (id, path, line, col, label) = match self.frames.get(idx) {
            Some(f) => (
                f.id,
                f.source_path.clone(),
                f.line,
                f.column,
                format!("frame #{}: {}{}", idx, f.name, location_suffix(f)),
            ),
            None => {
                // Past the Go frames = a kernel frame (section 5). It has no Go
                // source to jump to; report it rather than a silent no-op. The
                // "why blocked" inspect (`/proc/<pid>/wait` in Variables) is a
                // later polish.
                if let Some(kf) = idx
                    .checked_sub(self.frames.len())
                    .and_then(|ki| self.kernel_frames.get(ki))
                {
                    ed.set_status(format!("kernel frame: {} (no source)", kf.func));
                }
                return;
            }
        };
        self.frame_id = id;
        // DAP line/column are 1-based; the editor is 0-based. The frame's source
        // path is the host DWARF build path, so jump by BASENAME against the open
        // buffers (like the stopped-line follow): a same-file frame moves the
        // cursor in place, a matching open buffer switches to it, and an unopened
        // source leaves the cursor where it was -- the label below still reports
        // the location. This never opens a blank buffer for a host path absent on
        // the guest (which `jump_to`'s Request::Open would).
        if let Some(p) = path {
            let row = (line.max(1) as usize) - 1;
            let c = (col.max(1) as usize) - 1;
            ed.jump_to_open_basename(basename(&p), row, c);
        }
        // Clear the old variables so the tile does not show the previous frame's
        // data during the scopes->variables round-trip.
        self.var_tree.clear();
        self.scope_ref = 0;
        let sc = self.cl.scopes(self.frame_id);
        let _ = self.send(&sc);
        ed.set_status(label);
    }

    /// Select goroutine `idx` (a dashboard row, resolved against the cached
    /// goroutines): make it the inspected thread and re-root the Call Stack on
    /// it. `stackTrace` lands async -- the `StackTrace` action rebuilds the
    /// frames, sets the top frame current, and chains scopes -> variables -- so
    /// the tiles refill on the next wake. Re-rooting does not move the editor;
    /// the user `Enter`s a frame to jump. A non-stopped target or a stale index
    /// is a reported no-op.
    fn select_goroutine(&mut self, idx: usize, ed: &mut Editor) {
        if self.phase != Phase::Stopped {
            ed.set_status(String::from("not stopped (no goroutine to select)"));
            return;
        }
        let id = match self.goroutines.get(idx) {
            Some(g) => g.id,
            None => return,
        };
        self.thread_id = id;
        // The cached frames/variables describe the previous goroutine; drop them
        // so no tile shows another thread's stack until the refetch lands.
        self.frames.clear();
        self.var_tree.clear();
        self.scope_ref = 0;
        let st = self.cl.stack_trace(self.thread_id, MAX_FRAMES);
        let _ = self.send(&st);
        ed.set_status(format!("goroutine {}", id));
    }

    /// Expand variable row `idx` (a flattened visible index): open it, and on
    /// the FIRST open of an expandable node fetch its children (`variables`,
    /// routed back by reference). A leaf / stale index / non-stopped target is a
    /// no-op. The caller republishes, so ▾ shows at once + children fill when the
    /// async response lands.
    fn expand_var(&mut self, idx: usize) {
        if self.phase != Phase::Stopped {
            return;
        }
        let path = match vartree::visible_path(&self.var_tree, idx) {
            Some(p) => p,
            None => return,
        };
        let to_fetch = match vartree::node_at_path_mut(&mut self.var_tree, &path) {
            Some(node) if node.var_ref != 0 => {
                node.expanded = true;
                if node.fetched {
                    None
                } else {
                    Some(node.var_ref)
                }
            }
            // A leaf (or a vanished node): nothing to expand.
            _ => return,
        };
        if let Some(reference) = to_fetch {
            let msg = self.cl.variables(reference);
            let _ = self.send(&msg);
        }
    }

    /// Collapse variable row `idx`: hide its children (kept cached, so a
    /// re-expand does not re-fetch). A leaf / stale index / non-stopped target is
    /// a no-op.
    fn collapse_var(&mut self, idx: usize) {
        if self.phase != Phase::Stopped {
            return;
        }
        if let Some(path) = vartree::visible_path(&self.var_tree, idx) {
            if let Some(node) = vartree::node_at_path_mut(&mut self.var_tree, &path) {
                node.expanded = false;
            }
        }
    }

    /// Re-send `setBreakpoints` for `file` with all its accumulated lines (DAP
    /// replaces a file's whole set each call).
    fn send_line_breakpoints_for(&mut self, file: &str) {
        let lines: Vec<i64> =
            self.line_bps.iter().filter(|(f, _)| f == file).map(|(_, l)| *l).collect();
        let msg = self.cl.set_breakpoints(file, &lines);
        let _ = self.send(&msg);
    }

    /// Flush every file's line breakpoints (at the `initialized` event).
    fn send_all_line_breakpoints(&mut self) {
        let files: Vec<String> = {
            let mut fs: Vec<String> = self.line_bps.iter().map(|(f, _)| f.clone()).collect();
            fs.dedup();
            fs
        };
        for f in files {
            self.send_line_breakpoints_for(&f);
        }
    }

    /// Read the debuggee's kernel backtrace from `/proc/<pid>/kstack` (the 8b
    /// settled-thread inspect; I-39-authorized as the same login principal, and
    /// reachable because Ambush -- spawned by nora -- opens the same file) and
    /// parse it into the kernel half of the unified stack. Best-effort: no pid,
    /// an unreachable/denied `/proc`, or an unparseable read all leave the kernel
    /// half empty -- the Go frames render alone, never a hang or a spurious row.
    /// Called on each stop, when the target is settled and the stack lands.
    fn refresh_kernel_frames(&mut self) {
        self.kernel_frames.clear();
        let pid = match self.debuggee_pid {
            Some(p) => p,
            None => return,
        };
        let path = format!("/proc/{}/kstack", pid);
        let mut f = match File::open(path.as_str()) {
            Ok(f) => f,
            Err(_) => return,
        };
        let bytes = slurp_capped(&mut f, KSTACK_CAP).unwrap_or_default();
        if let Ok(text) = core::str::from_utf8(&bytes) {
            self.kernel_frames = nora::debug::parse_kstack(text);
        }
    }

    /// Rebuild the dashboard snapshot from the current session state and push
    /// it to the editor (the dashboard mirrors the live session; NORA-IDE-UX
    /// section 2). Called once per poll-wake after the events are processed,
    /// and after each `:` command.
    fn publish(&self, ed: &mut Editor) {
        // The unified stack: the Go frames, then the kernel half (section 5).
        let mut frames: Vec<StackRow> = self
            .frames
            .iter()
            .map(|f| StackRow::go(f.name.clone(), frame_location(f)))
            .collect();
        frames.extend(self.kernel_frames.iter().cloned());
        let mut locals = Vec::new();
        vartree::flatten(&self.var_tree, 0, &mut locals);
        let view = DebugView {
            status: self.status_line(),
            frames,
            locals,
            goroutines: self.goroutines.clone(),
            console: self.console.clone(),
        };
        ed.set_debug_view(Some(view));
    }

    /// The dashboard's persistent state line, derived from the phase.
    fn status_line(&self) -> String {
        match self.phase {
            Phase::Initializing | Phase::Launching | Phase::Configuring => {
                format!("launching {} ...", self.program)
            }
            Phase::Running => String::from("running"),
            Phase::Stopped => match self.frames.first() {
                Some(top) => {
                    format!("{} at {}{}", self.stopped_head(), top.name, location_suffix(top))
                }
                None => self.stopped_head(),
            },
            Phase::Exited => String::from("debuggee exited"),
        }
    }

    /// "stopped: <reason>", plus " -- <detail>" when the stop was an exception
    /// (a failed step, a panic, a fatal error) -- so the user sees WHY.
    fn stopped_head(&self) -> String {
        match &self.exc_detail {
            Some(d) => format!("stopped: {} -- {}", self.last_reason, d),
            None => format!("stopped: {}", self.last_reason),
        }
    }

    /// Append a line to the bounded console scrollback (oldest lines drop past
    /// `CONSOLE_MAX`).
    fn console_push(&mut self, line: String) {
        self.console.push(cells::untabbed(&line));
        if self.console.len() > CONSOLE_MAX {
            let drop = self.console.len() - CONSOLE_MAX;
            self.console.drain(0..drop);
        }
    }

    /// Format the cached stack for the `*backtrace*` scratch buffer.
    fn format_backtrace(&self) -> String {
        let mut s = format!("Backtrace ({}):\n\n", self.program);
        for (i, f) in self.frames.iter().enumerate() {
            s.push_str(&format!("#{:<3} {}{}\n", i, f.name, location_suffix(f)));
        }
        s
    }

    /// Reap a session that already exited or whose stream broke. The kill is a
    /// no-op for an Ambush that has exited, and ends one that only broke its
    /// stream.
    fn reap(&mut self) {
        if self.dead {
            return;
        }
        self.dead = true;
        let _ = self.srv.kill();
        let _ = self.srv.wait();
    }

    /// Ambush closed its stdout. After an answered disconnect this is the
    /// orderly end.
    fn on_exit(&mut self, ed: &mut Editor) {
        ed.set_status(String::from(if self.disconnected {
            "debug session ended"
        } else {
            "debugger exited"
        }));
        ed.set_debug_view(None); // collapse the dashboard
        self.reap();
    }

    /// Ask Ambush to end the session (`disconnect`, terminating the debuggee).
    /// The answer and the exit land on later poll-wakes (`on_exit`), or
    /// `on_deadline` kills it.
    fn end(&mut self) {
        if self.dead || self.ending.is_some() {
            return;
        }
        self.ending = Some(Instant::now());
        let bye = self.cl.disconnect(true);
        let _ = self.send(&bye);
    }

    /// `:debug` while this session is live: nora holds one session, so this one
    /// ends first and the event loop starts `program` once it is reaped.
    pub fn relaunch(&mut self, program: String, ed: &mut Editor) {
        self.end();
        self.relaunch = Some(program);
        ed.set_debug_view(None);
        ed.set_status(String::from("ending debugging ..."));
    }

    /// The program a `relaunch` queued, once this session is reaped.
    pub fn take_relaunch(&mut self) -> Option<String> {
        self.relaunch.take()
    }

    /// While ending, the longest the event loop may block before `on_deadline`
    /// is due, in milliseconds (rounded up, so the wake is never early).
    pub fn deadline_ms(&self) -> Option<u32> {
        if self.dead {
            return None;
        }
        let left = END_GRACE.saturating_sub(self.ending?.elapsed());
        let ms = (left.as_nanos() + 999_999) / 1_000_000;
        Some(ms.min(u32::MAX as u128) as u32)
    }

    /// Kill a session still running `END_GRACE` after its disconnect. Returns
    /// true when the editor should repaint. `spent` says the grace is over by a
    /// measure other than this process's clock: the caller's poll waited out
    /// `deadline_ms` with nothing ready (the kernel's timer), or at exit the
    /// clock read the same across `STALL_POLLS` polls.
    pub fn on_deadline(&mut self, spent: bool, ed: &mut Editor) -> bool {
        match self.ending {
            Some(since) if !self.dead && (spent || since.elapsed() >= END_GRACE) => {
                ed.set_status(String::from("debugger did not end the session; killed it"));
                ed.set_debug_view(None);
                self.reap();
                true
            }
            _ => false,
        }
    }

    /// End the session at nora exit and wait for it here, since no later
    /// poll-wake will come. Bounded by `END_GRACE`, then killed: a debugger
    /// ignoring the goodbye must not outlive the editor holding its debuggee.
    pub fn shutdown(&mut self, ed: &mut Editor) {
        self.end();
        let mut mux = Mux::new();
        let mut last = self.ending.map(|t| t.elapsed());
        let mut stalls = 0u32;
        while let Some(ms) = self.deadline_ms() {
            // A poll error cannot be a note's EINTR: poll does not EINTR a native
            // Proc (kernel notes.c, proc_caught_note_eintr_ready). Whatever it
            // is, nap and poll again; the grace and the stall count bound it.
            let ready = mux.poll_rw(&self.poll_fds(), &self.write_fds(), PollTimeout::Millis(ms)).ok();
            if ready.is_none() {
                let _ = time::sleep(POLL_RETRY_NAP);
            }
            for r in ready.iter().flatten() {
                self.on_ready(r, ed);
            }
            let now = self.ending.map(|t| t.elapsed());
            if now == last {
                stalls += 1;
            } else {
                stalls = 0;
                last = now;
            }
            let timed_out = ready.is_some_and(|r| r.is_empty());
            self.on_deadline(timed_out || stalls > STALL_POLLS, ed);
        }
        self.reap();
    }
}

/// The human-readable detail of an exception `stopped` event (a failed step, a
/// panic, a fatal error): its `description` and/or `text`, joined. `None` for a
/// non-exception stop (or one carrying no detail).
fn stop_detail(s: &dapc::Stopped) -> Option<String> {
    if s.reason != "exception" {
        return None;
    }
    match (&s.description, &s.text) {
        (Some(d), Some(t)) if !t.is_empty() && t != d => Some(format!("{}: {}", d, t)),
        (Some(d), _) => Some(d.clone()),
        (None, Some(t)) if !t.is_empty() => Some(t.clone()),
        _ => None,
    }
}

/// `" (main.go:12)"` for a frame with source, else `""`. The path is reduced to
/// its basename to fit the one-line status.
fn location_suffix(f: &StackFrame) -> String {
    match &f.source_path {
        Some(p) => format!(" ({}:{})", basename(p), f.line),
        None => String::new(),
    }
}

/// `"main.go:12"` for a frame with source (the dashboard Call Stack location
/// column), else `""`. Like `location_suffix` without the ` (...)` framing.
fn frame_location(f: &StackFrame) -> String {
    match &f.source_path {
        Some(p) => format!("{}:{}", basename(p), f.line),
        None => String::new(),
    }
}

/// The final path component (`/x/main.go` -> `main.go`).
fn basename(path: &str) -> &str {
    match path.rfind('/') {
        Some(i) => &path[i + 1..],
        None => path,
    }
}

/// Parse a `file:line` breakpoint spec: `Some((file, line))` when the text after
/// the LAST colon is a positive integer and a non-empty file precedes it, else
/// `None` (a function-name breakpoint). `main.parkLoop` -> None (no digits after
/// the colon); `main.go:12` -> Some(("main.go", 12)).
fn parse_file_line(spec: &str) -> Option<(&str, i64)> {
    let (file, num) = spec.rsplit_once(':')?;
    if file.is_empty() || num.is_empty() || !num.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let line: i64 = num.parse().ok()?;
    if line <= 0 {
        return None;
    }
    Some((file, line))
}
