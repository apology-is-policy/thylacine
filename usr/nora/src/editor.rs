// nora::editor -- the modal core (Helix/vim-style), adapted from Stratum's
// tui/src/editor.rs onto the native nora::text engine + kaua key events.
//
// Pure + host-testable: `handle_key` maps a `kaua::KeyEvent` to a buffer edit
// or a mode change. File I/O is NOT done here -- a `:w` / `:e` raises a
// `Request` the binary (nora::main) executes against libthyla-rs::fs, so the
// editor stays terminal-free and testable. The Stratum POC's system clipboard
// (pbcopy/pbpaste) becomes an internal yank register (Thylacine has no system
// clipboard at v1.0); everything else -- the four modes, the normal/insert/
// visual/command handlers, the `:w`/`:q`/`:wq`/`:q!` ex-commands -- ports 1:1,
// plus `/` search and `:e`.

use alloc::collections::VecDeque;
use alloc::string::{String, ToString};
use alloc::vec::Vec;
use kaua::event::{KeyCode, KeyEvent, Mods};

use crate::cells;
use crate::debug::DebugView;
use crate::save::{self, Known, Left, Sight, Spare, Stamp};
use crate::syntax::Lang;
use crate::text::{Pos, TextBuffer};
use crate::wrap;

/// What the engine asks of the session clipboard. The binary resolves it.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ClipboardRequest {
    Copy(String),
    Paste(BufferId),
}

/// One open buffer for as long as it is open, and never another. An index would not
/// do: closing a buffer moves the next one into its place.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BufferId(u64);

/// Who asked for each paste the client has taken and not answered, oldest first. An
/// answer can be waiting in the client's queue when the next paste is taken, and one
/// slot would hand it to the later asker.
#[derive(Default)]
pub struct PasteAskers(VecDeque<BufferId>);

impl PasteAskers {
    pub fn asked(&mut self, id: BufferId) {
        self.0.push_back(id);
    }

    pub fn answered(&mut self) -> Option<BufferId> {
        self.0.pop_front()
    }
}

/// The editor mode. `Command(buf)` holds the in-progress command/search line
/// (the leading `:` or `/` distinguishes the two on Enter).
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Mode {
    Normal,
    Insert,
    Visual,
    Command(String),
    /// The `[Space]` which-key menu, open over Normal: the next key invokes the
    /// matching entry (Helix-style), not an arrow-navigated selection.
    Menu,
    /// The `[Space]d` debug submenu, open over Normal while a session is live:
    /// the next key toggles a dashboard panel (a nested which-key level under
    /// `Menu`; reachable only via `[Space]` -> `d` when debugging).
    DebugMenu,
    /// The `[Space]` menu open over a selection, which it closes back to.
    VisualMenu,
    /// The buffer picker (Space-b): an arrow-selectable list of open buffers;
    /// Enter switches. `sel` is the highlighted buffer index.
    BufferPicker { sel: usize },
    /// The fuzzy file picker (Space-f): a `query` line over the cwd's files; the
    /// filtered list is arrow-selectable, Enter opens the file in a new buffer.
    FilePicker { query: String, sel: usize },
    /// The completion list (Ctrl-N in Insert), open over Insert: the candidates
    /// a language server offered for the cursor position. Enter inserts, Esc
    /// cancels, and BOTH return to Insert -- completion is a detour within a
    /// typing session, not a departure from it.
    Completion { sel: usize },
}

/// A file operation the editor requests but does not perform; the binary
/// executes it (file I/O lives outside the pure core) and reports back via
/// `mark_saved` / `load` / `set_status`.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Request {
    /// Write the buffer. `to` is the name of a save-as; `None` saves to the
    /// current filename. `over` (`:w!`) also replaces a file that the text did
    /// not come from.
    Save { to: Option<String>, over: bool },
    /// Open `path` in a new buffer (`:e` and the file picker).
    Open(String),
    /// Read the active buffer's file again and drop the buffer's text (`:e!`).
    Reload(String),
    /// List `path`'s files to populate the fuzzy file picker (Space-f). The
    /// binary reads the directory and calls `open_file_picker` back.
    ListDir(String),
}

/// A language-server query the editor wants made AT THE CURSOR, raised for the
/// binary's LSP client to issue (8e-2c).
///
/// A separate axis from [`Request`] on purpose. `Request` is file I/O the
/// binary performs synchronously and reports back; an `LspRequest` goes to a
/// server that may be absent, slow, or never answer, and its reply arrives on
/// a later poll-wake. Keeping them apart means the audited save/open path is
/// untouched by the language-server feature, and a client that never answers
/// can never wedge a save.
///
/// The editor deliberately does NOT name the file or the position: it has no
/// URI and no notion of the server's position encoding. It says "definition at
/// my cursor" and the host translates.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum LspRequest {
    /// Jump to the definition of the symbol at the cursor (`gd`).
    Definition,
    /// Describe the symbol at the cursor (`K`).
    Hover,
    /// Offer completions for the cursor position (Ctrl-N in Insert).
    Completion,
}

/// A debugger command the editor wants issued, raised by a `:` debug verb for
/// the binary's DAP host to drive against Ambush (8e-3e).
///
/// A third async axis alongside [`Request`] and [`LspRequest`], for the same
/// reasons (see [`LspRequest`]): the debugger is a persistent child that may be
/// absent, slow, or exit, and its events arrive on a later poll-wake. The editor
/// only relays these verbs and shows a status/scratch result -- it holds no
/// session state and speaks no protocol. Unlike an `LspRequest` (implicit at the
/// cursor) a debug command carries its own argument, since it names a program,
/// a breakpoint, or an expression rather than a screen position.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum DapRequest {
    /// Start debugging a program (`:debug <program>`).
    Launch(String),
    /// Set a breakpoint -- a function name, or `file:line` (`:break <spec>`).
    Break(String),
    /// Resume execution (`:cont` / `:c`).
    Continue,
    /// Step over one source line (`:next` / `:n`).
    Next,
    /// Step into a call (`:step` / `:s`).
    Step,
    /// Step out of the current function (`:stepout` / `:so`).
    StepOut,
    /// Show the call stack (`:bt`).
    Backtrace,
    /// Evaluate an expression in the current frame (`:print <expr>` / `:p`).
    Print(String),
    /// Select a call-stack frame by its dashboard row index (Call Stack `Enter`):
    /// jump the editor to the frame's source and re-scope the Variables tile to
    /// it. The index resolves against the host's own frame list.
    SelectFrame(usize),
    /// Select a goroutine by its dashboard row index (Goroutines `Enter`): switch
    /// the inspected thread and re-root the Call Stack on it. The index resolves
    /// against the host's own goroutine list.
    SelectGoroutine(usize),
    /// Expand the Variables tile's variable row at this flattened index (`l` on
    /// an expandable row): the host opens it and lazily fetches its children.
    ExpandVar(usize),
    /// Collapse the Variables tile's variable row at this flattened index (`h`).
    CollapseVar(usize),
    /// End the debug session (`:kill`).
    Kill,
}

/// Which dashboard pane holds keyboard focus (`Tab` cycles them; the focused
/// tile takes an ember border, NORA-IDE-UX section 2.3). `Editor` is the source
/// buffer; the rest are the debug tiles. Only meaningful while a debug session
/// is live -- the dashboard is collapsed otherwise.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum DashPane {
    Editor,
    Variables,
    CallStack,
    Goroutines,
    Console,
}

/// The debugger dashboard UI state (8f-2): the display/selection state the
/// renderer reads. The DAP data itself lives in the pushed [`DebugView`]; this
/// is only "which pane has focus" and "which Console tab is up", so it survives
/// a data refresh (a stop must not steal focus off the tile you were reading).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct DashState {
    /// The focused pane (`Tab` cycles it).
    pub focus: DashPane,
    /// The active Console tab (Program = 0, Debug = 1).
    pub console_tab: usize,
    /// The highlighted row in each selectable sidebar tile (`j`/`k` move it).
    /// `var_sel` indexes the flattened Variables rows -- the `locals` group node,
    /// then its leaves when expanded; the others index their flat lists. Clamped
    /// to the live row count at render, since a stop can shrink the data under a
    /// stale selection. Highlighted only on the FOCUSED tile.
    pub var_sel: usize,
    pub stack_sel: usize,
    pub gor_sel: usize,
    /// Whether the Variables `locals` group is expanded (`l`/`h` toggle it). The
    /// per-variable nested expand (a struct's fields, a slice's elements) is a
    /// later leg -- this is the one group node's collapse.
    pub locals_expanded: bool,
    /// Panel visibility + zoom (`[Space]d v`/`c`/`z`). `show_sidebar` /
    /// `show_console` hide the right tiles / the bottom Console so the editor
    /// reclaims the space; `zoom` fills the FOCUSED pane over everything else.
    /// Reset on session start/end, so a fresh session shows the full dashboard.
    pub show_sidebar: bool,
    pub show_console: bool,
    pub zoom: bool,
}

impl DashState {
    /// The state a freshly-opened dashboard starts in: focus on the source
    /// buffer, the Program console tab up, every selection at the top, the
    /// `locals` group open.
    fn new() -> Self {
        DashState {
            focus: DashPane::Editor,
            console_tab: 0,
            var_sel: 0,
            stack_sel: 0,
            gor_sel: 0,
            locals_expanded: true,
            show_sidebar: true,
            show_console: true,
            zoom: false,
        }
    }
}

/// One completion candidate, as the editor renders and applies it. The
/// protocol-free twin of the client's item -- same reasoning as `nora::diag`.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Candidate {
    /// What the list shows.
    pub label: String,
    /// Optional type/signature detail, shown dimmed after the label.
    pub detail: Option<String>,
    /// What Enter inserts (often the label, but a server may differ).
    pub insert: String,
}

/// A selection: a range from `anchor` to `head` (the caret). The rendered span
/// is `[min(anchor, head), max(anchor, head)]` inclusive. Multi-cursor
/// (`Editor::carets`) is a `Vec` of these; a match selected by `s` has its head
/// at the match's last char.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Sel {
    pub anchor: Pos,
    pub head: Pos,
}

impl Sel {
    /// The ordered inclusive range `(lo, hi)`.
    pub fn range(&self) -> (Pos, Pos) {
        if self.anchor <= self.head {
            (self.anchor, self.head)
        } else {
            (self.head, self.anchor)
        }
    }
}

/// One simultaneous multi-cursor edit (applied at every caret per keystroke).
#[derive(Clone, Copy)]
enum MultiEdit {
    Char(char),
    Newline,
    Backspace,
}

/// Shift `p` after a single-line inclusive delete of `[lo, hi]` (matches from
/// `s` are single-line, so `lo.0 == hi.0`).
fn shift_after_delete(p: Pos, lo: Pos, hi: Pos) -> Pos {
    if p.0 == lo.0 && p.1 > hi.1 {
        (p.0, p.1 - (hi.1 - lo.1 + 1))
    } else {
        p
    }
}

/// A find-char motion (`f`/`F`/`t`/`T`), repeatable by `;` / `,`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum FindKind {
    Forward,      // f: onto the next <char>
    ForwardTill,  // t: just before the next <char>
    Backward,     // F: onto the previous <char>
    BackwardTill, // T: just after the previous <char>
}

impl FindKind {
    /// The opposite direction (`,` repeats reversed).
    fn reversed(self) -> FindKind {
        match self {
            FindKind::Forward => FindKind::Backward,
            FindKind::Backward => FindKind::Forward,
            FindKind::ForwardTill => FindKind::BackwardTill,
            FindKind::BackwardTill => FindKind::ForwardTill,
        }
    }
}

/// A prefix awaiting its next key: a find-char target; the match-mode selector
/// (`m` -> `m` matches the bracket, `i`/`a` open a text object); or a text
/// object awaiting its object char (`mi(` / `ma{` / `miw`).
#[derive(Clone, Copy)]
enum Pending {
    FindChar(FindKind),
    Match,
    TextObject { around: bool },
    /// The `g` goto prefix (Helix goto-mode): `gg` top, `ge` end, `gd`
    /// definition. A count still binds directly (`42g` is goto-line, resolved
    /// before the prefix is ever set).
    Goto,
    /// The `]`/`[` bracket prefix: `]d`/`[d` next/prev diagnostic.
    Bracket { forward: bool },
}

/// A backgrounded buffer's parked state -- the per-buffer half of `Editor`. The
/// ACTIVE buffer lives in the Editor's own fields (so the per-mode handlers are
/// unchanged by multi-buffer); a buffer is saved here on switch-away and loaded
/// back on switch-to.
#[derive(Clone)]
struct DocState {
    id: BufferId,
    text: TextBuffer,
    filename: Option<String>,
    readonly: bool,
    modified: bool,
    on_disk: Option<Known>,
    spares: Vec<Spare>,
    top: usize,
    top_sub: usize,
    left: usize,
    anchor: Option<Pos>,
    last_search: String,
}

impl DocState {
    fn new(id: BufferId, filename: Option<String>, content: &str, readonly: bool) -> Self {
        DocState {
            id,
            text: TextBuffer::new(content),
            filename,
            readonly,
            modified: false,
            on_disk: None,
            spares: Vec::new(),
            top: 0,
            top_sub: 0,
            left: 0,
            anchor: None,
            last_search: String::new(),
        }
    }
}

/// The editor state. The first block of fields is the ACTIVE buffer (mirrored
/// into `bufs[active]` on switch-away); `mode`/`wrap`/`register`/`status` etc.
/// are editor-global (shared across buffers).
pub struct Editor {
    pub text: TextBuffer,
    pub mode: Mode,
    pub filename: Option<String>,
    pub readonly: bool,
    pub modified: bool,
    /// The file `filename` names, as it was when the text came from it or was
    /// saved there: only such a file does a plain `:w` replace.
    on_disk: Option<Known>,
    /// Copies of the text beside its file, for as long as no file is sure to
    /// have it. The next good save makes them needless.
    spares: Vec<Spare>,
    /// First visible logical row (vertical scroll); maintained by `scroll_to`.
    pub top: usize,
    /// First visible VISUAL sub-row within `top`'s logical line (soft-wrap only;
    /// always 0 when `wrap` is off). Maintained by `scroll_to`.
    pub top_sub: usize,
    /// First visible column (horizontal scroll). Non-wrap only -- a clipped long
    /// line scrolls sideways to keep the cursor visible; always 0 in wrap mode.
    /// Maintained by `scroll_to`.
    pub left: usize,
    /// Soft-wrap mode: wrap long logical lines at the viewport width vs. clip
    /// them at the right edge. Toggled at runtime via the `[Space]` menu.
    pub wrap: bool,
    /// A transient one-line message (cleared at the next key).
    pub status: Option<String>,
    /// Set when the editor wants to terminate (the binary breaks its loop).
    pub quit: bool,
    /// `:wq` waits for its save: only one that was done ends the editor.
    leaving: bool,
    /// Language-server diagnostics for the ACTIVE buffer, published by the
    /// binary's LSP client (8e-2). Protocol-free (see `nora::diag`); the
    /// engine only renders them. Cleared on every buffer switch/open, since
    /// they are keyed to the file that was showing.
    pub diags: crate::diag::Diagnostics,
    /// A language-server description of the symbol under the cursor (`K`),
    /// drawn last as a transient popup. NON-MODAL: the next key dismisses it
    /// and still does its job, so hover never costs a keystroke.
    hover: Option<String>,
    /// The candidates behind `Mode::Completion`. Held outside the mode so the
    /// list survives the selection moving, and is dropped when the mode closes.
    completion: Vec<Candidate>,
    /// The prefix already typed at the cursor when completion was requested,
    /// replaced by the accepted candidate. Without it, accepting `Println`
    /// after typing `Pri` would yield `PriPrintln`.
    completion_prefix: String,
    /// A language-server query awaiting the binary (see [`LspRequest`]).
    lsp_request: Option<LspRequest>,
    /// A debugger command awaiting the binary (see [`DapRequest`]).
    dap_request: Option<DapRequest>,
    /// The debugger dashboard snapshot (8f-2), pushed by the binary's DAP host.
    /// `Some` == a session is live == the dashboard is shown; `None` == the
    /// editor is full-width (NORA-IDE-UX section 2.2, auto-collapse).
    debug: Option<DebugView>,
    /// The line the debugger is stopped at: `(source basename, 0-based line)`.
    /// Highlighted with a `▸` marker while the active buffer's basename matches
    /// (the binary's DWARF path is the host build path, so the match is by
    /// basename, not full path). Cleared when the target resumes / exits.
    debug_line: Option<(String, usize)>,
    /// The dashboard focus/tab state, persisting across data refreshes.
    dash: DashState,
    /// Where to put the cursor once a cross-file jump's buffer has loaded.
    /// Applied by `open_buffer`, which is the single point where a newly-read
    /// file becomes the active buffer.
    pending_jump: Option<Pos>,
    /// Visual-mode selection anchor (the other end is the cursor).
    anchor: Option<Pos>,
    /// The local yank/paste register, separate from the shared clipboard.
    register: String,
    clipboard_request: Option<ClipboardRequest>,
    /// Multi-cursor selections (Helix `%`/`s`/`,`). Empty == single-cursor mode
    /// (the `TextBuffer` cursor + `anchor`), so single-cursor paths are
    /// untouched; non-empty == multi, with `carets[0]` the primary (synced to
    /// the `TextBuffer` cursor). Transient -- cleared on a buffer switch.
    carets: Vec<Sel>,
    /// The in-progress `s` (select-within) literal pattern; `Some` routes keys
    /// to the prompt and renders a `select:` line.
    split_buf: Option<String>,
    /// A one-key prefix awaiting its next key (`f`/`F`/`t`/`T` target, or `m`).
    pending: Option<Pending>,
    /// The numeric count prefix being typed (`3w`, `5j`); `None` until a digit
    /// starts it. Consumed (reset to `None`) by the next motion / edit.
    count: Option<usize>,
    /// The last find-char motion, repeated by `;` (same) / `,` (reversed).
    last_find: Option<(FindKind, char)>,
    /// Last `/` pattern, repeated by `n`.
    last_search: String,
    /// A pending file op for the binary to execute.
    request: Option<Request>,
    /// All open buffers' parked state. `bufs[active]` mirrors the live fields
    /// above (refreshed on switch-away); `bufs.len() >= 1` always.
    bufs: Vec<DocState>,
    /// Index of the active buffer within `bufs`.
    active: usize,
    active_id: BufferId,
    next_buffer_id: u64,
    /// Cached text-region width from the last `scroll_to` (the binary's
    /// viewport). Wrap-aware vertical movement needs the wrap width at key time,
    /// before the next render; 0 until the first frame (the initial redraw runs
    /// before any key, so this is set before the first movement).
    vp_tw: u16,
    /// Fuzzy-file-picker candidates (the cwd's file names), set by the binary
    /// when the picker opens (Space-f -> Request::ListDir -> open_file_picker).
    file_entries: Vec<String>,
}

impl Editor {
    /// A new editor over `content`. `filename` is the save target (`None` for
    /// an unnamed buffer); `readonly` disables edits (a `nora -R` view).
    pub fn new(filename: Option<String>, content: &str, readonly: bool) -> Self {
        let d = DocState::new(BufferId(0), filename, content, readonly);
        let mut ed = Editor {
            text: TextBuffer::new(""),
            mode: Mode::Normal,
            filename: None,
            readonly: false,
            modified: false,
            on_disk: None,
            spares: Vec::new(),
            top: 0,
            top_sub: 0,
            left: 0,
            wrap: false,
            status: None,
            quit: false,
            leaving: false,
            diags: crate::diag::Diagnostics::new(),
            hover: None,
            completion: Vec::new(),
            completion_prefix: String::new(),
            lsp_request: None,
            dap_request: None,
            debug: None,
            debug_line: None,
            dash: DashState::new(),
            pending_jump: None,
            anchor: None,
            register: String::new(),
            clipboard_request: None,
            carets: Vec::new(),
            split_buf: None,
            pending: None,
            count: None,
            last_find: None,
            last_search: String::new(),
            request: None,
            bufs: Vec::new(),
            active: 0,
            active_id: d.id,
            next_buffer_id: 1,
            vp_tw: 0,
            file_entries: Vec::new(),
        };
        ed.bufs.push(d.clone());
        ed.load_active(d);
        ed
    }

    /// The short mode tag for the status line.
    pub fn mode_str(&self) -> &'static str {
        match self.mode {
            // The menu + pickers overlay Normal -- show the underlying chip.
            Mode::Normal
            | Mode::Menu
            | Mode::DebugMenu
            | Mode::BufferPicker { .. }
            | Mode::FilePicker { .. } => {
                if self.readonly {
                    "VIEW"
                } else {
                    "NOR"
                }
            }
            // Completion overlays Insert -- the chip stays INS because that is
            // the mode Enter and Esc both return to.
            Mode::Insert | Mode::Completion { .. } => "INS",
            Mode::Visual | Mode::VisualMenu => "VIS",
            Mode::Command(_) => "CMD",
        }
    }

    /// The in-progress command line (`:`/`/` + text), if in command mode.
    pub fn command_buf(&self) -> Option<&str> {
        match &self.mode {
            Mode::Command(s) => Some(s),
            _ => None,
        }
    }

    /// The open which-key menu's entries as `(key, label)` (for the view) --
    /// the root `[Space]` menu, or the `[Space]d` debug submenu.
    pub fn menu_entries(&self) -> Vec<(char, &'static str)> {
        self.menu_table().iter().map(|m| (m.key, m.label)).collect()
    }

    /// The which-key popup title for the open menu (root vs the debug submenu).
    pub fn menu_title(&self) -> &'static str {
        if matches!(self.mode, Mode::DebugMenu) {
            " <space>d "
        } else {
            " <space> "
        }
    }

    /// The menu table for the current mode (the root `MENU` or `DEBUG_MENU`).
    fn menu_table(&self) -> &'static [MenuItem] {
        match self.mode {
            Mode::DebugMenu => DEBUG_MENU,
            Mode::VisualMenu => VISUAL_MENU,
            _ => MENU,
        }
    }

    /// Whether a which-key menu (root or debug submenu) is open.
    pub fn menu_open(&self) -> bool {
        matches!(self.mode, Mode::Menu | Mode::DebugMenu | Mode::VisualMenu)
    }

    /// The buffer-picker's highlighted index, if it is open.
    pub fn buffer_picker_sel(&self) -> Option<usize> {
        match self.mode {
            Mode::BufferPicker { sel } => Some(sel),
            _ => None,
        }
    }

    /// The file-picker's `(query, sel)`, if it is open.
    pub fn file_picker_state(&self) -> Option<(&str, usize)> {
        match &self.mode {
            Mode::FilePicker { query, sel } => Some((query.as_str(), *sel)),
            _ => None,
        }
    }

    /// The file-picker candidates filtered by the current query (a fuzzy
    /// subsequence match), in the original (sorted) order.
    pub fn file_picker_filtered(&self) -> Vec<String> {
        let q = match &self.mode {
            Mode::FilePicker { query, .. } => query.as_str(),
            _ => return Vec::new(),
        };
        self.file_entries
            .iter()
            .filter(|n| fuzzy_match(q, n))
            .cloned()
            .collect()
    }

    /// Populate + open the fuzzy file picker (the binary calls this in response
    /// to a `Request::ListDir`, passing the directory's file names).
    pub fn open_file_picker(&mut self, entries: Vec<String>) {
        self.file_entries = entries;
        self.mode = Mode::FilePicker {
            query: String::new(),
            sel: 0,
        };
    }

    // -- language-server seam (8e-2c) -------------------------------------
    //
    // The editor raises requests and accepts answers; it never speaks a
    // protocol, knows a URI, or blocks. Every answer is optional: a server
    // that says nothing simply leaves the editor as it was.

    /// Take the pending language-server query, if any (the binary's LSP client
    /// polls this like `take_request`).
    pub fn take_lsp_request(&mut self) -> Option<LspRequest> {
        self.lsp_request.take()
    }

    /// Take the pending debugger command, if any (the binary's DAP host polls
    /// this like `take_lsp_request`). `DapRequest::Launch` starts a session; the
    /// rest act on the live one.
    pub fn take_dap_request(&mut self) -> Option<DapRequest> {
        self.dap_request.take()
    }

    /// Take the pending shared-clipboard request, if any. The engine knows nothing of
    /// where the clipboard is: the binary resolves this and calls `paste_text` back.
    pub fn take_clipboard_request(&mut self) -> Option<ClipboardRequest> {
        self.clipboard_request.take()
    }

    pub fn is_readonly(&self) -> bool {
        self.readonly
    }

    /// Whether a key would edit the buffer, rather than a debugger tile.
    fn editing_buffer(&self) -> bool {
        !self.readonly && !(self.debugging() && self.dash.focus != DashPane::Editor)
    }

    fn end_selection(&mut self) {
        if matches!(self.mode, Mode::Visual) {
            self.anchor = None;
            self.carets.clear();
            self.mode = Mode::Normal;
        }
    }

    /// A second clipboard key in one burst, before the binary has taken the first.
    fn clipboard_key_waiting(&mut self) -> bool {
        let waiting = self.clipboard_request.is_some();
        if waiting {
            self.status = Some("clipboard: still busy with the last request".to_string());
        }
        waiting
    }

    /// Space y: every selection, several joined with LF, CRLF and CR exported as LF. The
    /// local register is not touched, as a local yank never reaches the clipboard.
    fn clipboard_copy(&mut self) {
        if self.clipboard_key_waiting() {
            return;
        }
        let ranges = self.selection_ranges();
        if ranges.is_empty() {
            self.status = Some("nothing selected to copy".to_string());
            return;
        }
        let parts: Vec<String> = ranges
            .iter()
            .map(|&(lo, hi)| self.text.range_text(lo, hi))
            .collect();
        let text = parts.join("\n").replace("\r\n", "\n").replace('\r', "\n");
        self.clipboard_request = Some(ClipboardRequest::Copy(text));
        self.end_selection();
    }

    /// Space p. The text lands when it arrives, at the cursor as it is then, in this
    /// buffer or nowhere.
    fn clipboard_paste(&mut self) {
        if !self.editing_buffer() {
            self.status = Some("nothing here to paste into".to_string());
            return;
        }
        if self.clipboard_key_waiting() {
            return;
        }
        self.clipboard_request = Some(ClipboardRequest::Paste(self.active_id));
        self.end_selection();
    }

    /// The clipboard's text has arrived for the buffer `into`. One undo step, or no
    /// change at all.
    pub fn paste_text(&mut self, into: BufferId, text: &str) -> bool {
        if into != self.active_id {
            self.status =
                Some("clipboard: the buffer that asked is not showing; nothing pasted".to_string());
            return false;
        }
        let ready = self.editing_buffer()
            && self.split_buf.is_none()
            && matches!(self.mode, Mode::Normal | Mode::Insert | Mode::Visual);
        if !ready {
            self.status = Some("clipboard: paste not applied here".to_string());
            return false;
        }
        if text.is_empty() {
            self.status = Some("clipboard: it is empty; nothing pasted".to_string());
            return false;
        }
        if self.text.try_paste(text).is_err() {
            self.status = Some("clipboard: no memory for the paste; nothing changed".to_string());
            return false;
        }
        // Their positions no longer name what they did.
        self.carets.clear();
        self.end_selection();
        self.modified = true;
        self.status = Some("pasted".to_string());
        true
    }

    /// The debugger dashboard snapshot, or `None` when no session is live (the
    /// dashboard is collapsed and the editor renders full-width).
    pub fn debug_view(&self) -> Option<&DebugView> {
        self.debug.as_ref()
    }

    /// The dashboard focus/tab state the renderer reads.
    pub fn dash(&self) -> &DashState {
        &self.dash
    }

    /// Is a debug session live (the dashboard shown)?
    pub fn debugging(&self) -> bool {
        self.debug.is_some()
    }

    /// Push (or clear) the dashboard snapshot -- the binary's DAP host is the
    /// only caller. Opening a session (the first `Some` after a `None`) resets
    /// the dashboard to focus the source buffer; ending it (a `None`) collapses
    /// back. A data refresh MID-session keeps the current focus + tab, so a stop
    /// never yanks focus off the tile you were reading.
    pub fn set_debug_view(&mut self, view: Option<DebugView>) {
        let was_live = self.debug.is_some();
        if view.is_none() || !was_live {
            self.dash = DashState::new();
        }
        self.debug = view;
    }

    /// Follow the debugger to its stopped line: record it (highlighted with a
    /// `▸` while the active buffer's basename matches) and, when this IS that
    /// buffer, place the cursor there so `scroll_to` brings it into view. Matched
    /// by BASENAME because a compiled binary's DWARF source path is the host
    /// build path, not the guest path the file was opened at.
    pub fn follow_debug(&mut self, basename: &str, line0: usize) {
        self.debug_line = Some((String::from(basename), line0));
        if self.filename_basename() == Some(basename) {
            let line = line0.min(self.text.line_count().saturating_sub(1));
            self.text.set_cursor(line, 0);
        }
    }

    /// Drop the stopped-line highlight (the target resumed / exited).
    pub fn clear_debug_line(&mut self) {
        self.debug_line = None;
    }

    /// The 0-based line the debugger is stopped at IN THE ACTIVE BUFFER (basename
    /// match) -- the renderer marks it. `None` when nothing is stopped, or the
    /// stop is in a different file than the one on screen.
    pub fn debug_line_row(&self) -> Option<usize> {
        let (base, line) = self.debug_line.as_ref()?;
        (self.filename_basename() == Some(base.as_str())).then_some(*line)
    }

    /// The basename of the active buffer's filename
    /// (`/goroot/demo/nora-demo.go` -> `nora-demo.go`); `None` when unnamed.
    fn filename_basename(&self) -> Option<&str> {
        self.filename.as_deref().map(|p| p.rsplit('/').next().unwrap_or(p))
    }

    /// Move the cursor to `(line0, col0)` in whichever OPEN buffer has basename
    /// `basename`: the active buffer when it matches (the common single-file
    /// case), else another open buffer (switching to it). Returns `false` when no
    /// open buffer matches -- WITHOUT opening a new one.
    ///
    /// A debugger stack frame's source path is the host DWARF build path, not the
    /// guest path the file was opened at, so a frame jump matches by BASENAME
    /// against the buffers already on screen (like `follow_debug`). This is why it
    /// does not route through `jump_to`/`Request::Open`: opening the host path
    /// would fail on the guest and leave a blank buffer.
    pub fn jump_to_open_basename(&mut self, basename: &str, line0: usize, col0: usize) -> bool {
        if self.filename_basename() == Some(basename) {
            let line = line0.min(self.text.line_count().saturating_sub(1));
            self.text.set_cursor(line, col0);
            return true;
        }
        let active = self.active;
        let idx = self.bufs.iter().enumerate().find_map(|(i, d)| {
            (i != active
                && d.filename.as_deref().map(|p| p.rsplit('/').next().unwrap_or(p))
                    == Some(basename))
            .then_some(i)
        });
        let Some(i) = idx else { return false };
        self.switch_to(i);
        let line = line0.min(self.text.line_count().saturating_sub(1));
        self.text.set_cursor(line, col0);
        true
    }

    /// Cycle dashboard focus (`Tab`): Editor -> Variables -> CallStack ->
    /// Goroutines -> Console -> Editor, SKIPPING any pane a `[Space]d` toggle
    /// has hidden (so Tab never lands on an invisible tile). A no-op when not
    /// debugging.
    fn cycle_focus(&mut self) {
        if !self.debugging() {
            return;
        }
        const ORDER: [DashPane; 5] = [
            DashPane::Editor,
            DashPane::Variables,
            DashPane::CallStack,
            DashPane::Goroutines,
            DashPane::Console,
        ];
        let cur = ORDER.iter().position(|&p| p == self.dash.focus).unwrap_or(0);
        for step in 1..=ORDER.len() {
            let cand = ORDER[(cur + step) % ORDER.len()];
            if self.pane_visible(cand) {
                self.dash.focus = cand;
                return;
            }
        }
    }

    /// Whether a dashboard pane is currently shown (the focus cycle skips a
    /// hidden one). The Editor is always visible; the sidebar tiles and the
    /// Console follow their `[Space]d` visibility toggles.
    fn pane_visible(&self, p: DashPane) -> bool {
        match p {
            DashPane::Editor => true,
            DashPane::Variables | DashPane::CallStack | DashPane::Goroutines => {
                self.dash.show_sidebar
            }
            DashPane::Console => self.dash.show_console,
        }
    }

    /// Handle a key while a dashboard tile (not the editor) holds focus.
    /// Navigation only: `j`/`k` move the selection, `g`/`G` jump to the
    /// ends, `l`/`h` open/shut the Variables group or step the Console tabs,
    /// `Tab` cycles focus, `Esc` returns to the editor. `[Space]` opens the
    /// which-key menu (so `[Space]d z` can zoom the tile you are reading without
    /// first Esc-ing to the editor). Every other key is inert, so a stray
    /// keystroke over a tile can never edit the buffer.
    fn dash_nav(&mut self, key: KeyEvent) {
        match key.code {
            KeyCode::Tab => self.cycle_focus(),
            KeyCode::Esc => self.dash.focus = DashPane::Editor,
            KeyCode::Char(' ') => self.mode = Mode::Menu,
            KeyCode::Char('j') | KeyCode::Down => self.dash_move(1),
            KeyCode::Char('k') | KeyCode::Up => self.dash_move(-1),
            KeyCode::Char('g') => self.dash_move_top(),
            KeyCode::Char('G') => self.dash_move_bottom(),
            KeyCode::Char('l') | KeyCode::Right => self.dash_expand(true),
            KeyCode::Char('h') | KeyCode::Left => self.dash_expand(false),
            KeyCode::Enter => self.dash_activate(),
            _ => {}
        }
    }

    /// `Enter` on a tile: act on the selected row. Call Stack raises a
    /// `SelectFrame` (the host jumps the editor to the frame + re-scopes the
    /// Variables tile); Goroutines raises a `SelectGoroutine` (the host re-roots
    /// the stack on that thread). The request carries the row index clamped to
    /// the live count, so a stale selection after a data shrink names a live row,
    /// and the host resolves it against its own list. The other tiles carry no
    /// per-row action yet (the per-variable expand arrives with the lazy tree),
    /// so `Enter` is inert there -- never an edit.
    fn dash_activate(&mut self) {
        let rows = self.dash_rows();
        if rows == 0 {
            return;
        }
        let idx = |sel: usize| sel.min(rows - 1);
        match self.dash.focus {
            DashPane::CallStack => {
                self.dap_request = Some(DapRequest::SelectFrame(idx(self.dash.stack_sel)));
            }
            DashPane::Goroutines => {
                self.dap_request = Some(DapRequest::SelectGoroutine(idx(self.dash.gor_sel)));
            }
            DashPane::Variables | DashPane::Console | DashPane::Editor => {}
        }
    }

    /// The number of selectable rows in the focused tile (for clamping the
    /// selection). Variables counts the flattened tree rows -- the `locals`
    /// group node, plus its leaves when the group is expanded; the others are
    /// their flat lists. The Console tail-follows, so it has no row cursor.
    fn dash_rows(&self) -> usize {
        let dv = match &self.debug {
            Some(d) => d,
            None => return 0,
        };
        match self.dash.focus {
            DashPane::Variables => {
                if self.dash.locals_expanded {
                    1 + dv.locals.len()
                } else {
                    1
                }
            }
            DashPane::CallStack => dv.frames.len(),
            DashPane::Goroutines => dv.goroutines.len(),
            DashPane::Console | DashPane::Editor => 0,
        }
    }

    /// A mutable handle on the focused tile's selection field (`None` for the
    /// Console + the Editor, which carry no row cursor).
    fn dash_sel_mut(&mut self) -> Option<&mut usize> {
        match self.dash.focus {
            DashPane::Variables => Some(&mut self.dash.var_sel),
            DashPane::CallStack => Some(&mut self.dash.stack_sel),
            DashPane::Goroutines => Some(&mut self.dash.gor_sel),
            DashPane::Console | DashPane::Editor => None,
        }
    }

    /// Move the focused tile's selection by `delta` rows, clamping a stale
    /// selection to the live row count first (a stop can shrink the data).
    fn dash_move(&mut self, delta: i32) {
        let rows = self.dash_rows();
        if rows == 0 {
            return;
        }
        let max = (rows - 1) as i64;
        if let Some(sel) = self.dash_sel_mut() {
            let cur = (*sel as i64).min(max);
            *sel = (cur + delta as i64).clamp(0, max) as usize;
        }
    }

    fn dash_move_top(&mut self) {
        if let Some(sel) = self.dash_sel_mut() {
            *sel = 0;
        }
    }

    fn dash_move_bottom(&mut self) {
        let rows = self.dash_rows();
        if rows == 0 {
            return;
        }
        let last = rows - 1;
        if let Some(sel) = self.dash_sel_mut() {
            *sel = last;
        }
    }

    /// `l`/`h` (expand / collapse): open or shut the Variables `locals` group or
    /// an expandable variable row, or step the two Console tabs. Inert on the
    /// flat Call Stack / Goroutines tiles (their rows have no children).
    fn dash_expand(&mut self, open: bool) {
        match self.dash.focus {
            DashPane::Variables => {
                if self.dash.var_sel == 0 {
                    // Row 0 is the "locals" group: toggle the whole group.
                    self.dash.locals_expanded = open;
                    if !open {
                        // Collapsed -> the group node is the only row left.
                        self.dash.var_sel = 0;
                    }
                } else {
                    // A variable row (`dv.locals[var_sel - 1]`): only an
                    // expandable one acts -- the host opens/shuts it, fetching
                    // children lazily on the first expand. `expandable` is copied
                    // out so the read of `self.debug` ends before `dap_request`.
                    let i = self.dash.var_sel - 1;
                    let expandable = self
                        .debug
                        .as_ref()
                        .and_then(|dv| dv.locals.get(i))
                        .map(|r| r.expandable)
                        .unwrap_or(false);
                    if expandable {
                        self.dap_request = Some(if open {
                            DapRequest::ExpandVar(i)
                        } else {
                            DapRequest::CollapseVar(i)
                        });
                    }
                }
            }
            // Two tabs (Program = 0, Debug = 1): l -> Debug, h -> Program.
            DashPane::Console => self.dash.console_tab = usize::from(open),
            _ => {}
        }
    }

    /// The hover text currently displayed, if any.
    pub fn hover(&self) -> Option<&str> {
        self.hover.as_deref()
    }

    /// Show hover text for the cursor's symbol. Empty text is treated as no
    /// answer, so a server replying with a blank string cannot open an empty
    /// box over the user's code.
    pub fn show_hover(&mut self, text: String) {
        if text.trim().is_empty() {
            self.status = Some("no hover information".to_string());
            return;
        }
        self.hover = Some(cells::untabbed(&text));
    }

    /// The completion list and its highlighted index, if the popup is open.
    pub fn completion_state(&self) -> Option<(&[Candidate], usize)> {
        match self.mode {
            Mode::Completion { sel } => Some((self.completion.as_slice(), sel)),
            _ => None,
        }
    }

    /// Open the completion popup over Insert mode.
    ///
    /// An empty list says so and stays in Insert -- an empty popup would be a
    /// mode the user has to escape from to learn nothing. Ignored unless the
    /// editor is still in Insert: the answer is asynchronous, and by the time
    /// it lands the user may have left insert, switched buffers, or opened a
    /// picker. Completing into a mode that did not ask for it would be an edit
    /// the user never initiated.
    pub fn show_completion(&mut self, items: Vec<Candidate>) {
        if self.mode != Mode::Insert {
            return;
        }
        if items.is_empty() {
            self.status = Some("no completions".to_string());
            return;
        }
        self.completion_prefix = self.word_prefix_at_cursor();
        self.completion = items;
        self.mode = Mode::Completion { sel: 0 };
    }

    /// Move the cursor to `(line, col)` -- in `path` when it differs from the
    /// active buffer's file, in the current buffer otherwise (go-to-definition).
    ///
    /// A cross-file jump cannot complete here: the file has to be read first,
    /// which is the binary's job. So it raises `Request::Open` and parks the
    /// position, which `open_buffer` applies once the buffer exists.
    ///
    /// The answer comes when the server has it, seconds after the key perhaps.
    /// A person who is typing by then would type the rest into another place.
    pub fn jump_to(&mut self, path: Option<String>, line: usize, col: usize) {
        if !matches!(self.mode, Mode::Normal) || self.pending.is_some() || self.split_buf.is_some()
        {
            let name = path
                .as_deref()
                .or(self.filename.as_deref())
                .unwrap_or("here");
            self.status = Some(alloc::format!("definition: {}:{}", name, line + 1));
            return;
        }
        let elsewhere = match (&path, &self.filename) {
            (Some(p), Some(cur)) => p != cur,
            (Some(_), None) => true,
            (None, _) => false,
        };
        if elsewhere {
            self.pending_jump = Some((line, col));
            self.visit(path.unwrap_or_default());
            return;
        }
        self.text.set_cursor(line, col);
    }

    /// Show `path`: the buffer that holds it, or a new one once the binary has
    /// read the file. Of two buffers of one file each save would undo the other.
    fn visit(&mut self, path: String) {
        let named = |&i: &usize| self.name_of(i) == Some(path.as_str());
        match (0..self.bufs.len()).find(named) {
            Some(i) => {
                self.switch_to(i);
                self.land();
            }
            None => self.request = Some(Request::Open(path)),
        }
    }

    fn name_of(&self, i: usize) -> Option<&str> {
        match i == self.active {
            true => self.filename.as_deref(),
            false => self.bufs[i].filename.as_deref(),
        }
    }

    /// Whether the buffer `i` is of the file at `path`, which is `there`: it has this name, or its
    /// own name leads to the same file now. The stamp that its text came with does not tell: the
    /// number of a file that is gone goes to a new one. But a file of another server is another
    /// file, and that server is not asked: it may never answer, and nobody spoke of its file.
    fn holds(&self, i: usize, path: &str, there: Option<Stamp>, sight: &dyn Sight) -> bool {
        let (name, known) = match i == self.active {
            true => (self.filename.as_deref(), self.on_disk),
            false => (self.bufs[i].filename.as_deref(), self.bufs[i].on_disk),
        };
        let had = known.and_then(|k| k.stamp);
        let same = |s: Stamp| {
            had.is_some_and(|h| h.dev == s.dev)
                && name
                    .and_then(|n| sight.at(n))
                    .is_some_and(|n| n.same_file(&s))
        };
        name == Some(path) || there.is_some_and(same)
    }

    /// Bring the buffer that holds the file at `path` to the front, whatever name it was opened
    /// by. False: no buffer does.
    pub fn show_file(&mut self, path: &str, there: Stamp, sight: &dyn Sight) -> bool {
        let holds = |&i: &usize| self.holds(i, path, Some(there), sight);
        let Some(i) = (0..self.bufs.len()).find(holds) else {
            return false;
        };
        self.switch_to(i);
        self.land();
        let name = self.filename.as_deref().unwrap_or(path);
        self.status = Some(alloc::format!("{} is open already", name));
        true
    }

    /// Place the cursor where a cross-file jump wants it, now that its file is
    /// the active buffer. Taken, so that no later file inherits it.
    fn land(&mut self) {
        if let Some((line, col)) = self.pending_jump.take() {
            self.text.set_cursor(line, col);
        }
    }

    /// Record that a file could not be opened.
    pub fn open_failed(&mut self, why: String) {
        self.pending_jump = None;
        self.status = Some(why);
    }

    /// The word characters immediately before the cursor -- the prefix a
    /// completion replaces.
    fn word_prefix_at_cursor(&self) -> String {
        let (row, col) = self.text.cursor();
        let line = self.text.line(row);
        let chars: Vec<char> = line.chars().take(col).collect();
        let start = chars
            .iter()
            .rposition(|c| !(c.is_alphanumeric() || *c == '_'))
            .map(|i| i + 1)
            .unwrap_or(0);
        chars[start..].iter().collect()
    }

    /// The `:` ex-commands matching what is typed, as `(name, description)` for
    /// the live command popup (empty unless in `:` command mode). The verb is the
    /// first token after `:`; an empty verb lists every command.
    pub fn command_completions(&self) -> Vec<(&'static str, &'static str)> {
        let line = match &self.mode {
            Mode::Command(b) => b.as_str(),
            _ => return Vec::new(),
        };
        // Only the ':' command line gets completions, not '/' search.
        let rest = match line.strip_prefix(':') {
            Some(r) => r,
            None => return Vec::new(),
        };
        let verb = rest.split_whitespace().next().unwrap_or("");
        COMMANDS
            .iter()
            .filter(|c| c.0.starts_with(verb))
            .copied()
            .collect()
    }

    /// The visual selection span `(lo, hi)` inclusive, if in visual mode.
    pub fn selection(&self) -> Option<(Pos, Pos)> {
        match (self.mode.clone(), self.anchor) {
            (Mode::Visual | Mode::VisualMenu, Some(a)) => {
                let c = self.text.cursor();
                if a <= c {
                    Some((a, c))
                } else {
                    Some((c, a))
                }
            }
            _ => None,
        }
    }

    /// The syntax-highlight language for the active buffer, from its filename
    /// (the renderer asks per frame; no stored state to keep in sync).
    pub fn lang(&self) -> Lang {
        Lang::from_filename(self.filename.as_deref())
    }

    /// Whether to show the new-user `:help` nudge in the corner: a pristine,
    /// unnamed, unmodified buffer with no overlay open (it fades the moment you
    /// type, open, or name a file -- the "I'm just exploring" moment only).
    pub fn show_hint(&self) -> bool {
        self.filename.is_none()
            && !self.modified
            && self.text.content().is_empty()
            && self.carets.is_empty()
            && matches!(self.mode, Mode::Normal)
    }

    /// Take the pending file request (the binary calls this after each key).
    pub fn take_request(&mut self) -> Option<Request> {
        self.request.take()
    }

    /// Whether a save to `path` may replace the file that is `there`: the one the text came from,
    /// as it was then, or any that the person names with `!`. If not, why, and what to type: a
    /// command that takes another file than this one is no advice. Never one that another buffer
    /// holds, whose own save would undo this one.
    pub fn may_replace(
        &self,
        path: &str,
        there: Option<Stamp>,
        over: bool,
        sight: &dyn Sight,
    ) -> Result<(), String> {
        let held = |&i: &usize| i != self.active && self.holds(i, path, there, sight);
        if let Some(i) = (0..self.bufs.len()).find(held) {
            let name = self.name_of(i).unwrap_or(path);
            return Err(alloc::format!(
                "open in another buffer (:e! {} shows it)",
                name
            ));
        }
        if over {
            return Ok(());
        }
        let own = self.filename.as_deref() == Some(path);
        let same = |k: &Known| k.stamp.zip(there).is_some_and(|(k, t)| k.same_file(&t));
        let known = self.on_disk.filter(|k| own || same(k));
        if known.is_some_and(|k| k.still(path, there, sight)) {
            return Ok(());
        }
        let what = match known {
            Some(_) => "changed on the disk",
            None => "the file exists",
        };
        Err(match own {
            true => alloc::format!("{} (:w! replaces, :e! rereads)", what),
            false => alloc::format!("{} (:w! {} replaces it)", what, path),
        })
    }

    /// The copies that earlier saves of this buffer left, and those of an earlier editor.
    pub fn spares(&self) -> &[Spare] {
        &self.spares
    }

    /// A save to `path` was done, and has removed the copies for that file.
    pub fn drop_spares(&mut self, path: &str) {
        self.spares.retain(|s| s.of != path);
    }

    /// Record a successful save (the binary calls this after writing), and what the file is now.
    pub fn mark_saved(&mut self, path: String, text: &str, now: Option<Stamp>) {
        self.status = Some(string_fmt_saved(&path, text.len()));
        self.filename = Some(path);
        self.modified = false;
        self.on_disk = Some(Known::of(text, now));
        if core::mem::take(&mut self.leaving) {
            self.try_quit();
        }
    }

    /// Record a save to a server that knows no fsync. It has the text, and
    /// nobody says for how long: a variable in /env ends with this process. So
    /// a `:wq` stays, and the words are read.
    pub fn mark_taken(&mut self, path: String, text: &str, now: Option<Stamp>) {
        self.leaving = false;
        self.mark_saved(path, text, now);
        self.add_status(", but to no disk");
    }

    /// Record a save that did not begin: no file was touched. The editor stays, also behind a
    /// `:wq`.
    pub fn save_refused(&mut self, why: String) {
        self.leaving = false;
        self.status = Some(why);
    }

    /// Record a save to `path` that broke off, or that the file's server lost, what the file is
    /// now, and the copy that has the text. If it is the buffer's own, no file may have the text
    /// any more. Another one says nothing about the buffer.
    pub fn save_failed(
        &mut self,
        path: &str,
        why: String,
        now: Option<Stamp>,
        spare: Option<Spare>,
    ) {
        self.save_refused(why);
        self.spares.extend(spare);
        let known = self.on_disk.and_then(|k| k.stamp);
        let same = |s: Stamp| known.is_some_and(|k| k.same_file(&s));
        if self.filename.as_deref() == Some(path) || now.is_some_and(same) {
            self.modified |= !self.text.content().is_empty();
            self.on_disk = now.map(|s| Known {
                stamp: Some(s),
                text: None,
            });
        }
    }

    /// Record what an earlier editor left of the text in sight, and name what the file lacks.
    pub fn mark_left(&mut self, left: Left) {
        self.spares = left.spares;
        if let Some(name) = left.other {
            let own = self.filename.as_deref().unwrap_or("this file");
            self.status = Some(save::found(own, &name, left.more));
        }
    }

    /// The buffer whose changes are saved nowhere, the one in sight first.
    fn changed(&self) -> Option<usize> {
        if self.modified {
            return Some(self.active);
        }
        (0..self.bufs.len()).find(|&i| i != self.active && self.bufs[i].modified)
    }

    /// Quit, unless a buffer has changes that are saved nowhere: that one comes to the front.
    fn try_quit(&mut self) {
        let Some(i) = self.changed() else {
            self.quit = true;
            return;
        };
        self.switch_to(i);
        let name = self.filename.as_deref().unwrap_or("[No Name]");
        self.status = Some(alloc::format!(
            "unsaved changes in {} (:q! to discard)",
            name
        ));
    }

    /// `:q!`: give up the changes in sight, and no others.
    fn quit_discarding(&mut self) {
        self.modified = false;
        if self.changed().is_some() {
            self.close_buffer(true);
        }
        self.try_quit();
    }

    /// The name and the text of every buffer with changes that are saved
    /// nowhere, for a binary that has to end without the person.
    pub fn unsaved(&self) -> Vec<(Option<String>, String)> {
        let of = |i: usize| match i == self.active {
            true => (self.modified, &self.filename, &self.text),
            false => (
                self.bufs[i].modified,
                &self.bufs[i].filename,
                &self.bufs[i].text,
            ),
        };
        let all = (0..self.bufs.len()).map(of);
        all.filter(|b| b.0)
            .map(|(_, name, text)| (name.clone(), text.content()))
            .collect()
    }

    // -- multiple buffers (T3) --------------------------------------------

    /// Snapshot the live (active) fields into a `DocState`.
    fn save_active(&self) -> DocState {
        DocState {
            id: self.active_id,
            text: self.text.clone(),
            filename: self.filename.clone(),
            readonly: self.readonly,
            modified: self.modified,
            on_disk: self.on_disk,
            spares: self.spares.clone(),
            top: self.top,
            top_sub: self.top_sub,
            left: self.left,
            anchor: self.anchor,
            last_search: self.last_search.clone(),
        }
    }

    /// Load a `DocState` into the live (active) fields.
    fn load_active(&mut self, d: DocState) {
        self.active_id = d.id;
        self.text = d.text;
        self.filename = d.filename;
        self.readonly = d.readonly;
        self.modified = d.modified;
        self.on_disk = d.on_disk;
        self.spares = d.spares;
        self.top = d.top;
        self.top_sub = d.top_sub;
        self.left = d.left;
        self.anchor = d.anchor;
        self.last_search = d.last_search;
        // Multi-cursor + any half-typed prefix are transient; a switch drops them.
        self.carets.clear();
        self.split_buf = None;
        self.pending = None;
        self.count = None;
        // Diagnostics are keyed to the file that WAS showing -- carrying them
        // across a switch would paint another file's errors on these lines.
        // The binary republishes for the new buffer when the server answers.
        self.diags.clear();
        // Same reasoning for the language-server overlays: hover text and a
        // completion list describe a position in the file we just left.
        self.hover = None;
        self.completion.clear();
        self.completion_prefix.clear();
    }

    pub fn buffer_id(&self) -> BufferId {
        self.active_id
    }

    fn new_doc(&mut self, filename: Option<String>, content: &str, readonly: bool) -> DocState {
        let id = BufferId(self.next_buffer_id);
        self.next_buffer_id += 1;
        DocState::new(id, filename, content, readonly)
    }

    /// The number of open buffers.
    pub fn buffer_count(&self) -> usize {
        self.bufs.len()
    }

    /// `[active/count]` when more than one buffer is open (for the status bar).
    pub fn buffer_indicator(&self) -> Option<String> {
        if self.bufs.len() > 1 {
            Some(string_fmt_buffers(self.active + 1, self.bufs.len()))
        } else {
            None
        }
    }

    /// Show the top buffer-tab strip when more than one buffer is open (Helix
    /// `bufferline = "multiple"`).
    pub fn show_tabs(&self) -> bool {
        self.bufs.len() > 1
    }

    /// Each open buffer as `(basename, is_active)` for the tab strip. The active
    /// buffer's name comes from the live field (its parked copy is stale until a
    /// switch-away); the rest from their parked state.
    pub fn buffer_tabs(&self) -> Vec<(String, bool)> {
        self.bufs
            .iter()
            .enumerate()
            .map(|(i, d)| {
                let name = if i == self.active {
                    self.filename.as_deref()
                } else {
                    d.filename.as_deref()
                }
                .unwrap_or("[No Name]");
                let base = name.rsplit('/').next().unwrap_or(name);
                (base.to_string(), i == self.active)
            })
            .collect()
    }

    /// Whether the cursor is drawn as a mode-coloured block (text modes) vs. the
    /// terminal cursor on the command line (Command). The block IS the cursor in
    /// text modes, so the binary hides the real one there.
    pub fn block_cursor(&self) -> bool {
        self.split_buf.is_none() && matches!(self.mode, Mode::Normal | Mode::Insert | Mode::Visual)
    }

    /// Switch the active buffer to index `i` (parking the current one). Resets
    /// to Normal mode for a clean cross-buffer state.
    fn switch_to(&mut self, i: usize) {
        if i == self.active || i >= self.bufs.len() {
            return;
        }
        self.bufs[self.active] = self.save_active();
        let d = self.bufs[i].clone();
        self.load_active(d);
        self.active = i;
        self.mode = Mode::Normal;
        self.status = self.buffer_indicator();
    }

    /// Switch to the next / previous open buffer (cyclic). A single buffer is a
    /// no-op with a hint.
    pub fn next_buffer(&mut self) {
        let n = self.bufs.len();
        if n > 1 {
            self.switch_to((self.active + 1) % n);
        } else {
            self.status = Some("only one buffer".to_string());
        }
    }

    pub fn prev_buffer(&mut self) {
        let n = self.bufs.len();
        if n > 1 {
            self.switch_to((self.active + n - 1) % n);
        } else {
            self.status = Some("only one buffer".to_string());
        }
    }

    /// Open `content` in a buffer (`:e` success). Replaces a lone, pristine,
    /// unnamed buffer in place (vim-like); otherwise adds a new buffer and makes
    /// it active.
    pub fn open_buffer(&mut self, filename: Option<String>, content: &str) {
        let d = self.new_doc(filename, content, false);
        let pristine = self.bufs.len() == 1
            && !self.modified
            && self.filename.is_none()
            && self.text.content().is_empty();
        if pristine {
            self.bufs[0] = d.clone();
        } else {
            self.bufs[self.active] = self.save_active();
            self.bufs.push(d.clone());
            self.active = self.bufs.len() - 1;
        }
        self.load_active(d);
        self.mode = Mode::Normal;
        self.status = self.buffer_indicator().or(Some("opened".to_string()));
        self.land();
    }

    /// The active buffer has the `text` that was read from its file, which was `s` before the
    /// first byte.
    pub fn mark_from_disk(&mut self, text: &str, s: Option<Stamp>) {
        self.on_disk = Some(Known::of(text, s));
    }

    /// Put what the file holds in the place of the buffer's text (`:e!`). `u` brings the text back.
    pub fn reload(&mut self, content: &str, s: Option<Stamp>) {
        self.text.replace_content(content);
        self.carets.clear();
        self.anchor = None;
        self.modified = false;
        self.mark_from_disk(content, s);
        self.status = Some("read again".to_string());
    }

    /// Open the built-in manual in a read-only scratch buffer (`:help`). Always
    /// ADDS a buffer (never replaces a pristine one) so closing it returns to the
    /// user's work; re-focuses an already-open help buffer instead of stacking.
    pub fn open_help(&mut self) {
        if self.filename.as_deref() == Some(HELP_NAME) {
            return; // already viewing help
        }
        if let Some(i) = self
            .bufs
            .iter()
            .position(|d| d.filename.as_deref() == Some(HELP_NAME))
        {
            self.switch_to(i);
            return;
        }
        let d = self.new_doc(Some(HELP_NAME.to_string()), HELP_TEXT, true);
        self.bufs[self.active] = self.save_active();
        self.bufs.push(d.clone());
        self.active = self.bufs.len() - 1;
        self.load_active(d);
        self.mode = Mode::Normal;
        self.status = Some("help -- press q to close".to_string());
    }

    /// Show `content` in a read-only scratch buffer named `name` (e.g.
    /// `*backtrace*`), focusing it. A DAP host uses this for multi-line output
    /// (a call stack) the one-line status cannot hold; the dashboard (8f)
    /// supersedes it with real tiles.
    ///
    /// REFRESHES an existing scratch of the same name in place, so a fresh `:bt`
    /// replaces the stale stack rather than stacking buffers. Otherwise ADDS a
    /// buffer (never overwrites the user's work); `q` / `:bd` returns to it.
    pub fn open_scratch(&mut self, name: &str, content: &str) {
        let fresh = self.new_doc(Some(name.to_string()), content, true);
        if let Some(i) = self
            .bufs
            .iter()
            .position(|d| d.filename.as_deref() == Some(name))
        {
            // Already open: replace its content and focus it. Snapshot the
            // current buffer first UNLESS it is the scratch itself (a `:bt`
            // while already viewing `*backtrace*` refreshes in place).
            if self.active != i {
                self.bufs[self.active] = self.save_active();
                self.active = i;
            }
            self.bufs[i] = fresh.clone();
            self.load_active(fresh);
        } else {
            self.bufs[self.active] = self.save_active();
            self.bufs.push(fresh.clone());
            self.active = self.bufs.len() - 1;
            self.load_active(fresh);
        }
        self.mode = Mode::Normal;
    }

    /// Close the active buffer (`:bd`). Refuses to discard unsaved changes
    /// unless `force`; the last buffer cannot be closed.
    pub fn close_buffer(&mut self, force: bool) {
        if self.bufs.len() <= 1 {
            self.status = Some("only one buffer".to_string());
            return;
        }
        if self.modified && !force {
            self.status = Some("unsaved changes (:bd! to discard)".to_string());
            return;
        }
        self.bufs.remove(self.active);
        if self.active >= self.bufs.len() {
            self.active = self.bufs.len() - 1;
        }
        let d = self.bufs[self.active].clone();
        self.load_active(d);
        self.mode = Mode::Normal;
        self.status = self.buffer_indicator();
    }

    /// Set the transient status message (the binary reports errors here).
    pub fn set_status(&mut self, msg: String) {
        self.status = Some(msg);
    }

    /// Put more words behind the ones that are there.
    pub fn add_status(&mut self, more: &str) {
        self.status.get_or_insert_with(String::new).push_str(more);
    }

    /// Adjust the scroll anchor so the cursor stays within a `height`-row
    /// viewport of text width `tw`. Without wrap this is a logical-row scroll
    /// (`tw` unused); with wrap it scrolls in VISUAL rows so a long wrapped line
    /// never pushes the cursor off screen.
    pub fn scroll_to(&mut self, tw: u16, height: usize) {
        if height == 0 {
            return;
        }
        // Cache the wrap width so wrap-aware vertical movement -- which runs at key
        // time, before the next render -- knows the wrap geometry.
        self.vp_tw = tw;
        if !self.wrap {
            self.top_sub = 0;
            let (row, col) = self.text.cursor();
            if row < self.top {
                self.top = row;
            } else if row >= self.top + height {
                self.top = row + 1 - height;
            }
            // Horizontal scroll, in cells: keep the cursor's letter within [left, left+tw).
            let twc = tw.max(1) as usize;
            let line = self.text.line(row);
            let cell = cells::before(line, col);
            let wide = cells::width_at(line, col);
            if cell < self.left {
                self.left = cell;
            } else if cell + wide > self.left + twc {
                self.left = cell + wide - twc.max(wide);
            }
            return;
        }
        self.left = 0;

        // The line at the top may have fewer rows than it had: it was cut, or the window is
        // wider. Rows that are gone are not drawn, so the cursor must not be counted from one.
        self.top = self.top.min(self.text.line_count() - 1);
        self.top_sub = self.top_sub.min(wrap::row_rows(&self.text, self.top, tw) - 1);

        let cur = wrap::cursor_visual(&self.text, tw);
        let anchor = (self.top, self.top_sub);
        // Cursor visually above the anchor (incl. a stale anchor past a delete)
        // -> top-align to it.
        if cur.0 < anchor.0 || (cur.0 == anchor.0 && cur.1 < anchor.1) {
            self.top = cur.0;
            self.top_sub = cur.1;
            return;
        }
        // In view: no change; else scroll down so the cursor sits on the last visible row.
        if wrap::between(&self.text, anchor, cur, height, tw) < height {
            return;
        }
        let (tr, ts) = wrap::back_n(&self.text, cur, height - 1, tw);
        self.top = tr;
        self.top_sub = ts;
    }

    /// Toggle soft-wrap (the `[Space]` menu entry), re-anchoring cleanly.
    pub fn toggle_wrap(&mut self) {
        self.wrap = !self.wrap;
        self.top_sub = 0;
        self.left = 0;
    }

    /// Move the cursor down `n` rows. In soft-wrap mode these are VISUAL rows, so
    /// a long wrapped line is traversed sub-row by sub-row (the cursor keeps its
    /// column within the row); otherwise logical lines. The wrap walk uses the
    /// cached viewport width `vp_tw`.
    pub fn move_down(&mut self, n: usize) {
        if !(self.wrap && self.vp_tw > 0) {
            for _ in 0..n {
                self.text.move_down();
            }
            return;
        }
        self.walk_rows(n, wrap::down);
    }

    /// Move the cursor up `n` rows (VISUAL rows in soft-wrap mode, else logical lines).
    pub fn move_up(&mut self, n: usize) {
        if !(self.wrap && self.vp_tw > 0) {
            for _ in 0..n {
                self.text.move_up();
            }
            return;
        }
        self.walk_rows(n, wrap::up);
    }

    fn walk_rows(&mut self, n: usize, walk: fn(&TextBuffer, (usize, usize), usize, usize, u16) -> Option<Pos>) {
        let (row, col) = self.text.cursor();
        let (sub, cell) = wrap::place(self.text.line(row), col, self.vp_tw);
        if let Some((row, col)) = walk(&self.text, (row, sub), cell, n, self.vp_tw) {
            self.text.set_cursor(row, col);
        }
    }

    /// Dispatch one key by mode.
    pub fn handle_key(&mut self, key: KeyEvent) {
        self.status = None;
        // Hover is transient: the next key takes it down AND still does its
        // job. Dismissing without consuming the key is what keeps a popup that
        // arrives unbidden (it lands whenever the server answers) from ever
        // costing the user a keystroke.
        self.hover = None;
        if self.split_buf.is_some() {
            self.split_prompt(key);
            return;
        }
        if let Some(p) = self.pending.take() {
            self.resolve_pending(p, key);
            return;
        }
        match &self.mode {
            Mode::Normal => self.normal(key),
            Mode::Insert => self.insert(key),
            Mode::Visual => self.visual(key),
            Mode::Command(_) => self.command(key),
            Mode::Menu | Mode::DebugMenu | Mode::VisualMenu => self.menu(key),
            Mode::BufferPicker { .. } => self.buffer_picker(key),
            Mode::FilePicker { .. } => self.file_picker(key),
            Mode::Completion { .. } => self.completion_key(key),
        }
    }

    // -- per-mode handlers ------------------------------------------------

    fn normal(&mut self, key: KeyEvent) {
        // Debug hot-keys (F5/F10/F11/Shift-F11/Shift-F5): the muscle-memory
        // step/continue/stop keys, active in Normal mode whenever a session is
        // live -- regardless of which pane holds focus, and checked BEFORE the
        // tile redirect so they fire while reading a sidebar tile too. They only
        // relay a command to the DAP host; nothing here edits the buffer.
        if self.debugging() {
            if let Some(req) = debug_hotkey(key) {
                self.dap_request = Some(req);
                return;
            }
        }
        // A focused dashboard tile owns the navigation keys (nothing here edits
        // the buffer). Only reachable while debugging -- with no session the
        // focus is always the editor, so ordinary editing is untouched.
        if self.debugging() && self.dash.focus != DashPane::Editor {
            self.dash_nav(key);
            return;
        }
        // Multi-cursor (after Esc from a multi-insert): `,` collapses to the
        // primary; any other key collapses first (no stuck multi-state), then
        // acts as a single cursor.
        if !self.carets.is_empty() {
            self.collapse_carets();
            if key.code == KeyCode::Char(',') {
                return;
            }
        }
        // Numeric count prefix (3w, 5j, 2d): a digit accumulates; `0` is a digit
        // only mid-count (else it is the move-home motion). The count echoes in
        // the status and is consumed by the next motion / edit.
        if let KeyCode::Char(c) = key.code {
            if c.is_ascii_digit() && (c != '0' || self.count.is_some()) {
                let d = c as usize - '0' as usize;
                let acc = self.count.unwrap_or(0).saturating_mul(10).saturating_add(d);
                let acc = acc.min(COUNT_MAX);
                self.count = Some(acc);
                self.status = Some(itoa(acc));
                return;
            }
        }
        let explicit = self.count.is_some();
        let n = self.count.take().unwrap_or(1);
        let editable = !self.readonly;
        match key.code {
            KeyCode::Char('i') if editable => {
                self.text.checkpoint();
                self.mode = Mode::Insert;
            }
            KeyCode::Char('a') if editable => {
                self.text.checkpoint();
                // Behind the last letter of a line there is nothing to step over: the next is another line's.
                let (row, col) = self.text.cursor();
                if col < self.text.char_len(row) {
                    self.text.move_right();
                }
                self.mode = Mode::Insert;
            }
            KeyCode::Char('o') if editable => {
                self.text.checkpoint();
                self.text.move_end();
                self.text.insert_newline();
                self.mode = Mode::Insert;
                self.modified = true;
            }
            KeyCode::Char('A') if editable => {
                self.text.checkpoint();
                self.text.move_end();
                self.mode = Mode::Insert;
            }
            KeyCode::Char('v') => {
                self.anchor = Some(self.text.cursor());
                self.mode = Mode::Visual;
            }
            KeyCode::Char('%') => {
                // Select the whole buffer (Helix `%`).
                self.anchor = Some((0, 0));
                self.text.move_bottom();
                self.text.move_end();
                self.mode = Mode::Visual;
            }
            KeyCode::Char(':') => self.mode = Mode::Command(":".to_string()),
            KeyCode::Char('/') => self.mode = Mode::Command("/".to_string()),
            KeyCode::Char(' ') => self.mode = Mode::Menu,
            // Cycle dashboard focus while debugging; inert (falls through to the
            // no-op) when there is no session, so normal-mode Tab is unchanged.
            KeyCode::Tab if self.debugging() => self.cycle_focus(),
            KeyCode::Char(c @ ('n' | 'N')) => self.search_again(c == 'N'),
            KeyCode::Char('p') if editable => {
                if !self.register.is_empty() {
                    self.text.checkpoint();
                    for _ in 0..n {
                        self.text.insert_str(&self.register);
                    }
                    self.modified = true;
                }
            }

            // Navigation. A count repeats a motion; on g/G it is a go-to-line.
            KeyCode::Char('h') | KeyCode::Left => self.repeat(n, |t| t.move_left()),
            KeyCode::Char('j') | KeyCode::Down => {
                self.move_down(n);
            }
            KeyCode::Char('k') | KeyCode::Up => {
                self.move_up(n);
            }
            KeyCode::Char('l') | KeyCode::Right => self.repeat(n, |t| t.move_right()),
            KeyCode::Char('0') | KeyCode::Home => self.text.move_home(),
            KeyCode::Char('$') | KeyCode::End => self.text.move_end(),
            KeyCode::Char('g') if explicit => self.goto_line(n),
            KeyCode::Char('G') if explicit => self.goto_line(n),
            // `g` opens Helix goto-mode (8e-2c): `gg` top, `ge` end, `gd`
            // definition. Bare `g` was top before the language server needed
            // somewhere to live; `gg` is the Helix binding and `G` still goes
            // to the bottom, so the motion is never more than one extra key.
            KeyCode::Char('g') => self.pending = Some(Pending::Goto),
            KeyCode::Char('G') => self.text.move_bottom(),
            // Diagnostic navigation (`]d` / `[d`), Helix/vim bracket motions.
            KeyCode::Char(']') => self.pending = Some(Pending::Bracket { forward: true }),
            KeyCode::Char('[') => self.pending = Some(Pending::Bracket { forward: false }),
            // Hover (vim's `K`): describe the symbol under the cursor.
            KeyCode::Char('K') => self.lsp_request = Some(LspRequest::Hover),
            KeyCode::Char('w') => self.repeat(n, |t| t.move_word_forward()),
            KeyCode::Char('W') => self.repeat(n, |t| t.move_long_word_forward()),
            KeyCode::Char('e') => self.repeat(n, |t| t.move_word_end()),
            KeyCode::Char('b') => self.repeat(n, |t| t.move_word_back()),
            KeyCode::Char('f') => self.pending = Some(Pending::FindChar(FindKind::Forward)),
            KeyCode::Char('F') => self.pending = Some(Pending::FindChar(FindKind::Backward)),
            KeyCode::Char('t') => self.pending = Some(Pending::FindChar(FindKind::ForwardTill)),
            KeyCode::Char('T') => self.pending = Some(Pending::FindChar(FindKind::BackwardTill)),
            KeyCode::Char('m') => self.pending = Some(Pending::Match),
            KeyCode::Char(';') => self.repeat_find(false),
            KeyCode::Char(',') => self.repeat_find(true),
            KeyCode::PageUp => self.page(true),
            KeyCode::PageDown => self.page(false),

            // Editing. A count multiplies under ONE checkpoint (one undo reverts
            // the whole 3x / 2d).
            KeyCode::Char('x') if editable => {
                self.text.checkpoint();
                for _ in 0..n {
                    self.text.delete_char();
                }
                self.modified = true;
            }
            KeyCode::Char('d') if editable => {
                self.text.checkpoint();
                for _ in 0..n {
                    self.text.delete_line();
                }
                self.modified = true;
            }
            KeyCode::Char('u') if editable => {
                if self.text.undo() {
                    self.modified = true;
                } else {
                    self.status = Some("already at oldest change".to_string());
                }
            }

            KeyCode::Char('q') | KeyCode::Esc if self.readonly => {
                // A read-only buffer in a multi-buffer session (e.g. :help opened
                // over your work) closes on q/Esc and returns you to it; a lone
                // view (nora -R) has nothing to return to, so it quits.
                if self.bufs.len() > 1 {
                    self.close_buffer(true);
                } else {
                    self.quit = true;
                }
            }
            _ => {}
        }
    }

    fn insert(&mut self, key: KeyEvent) {
        if !self.carets.is_empty() {
            self.multi_insert(key);
            return;
        }
        // Ctrl-N asks for completions (vim's key; the pickers already use
        // Ctrl-N/Ctrl-P to move a list, so the letter is consistent here).
        // Matched before the Char arm so the literal 'n' still types.
        if key.is_ctrl('n') {
            self.lsp_request = Some(LspRequest::Completion);
            return;
        }
        match key.code {
            KeyCode::Esc => self.mode = Mode::Normal,
            KeyCode::Enter => {
                self.text.insert_newline();
                self.modified = true;
            }
            KeyCode::Backspace => {
                self.text.backspace();
                self.modified = true;
            }
            KeyCode::Delete => {
                self.text.delete_char();
                self.modified = true;
            }
            // Helix allows cursor motion in every mode -- arrows (and Home/End/
            // PageUp/Down) navigate without leaving Insert.
            KeyCode::Left => self.text.move_left(),
            KeyCode::Right => self.text.move_right(),
            KeyCode::Up => self.move_up(1),
            KeyCode::Down => self.move_down(1),
            KeyCode::Home => self.text.move_home(),
            KeyCode::End => self.text.move_end(),
            KeyCode::PageUp => self.page(true),
            KeyCode::PageDown => self.page(false),
            KeyCode::Tab => {
                // Soft tab: spaces keep the 1-cell-per-char model intact (a
                // literal tab read from disk still round-trips -- see text.rs).
                self.text.insert_str("    ");
                self.modified = true;
            }
            KeyCode::Char(c) => {
                self.text.insert_char(c);
                self.modified = true;
            }
            _ => {}
        }
    }

    fn visual(&mut self, key: KeyEvent) {
        match key.code {
            KeyCode::Esc => {
                self.anchor = None;
                self.carets.clear();
                self.mode = Mode::Normal;
            }
            KeyCode::Char(' ') => self.mode = Mode::VisualMenu,
            KeyCode::Char('s') => self.split_buf = Some(String::new()),
            KeyCode::Char('c') if !self.readonly => self.change(),
            KeyCode::Char(',') if !self.carets.is_empty() => self.collapse_carets(),
            KeyCode::Char('y') => {
                if let Some((lo, hi)) = self.selection() {
                    self.register = self.text.range_text(lo, hi);
                }
                self.anchor = None;
                self.mode = Mode::Normal;
                self.status = Some("yanked".to_string());
            }
            KeyCode::Char('d') | KeyCode::Char('x') if !self.readonly => self.delete(),

            // Navigation extends the selection (the anchor stays put).
            KeyCode::Char('h') | KeyCode::Left => self.text.move_left(),
            KeyCode::Char('j') | KeyCode::Down => self.move_down(1),
            KeyCode::Char('k') | KeyCode::Up => self.move_up(1),
            KeyCode::Char('l') | KeyCode::Right => self.text.move_right(),
            KeyCode::Char('0') | KeyCode::Home => self.text.move_home(),
            KeyCode::Char('$') | KeyCode::End => self.text.move_end(),
            // Same goto prefix as Normal, so `gg`/`ge` mean one thing
            // everywhere; here the motion extends the selection.
            KeyCode::Char('g') => self.pending = Some(Pending::Goto),
            KeyCode::Char('G') => self.text.move_bottom(),
            KeyCode::Char('w') => self.text.move_word_forward(),
            KeyCode::Char('W') => self.text.move_long_word_forward(),
            KeyCode::Char('e') => self.text.move_word_end(),
            KeyCode::Char('b') => self.text.move_word_back(),
            KeyCode::Char(c @ ('n' | 'N')) => self.search_again(c == 'N'),
            KeyCode::PageUp => self.page(true),
            KeyCode::PageDown => self.page(false),
            _ => {}
        }
    }

    /// The `s` (select-within) pattern prompt: collect the literal pattern;
    /// Enter splits the buffer's matches into carets, Esc cancels.
    fn split_prompt(&mut self, key: KeyEvent) {
        let mut buf = match self.split_buf.take() {
            Some(b) => b,
            None => return,
        };
        match key.code {
            KeyCode::Esc => {}
            KeyCode::Enter => self.run_split(&buf),
            KeyCode::Backspace => {
                buf.pop();
                self.split_buf = Some(buf);
            }
            KeyCode::Char(c) => {
                buf.push(c);
                self.split_buf = Some(buf);
            }
            _ => self.split_buf = Some(buf),
        }
    }

    /// Split every literal match of `pat` into its own selection (Helix `s`).
    fn run_split(&mut self, pat: &str) {
        if pat.is_empty() {
            self.status = Some("empty pattern".to_string());
            return;
        }
        let matches = self.text.find_letters(pat);
        if matches.is_empty() {
            self.status = Some("no matches".to_string());
            return;
        }
        self.carets = matches
            .iter()
            .map(|&(anchor, head)| Sel { anchor, head })
            .collect();
        // The primary caret drives scrolling + the block cursor.
        let head = self.carets[0].head;
        self.text.set_cursor(head.0, head.1);
        self.anchor = None;
        self.mode = Mode::Visual;
        self.status = Some(alloc::format!("{} cursors", self.carets.len()));
    }

    /// Collapse multi-cursor to the primary selection's caret (Helix `,`).
    fn collapse_carets(&mut self) {
        if let Some(primary) = self.carets.first().copied() {
            self.text.set_cursor(primary.head.0, primary.head.1);
        }
        self.carets.clear();
        self.split_buf = None;
        self.anchor = None;
        self.mode = Mode::Normal;
        self.status = Some("single cursor".to_string());
    }

    /// The multi-cursor selections (empty in single-cursor mode); the renderer
    /// paints each head as a caret.
    pub fn carets(&self) -> &[Sel] {
        &self.carets
    }

    #[cfg(test)]
    pub fn set_carets(&mut self, heads: &[Pos]) {
        self.carets = heads.iter().map(|&head| Sel { anchor: head, head }).collect();
    }

    /// Every selection range to paint, in the text's order: the carets' ranges in multi-cursor mode,
    /// else the single visual selection (or none).
    pub fn selection_ranges(&self) -> Vec<(Pos, Pos)> {
        if !self.carets.is_empty() {
            self.carets.iter().map(|s| s.range()).collect()
        } else if let Some(s) = self.selection() {
            alloc::vec![s]
        } else {
            Vec::new()
        }
    }

    /// The in-progress `s` pattern (for the `select:` prompt line), if any.
    pub fn split_buf(&self) -> Option<&str> {
        self.split_buf.as_deref()
    }

    /// Change (Helix `c`): delete every selection and drop into Insert. Multi
    /// (carets non-empty) changes at every caret; otherwise the single visual
    /// selection. The deletes run ascending with the later carets shifted back,
    /// so positions stay valid (match spans are single-line).
    fn change(&mut self) {
        if self.readonly {
            return;
        }
        if self.carets.is_empty() {
            if let Some((lo, hi)) = self.selection() {
                self.text.checkpoint();
                self.text.delete_range(lo, hi);
                self.anchor = None;
                self.mode = Mode::Insert;
                self.modified = true;
            }
            return;
        }
        self.delete_all_carets();
        self.mode = Mode::Insert;
    }

    /// Delete every caret's selection range, collapsing each caret to its start
    /// (ascending, shifting the later carets back). Shared by `c` (change ->
    /// Insert) and `d` (delete -> stay in Normal). Match spans are single-line.
    fn delete_all_carets(&mut self) {
        self.text.checkpoint();
        let n = self.carets.len();
        for i in 0..n {
            let (lo, hi) = self.carets[i].range();
            let (lo, hi) = self.text.whole(lo, hi);
            self.text.delete_range(lo, hi);
            self.carets[i].anchor = lo;
            self.carets[i].head = lo;
            for j in (i + 1)..n {
                // Shift anchor + head independently -- collapsing both to the
                // head would destroy a multi-char selection's range.
                self.carets[j].head = shift_after_delete(self.carets[j].head, lo, hi);
                self.carets[j].anchor = shift_after_delete(self.carets[j].anchor, lo, hi);
            }
        }
        let h = self.carets[0].head;
        self.text.set_cursor(h.0, h.1);
        self.anchor = None;
        self.modified = true;
    }

    /// Delete (Helix `d`): remove every selection. Multi (carets) deletes at
    /// every caret and stays in multi-Normal (carets collapse to the deletion
    /// points, ready for `,`); a single visual selection cuts (yank + delete).
    fn delete(&mut self) {
        if self.readonly {
            return;
        }
        if self.carets.is_empty() {
            if let Some((lo, hi)) = self.selection() {
                self.register = self.text.range_text(lo, hi);
                self.text.checkpoint();
                self.text.delete_range(lo, hi);
                self.modified = true;
            }
            self.anchor = None;
            self.mode = Mode::Normal;
            return;
        }
        let count = self.carets.len();
        self.delete_all_carets();
        self.mode = Mode::Normal;
        self.status = Some(alloc::format!("deleted {} selections", count));
    }

    /// Apply one edit at every caret, from the first to the last. The text behind an edit is what
    /// it was, so one place says where all of it has gone: what stood at `was` stands at `is`.
    /// (No mark follows a caret: `c` takes whole letters, and the end of each round sees to it.)
    fn multi_apply(&mut self, edit: MultiEdit) {
        let (mut was, mut is) = ((0, 0), (0, 0));
        for s in self.carets.iter_mut() {
            let (row, col) = if s.head.0 == was.0 {
                (is.0, is.1 + s.head.1 - was.1)
            } else {
                (s.head.0 + is.0 - was.0, s.head.1)
            };
            self.text.set_cursor(row, col);
            match edit {
                MultiEdit::Char(c) => self.text.insert_char(c),
                MultiEdit::Newline => self.text.insert_newline(),
                MultiEdit::Backspace => self.text.backspace(),
            }
            (was, is) = (s.head, self.text.cursor());
            *s = Sel { anchor: is, head: is };
        }
        // An edit may have taken what stood before the caret above it, or have put a mark on it.
        let mut next = is;
        for s in self.carets.iter_mut().rev() {
            let mut head = s.head.min(next);
            if textnav::group_start(&self.text, head) != head {
                head.1 = textnav::group_end(&self.text, head).1 + 1;
            }
            (*s, next) = (Sel { anchor: head, head }, head);
        }
        // The primary caret drives scrolling + the block cursor.
        let h = self.carets[0].head;
        self.text.set_cursor(h.0, h.1);
        self.modified = true;
    }

    /// Insert-mode keys with carets active: edit at every caret. Esc commits
    /// (carets preserved -> multi-Normal); in-insert movement is a v1.x add.
    fn multi_insert(&mut self, key: KeyEvent) {
        match key.code {
            KeyCode::Esc => self.mode = Mode::Normal,
            KeyCode::Enter => self.multi_apply(MultiEdit::Newline),
            KeyCode::Backspace => self.multi_apply(MultiEdit::Backspace),
            KeyCode::Tab => {
                for _ in 0..4 {
                    self.multi_apply(MultiEdit::Char(' '));
                }
            }
            KeyCode::Char(c) => self.multi_apply(MultiEdit::Char(c)),
            _ => {}
        }
    }

    /// Resolve a one-key prefix with its follow key.
    fn resolve_pending(&mut self, p: Pending, key: KeyEvent) {
        match p {
            Pending::FindChar(kind) => {
                if let KeyCode::Char(c) = key.code {
                    self.last_find = Some((kind, c));
                    self.find_char(kind, c);
                }
            }
            // `m` opens match-mode: `m` matches the bracket, `i`/`a` begin a text
            // object (then the object char selects it).
            Pending::Match => match key.code {
                KeyCode::Char('m') => self.match_bracket(),
                KeyCode::Char('i') => self.pending = Some(Pending::TextObject { around: false }),
                KeyCode::Char('a') => self.pending = Some(Pending::TextObject { around: true }),
                _ => {}
            },
            Pending::TextObject { around } => {
                if let KeyCode::Char(c) = key.code {
                    self.select_text_object(around, c);
                }
            }
            // Helix goto-mode. An unknown second key cancels silently -- a
            // prefix that swallowed the key and did something else would be
            // worse than one that does nothing.
            Pending::Goto => match key.code {
                KeyCode::Char('g') => self.text.move_top(),
                KeyCode::Char('e') => self.text.move_bottom(),
                KeyCode::Char('d') => self.lsp_request = Some(LspRequest::Definition),
                _ => {}
            },
            // Only `d` (diagnostics) at 8e-2c; `]f`/`]c` and friends are the
            // obvious later additions, which is why this stays a prefix.
            Pending::Bracket { forward } => {
                if key.code == KeyCode::Char('d') {
                    self.goto_diagnostic(forward);
                }
            }
        }
    }

    /// Move to the next/previous diagnostic, wrapping, and echo its message.
    ///
    /// Pure editor state -- no server round-trip. The published set is already
    /// here, so this answers instantly even while gopls is busy or gone.
    fn goto_diagnostic(&mut self, forward: bool) {
        let (row, _) = self.text.cursor();
        let found = if forward {
            self.diags.next_after(row)
        } else {
            self.diags.prev_before(row)
        };
        let (line, col, msg) = match found {
            Some(d) => (d.line, d.col, d.message.clone()),
            None => {
                self.status = Some("no diagnostics".to_string());
                return;
            }
        };
        // `set_cursor` clamps both coordinates, so a diagnostic the server
        // published against a version we have since edited past lands
        // harmlessly at the nearest valid position rather than out of bounds.
        self.text.set_cursor(line, col);
        self.status = Some(msg);
    }

    /// Repeat the last find-char motion (`;` same direction, `,` reversed).
    fn repeat_find(&mut self, reverse: bool) {
        if let Some((k, c)) = self.last_find {
            let kind = if reverse { k.reversed() } else { k };
            self.find_char(kind, c);
        }
    }

    /// Move the cursor to a `<char>` on the current line per the find kind. A
    /// `t` repeat may not advance past an immediately-adjacent target at v1
    /// (vim's `;`-after-`t` skip is a v1.x refinement).
    fn find_char(&mut self, kind: FindKind, ch: char) {
        let (row, col) = self.text.cursor();
        let line: Vec<char> = self.text.line(row).chars().collect();
        let n = line.len();
        let forward = matches!(kind, FindKind::Forward | FindKind::ForwardTill);
        let till = matches!(kind, FindKind::ForwardTill | FindKind::BackwardTill);
        let found = if forward {
            (col + 1..n).find(|&i| line[i] == ch)
        } else {
            (0..col).rev().find(|&i| line[i] == ch)
        };
        if let Some(i) = found {
            let dest = if till {
                if forward {
                    i - 1
                } else {
                    textnav::group_end(&self.text, (row, i)).1 + 1
                }
            } else {
                i
            };
            self.text.set_cursor(row, dest);
        }
    }

    /// Jump to the bracket matching the one under the cursor (Helix `mm`),
    /// nesting-aware and across lines.
    fn match_bracket(&mut self) {
        let (row, col) = self.text.cursor();
        let here = match self.text.char_at(row, col) {
            Some(c) => c,
            None => return,
        };
        let dest = match here {
            '(' => self.scan_forward_match('(', ')', (row, col)),
            ')' => self.scan_backward_match('(', ')', (row, col)),
            '[' => self.scan_forward_match('[', ']', (row, col)),
            ']' => self.scan_backward_match('[', ']', (row, col)),
            '{' => self.scan_forward_match('{', '}', (row, col)),
            '}' => self.scan_backward_match('{', '}', (row, col)),
            _ => None,
        };
        if let Some(p) = dest {
            self.text.set_cursor(p.0, p.1);
        }
    }

    /// From an OPEN bracket at `from`, the matching close (nesting-aware, across
    /// lines), or `None` if unbalanced.
    fn scan_forward_match(&self, open: char, close: char, from: Pos) -> Option<Pos> {
        let mut depth = 0i32;
        for r in from.0..self.text.line_count() {
            let line: Vec<char> = self.text.line(r).chars().collect();
            let start = if r == from.0 { from.1 } else { 0 };
            for (i, &c) in line.iter().enumerate().skip(start) {
                if c == open {
                    depth += 1;
                } else if c == close {
                    depth -= 1;
                    if depth == 0 {
                        return Some((r, i));
                    }
                }
            }
        }
        None
    }

    /// From a CLOSE bracket at `from`, the matching open.
    fn scan_backward_match(&self, open: char, close: char, from: Pos) -> Option<Pos> {
        let mut depth = 0i32;
        for r in (0..=from.0).rev() {
            let line: Vec<char> = self.text.line(r).chars().collect();
            let upto = if r == from.0 { from.1 + 1 } else { line.len() };
            for i in (0..upto).rev() {
                if line[i] == close {
                    depth += 1;
                } else if line[i] == open {
                    depth -= 1;
                    if depth == 0 {
                        return Some((r, i));
                    }
                }
            }
        }
        None
    }

    /// The nearest UNMATCHED open before `from` -- the enclosing pair's open when
    /// the cursor sits strictly inside it. Walks char by char across lines.
    fn scan_back_enclosing_open(&self, open: char, close: char, from: Pos) -> Option<Pos> {
        let mut depth = 0i32;
        let mut p = self.text.pos_before(from)?;
        loop {
            if let Some(c) = self.text.char_at(p.0, p.1) {
                if c == close {
                    depth += 1;
                } else if c == open {
                    if depth == 0 {
                        return Some(p);
                    }
                    depth -= 1;
                }
            }
            p = self.text.pos_before(p)?;
        }
    }

    /// The bracket pair enclosing (or under) the cursor: on the open -> its
    /// close; on the close -> its open; otherwise the nearest enclosing pair.
    fn find_enclosing_pair(&self, open: char, close: char) -> Option<(Pos, Pos)> {
        let cur = self.text.cursor();
        match self.text.char_at(cur.0, cur.1) {
            Some(c) if c == open => Some((cur, self.scan_forward_match(open, close, cur)?)),
            Some(c) if c == close => Some((self.scan_backward_match(open, close, cur)?, cur)),
            _ => {
                let op = self.scan_back_enclosing_open(open, close, cur)?;
                Some((op, self.scan_forward_match(open, close, op)?))
            }
        }
    }

    /// Select a text object (`mi<o>` / `ma<o>`): the range of object `obj`,
    /// `around` including its delimiters. Found -> enter Visual over it.
    fn select_text_object(&mut self, around: bool, obj: char) {
        let range = match obj {
            '(' | ')' | 'b' => self.pair_object('(', ')', around),
            '[' | ']' => self.pair_object('[', ']', around),
            '{' | '}' | 'B' => self.pair_object('{', '}', around),
            '"' => self.quote_object('"', around),
            '\'' => self.quote_object('\'', around),
            'w' => self.word_object(around),
            _ => None,
        };
        if let Some((lo, hi)) = range {
            self.anchor = Some(lo);
            self.text.set_cursor(hi.0, hi.1);
            self.mode = Mode::Visual;
        }
    }

    /// A bracket-pair object. `around` selects the brackets too; inside selects
    /// between them (`None` for an empty pair, nothing to act on).
    fn pair_object(&self, open: char, close: char, around: bool) -> Option<(Pos, Pos)> {
        let (op, cp) = self.find_enclosing_pair(open, close)?;
        if around {
            return Some((op, cp));
        }
        let lo = self.text.pos_after(op)?;
        let hi = self.text.pos_before(cp)?;
        if (lo.0, lo.1) <= (hi.0, hi.1) {
            Some((lo, hi))
        } else {
            None
        }
    }

    /// A quote object on the cursor's line (quotes do not nest). Picks the pair
    /// ending at or after the cursor (inside it, or the next string on the line).
    fn quote_object(&self, q: char, around: bool) -> Option<(Pos, Pos)> {
        let (row, col) = self.text.cursor();
        let line: Vec<char> = self.text.line(row).chars().collect();
        let quotes: Vec<usize> = line
            .iter()
            .enumerate()
            .filter(|(_, &c)| c == q)
            .map(|(i, _)| i)
            .collect();
        let mut i = 0;
        while i + 1 < quotes.len() {
            let (a, b) = (quotes[i], quotes[i + 1]);
            if col <= b {
                return if around {
                    Some(((row, a), (row, b)))
                } else if b > a + 1 {
                    Some(((row, a + 1), (row, b - 1)))
                } else {
                    None // empty "" -> nothing inside
                };
            }
            i += 2;
        }
        None
    }

    /// A word object: inside (`iw`) is the same-class run; around (`aw`) adds the
    /// trailing whitespace, or the leading whitespace when there is no trailing.
    fn word_object(&self, around: bool) -> Option<(Pos, Pos)> {
        let cur = self.text.cursor();
        let (mut lo, mut hi) = self.text.word_span_at(cur)?;
        if around {
            let len = self.text.char_len(cur.0);
            let mut end = hi.1;
            while end + 1 < len && self.text.char_at(cur.0, end + 1).is_some_and(char_ws) {
                end += 1;
            }
            if end > hi.1 {
                hi = (hi.0, end);
            } else {
                let mut start = lo.1;
                while start > 0 && self.text.char_at(cur.0, start - 1).is_some_and(char_ws) {
                    start -= 1;
                }
                lo = (lo.0, start);
            }
        }
        Some((lo, hi))
    }

    fn command(&mut self, key: KeyEvent) {
        let buf = match &self.mode {
            Mode::Command(b) => b.clone(),
            _ => return,
        };
        match key.code {
            KeyCode::Esc => self.mode = Mode::Normal,
            KeyCode::Backspace => {
                let mut b = buf;
                b.pop();
                // Erasing the leading ':' / '/' exits command mode.
                if b.is_empty() {
                    self.mode = Mode::Normal;
                } else {
                    self.mode = Mode::Command(b);
                }
            }
            KeyCode::Enter => self.run_command(&buf),
            KeyCode::Char(c) => {
                let mut b = buf;
                b.push(c);
                self.mode = Mode::Command(b);
            }
            _ => {}
        }
    }

    fn menu(&mut self, key: KeyEvent) {
        let back = if matches!(self.mode, Mode::VisualMenu) {
            Mode::Visual
        } else {
            Mode::Normal
        };
        match key.code {
            KeyCode::Esc | KeyCode::Char(' ') => self.mode = back,
            KeyCode::Char(c) => {
                // Which-key: a bound key runs its action; any other key dismisses
                // the menu (Helix-style -- no arrow navigation, no selection).
                // The table is the root `MENU` or the `[Space]d` submenu.
                let action = self.menu_table().iter().find(|m| m.key == c).map(|m| m.action);
                self.mode = back;
                if let Some(a) = action {
                    self.run_menu(a);
                }
            }
            _ => {}
        }
    }

    /// The completion popup's keys. Every exit returns to Insert -- the user
    /// asked for a completion mid-word and expects to keep typing either way.
    fn completion_key(&mut self, key: KeyEvent) {
        let sel = match self.mode {
            Mode::Completion { sel } => sel,
            _ => return,
        };
        let len = self.completion.len();
        // The mode and the list must agree. `show_completion` refuses an empty
        // list, so they always do today -- but the wrap arithmetic below is a
        // `% len`, and a future path that clears the candidates without
        // leaving the mode (a buffer switch, say) would turn a keypress into a
        // divide-by-zero. Fail closed into Insert instead of trusting that no
        // such path is ever added.
        if len == 0 {
            self.close_completion();
            return;
        }
        // Ctrl-N/Ctrl-P move the list, matching the file picker (and vim's
        // completion), checked before the printable arm so they never type.
        if key.is_ctrl('n') {
            self.mode = Mode::Completion { sel: (sel + 1) % len };
            return;
        }
        if key.is_ctrl('p') {
            self.mode = Mode::Completion {
                sel: if sel == 0 { len - 1 } else { sel - 1 },
            };
            return;
        }
        match key.code {
            KeyCode::Esc => self.close_completion(),
            KeyCode::Down => self.mode = Mode::Completion { sel: (sel + 1) % len },
            KeyCode::Up => {
                self.mode = Mode::Completion {
                    sel: if sel == 0 { len - 1 } else { sel - 1 },
                }
            }
            KeyCode::Enter | KeyCode::Tab => self.accept_completion(sel),
            // Any other key closes the popup and is handled as normal typing.
            // The list was computed for the position the cursor had when it was
            // requested; once the text moves, the candidates are stale, and
            // filtering a stale list would show matches the server never
            // offered for what is now under the cursor. Re-requesting as you
            // type is the v1.x refinement (NORA-IDE-UX section 4).
            _ => {
                self.close_completion();
                self.insert(key);
            }
        }
    }

    /// Dismiss the popup, back to Insert, candidates dropped.
    fn close_completion(&mut self) {
        self.completion.clear();
        self.completion_prefix.clear();
        self.mode = Mode::Insert;
    }

    /// Replace the typed prefix with candidate `sel` and resume typing.
    fn accept_completion(&mut self, sel: usize) {
        let insert = match self.completion.get(sel) {
            Some(c) => c.insert.clone(),
            None => {
                self.close_completion();
                return;
            }
        };
        let prefix_len = self.completion_prefix.chars().count();
        self.close_completion();
        if self.readonly {
            self.status = Some("read-only".to_string());
            return;
        }
        // One checkpoint so a single undo reverts the whole completion --
        // prefix removal and insertion together, never half of it.
        self.text.checkpoint();
        self.text.take_back(prefix_len);
        self.text.insert_str(&insert);
        self.modified = true;
    }

    fn run_menu(&mut self, action: MenuAction) {
        match action {
            MenuAction::FilePicker => {
                // Ask the binary to list the cwd; it calls open_file_picker back.
                self.request = Some(Request::ListDir(".".to_string()));
            }
            MenuAction::BufferPicker => {
                self.mode = Mode::BufferPicker { sel: self.active };
            }
            MenuAction::ClipboardCopy => self.clipboard_copy(),
            MenuAction::ClipboardPaste => self.clipboard_paste(),
            MenuAction::NextBuffer => self.next_buffer(),
            MenuAction::PrevBuffer => self.prev_buffer(),
            MenuAction::CloseBuffer => self.close_buffer(false),
            MenuAction::ToggleWrap => {
                self.toggle_wrap();
                self.status = Some(if self.wrap {
                    "soft-wrap: on".to_string()
                } else {
                    "soft-wrap: off".to_string()
                });
            }
            MenuAction::Save => {
                if self.readonly {
                    self.status = Some("read-only".to_string());
                } else {
                    self.request = Some(Request::Save {
                        to: None,
                        over: false,
                    });
                }
            }
            MenuAction::Quit => self.try_quit(),
            MenuAction::DebugSubmenu => {
                // The panel toggles only make sense with a live dashboard.
                if self.debugging() {
                    self.mode = Mode::DebugMenu;
                } else {
                    self.status = Some("no debug session".to_string());
                }
            }
            MenuAction::ToggleSidebar => {
                self.dash.show_sidebar = !self.dash.show_sidebar;
                // Hiding the sidebar while one of its tiles is focused would
                // strand the focus on an invisible pane -- pull it to the editor.
                if !self.dash.show_sidebar
                    && matches!(
                        self.dash.focus,
                        DashPane::Variables | DashPane::CallStack | DashPane::Goroutines
                    )
                {
                    self.dash.focus = DashPane::Editor;
                }
                self.status = Some(on_off("sidebar", self.dash.show_sidebar));
            }
            MenuAction::ToggleConsole => {
                self.dash.show_console = !self.dash.show_console;
                if !self.dash.show_console && self.dash.focus == DashPane::Console {
                    self.dash.focus = DashPane::Editor;
                }
                self.status = Some(on_off("console", self.dash.show_console));
            }
            MenuAction::ToggleZoom => {
                self.dash.zoom = !self.dash.zoom;
                self.status = Some(on_off("zoom", self.dash.zoom));
            }
            MenuAction::Evaluate => {
                // The which-key shortcut to `:print <expr>`: open the command
                // line prefilled so the user types only the expression.
                self.mode = Mode::Command(":print ".to_string());
            }
        }
    }

    fn buffer_picker(&mut self, key: KeyEvent) {
        let (sel, n) = match self.mode {
            Mode::BufferPicker { sel } => (sel, self.bufs.len()),
            _ => return,
        };
        match key.code {
            KeyCode::Esc => self.mode = Mode::Normal,
            KeyCode::Up | KeyCode::Char('k') => {
                self.mode = Mode::BufferPicker {
                    sel: (sel + n - 1) % n,
                }
            }
            KeyCode::Down | KeyCode::Char('j') => {
                self.mode = Mode::BufferPicker {
                    sel: (sel + 1) % n,
                }
            }
            KeyCode::Enter => {
                self.mode = Mode::Normal;
                self.switch_to(sel);
            }
            _ => {}
        }
    }

    fn file_picker(&mut self, key: KeyEvent) {
        let (mut query, mut sel) = match &self.mode {
            Mode::FilePicker { query, sel } => (query.clone(), *sel),
            _ => return,
        };
        // The list reflects the CURRENT (pre-key) query; an arrow / Enter acts on
        // what is displayed. A char / Backspace re-filters and resets the cursor.
        let count = self.file_picker_filtered().len();
        match key.code {
            KeyCode::Esc => {
                self.mode = Mode::Normal;
                return;
            }
            KeyCode::Enter => {
                if let Some(name) = self.file_picker_filtered().into_iter().nth(sel) {
                    self.visit(name);
                }
                self.mode = Mode::Normal;
                return;
            }
            KeyCode::Up => sel = sel.saturating_sub(1),
            KeyCode::Down => {
                if sel + 1 < count {
                    sel += 1;
                }
            }
            KeyCode::Char('p') if key.mods.contains(Mods::CTRL) => sel = sel.saturating_sub(1),
            KeyCode::Char('n') if key.mods.contains(Mods::CTRL) => {
                if sel + 1 < count {
                    sel += 1;
                }
            }
            KeyCode::Backspace => {
                query.pop();
                sel = 0;
            }
            KeyCode::Char(c) => {
                query.push(c);
                sel = 0;
            }
            _ => {}
        }
        self.mode = Mode::FilePicker { query, sel };
    }

    // -- command + search execution ---------------------------------------

    fn run_command(&mut self, buf: &str) {
        self.mode = Mode::Normal;
        if let Some(pat) = buf.strip_prefix('/') {
            let pat = pat.to_string();
            self.last_search = pat;
            self.search_again(false);
            return;
        }
        let cmd = buf.trim_start_matches(':').trim();
        // Split a leading verb from an optional argument (":w name", ":e f").
        let (verb, arg) = match cmd.split_once(char::is_whitespace) {
            Some((v, a)) => (v, a.trim()),
            None => (cmd, ""),
        };
        match verb {
            "w" | "w!" if self.readonly => self.status = Some("read-only".to_string()),
            "w!" => {
                self.request = Some(Request::Save {
                    to: opt(arg),
                    over: true,
                })
            }
            "w" => {
                self.request = Some(Request::Save {
                    to: opt(arg),
                    over: false,
                })
            }
            "wq" | "wq!" if self.readonly => self.status = Some("read-only".to_string()),
            "wq" | "wq!" => {
                self.request = Some(Request::Save {
                    to: opt(arg),
                    over: verb == "wq!",
                });
                self.leaving = true;
            }
            "q" | "qa" => self.try_quit(),
            "q!" => self.quit_discarding(),
            "qa!" => self.quit = true,
            "e" if arg.is_empty() => self.status = Some(":e needs a filename".to_string()),
            "e" if self.modified => {
                self.status = Some("unsaved changes (:w first, or :e!)".to_string());
            }
            "e!" if arg.is_empty() => match self.filename.clone() {
                Some(own) => self.request = Some(Request::Reload(own)),
                None => self.status = Some(":e! needs a filename".to_string()),
            },
            "e" | "e!" if self.filename.as_deref() == Some(arg) => {
                self.request = Some(Request::Reload(arg.to_string()));
            }
            "e" | "e!" => self.visit(arg.to_string()),
            "bn" => self.next_buffer(),
            "bp" => self.prev_buffer(),
            "bd" => self.close_buffer(false),
            "bd!" => self.close_buffer(true),
            "help" => self.open_help(),
            // -- debugger (8e-3e): the verbs relay to the binary's DAP host --
            "debug" if arg.is_empty() => {
                self.status = Some(":debug needs a program (e.g. :debug /goroot/bin/prog)".to_string())
            }
            "debug" => self.dap_request = Some(DapRequest::Launch(arg.to_string())),
            "break" | "br" if arg.is_empty() => {
                self.status = Some(":break needs a function or file:line".to_string())
            }
            "break" | "br" => self.dap_request = Some(DapRequest::Break(arg.to_string())),
            "cont" | "c" => self.dap_request = Some(DapRequest::Continue),
            "next" | "n" => self.dap_request = Some(DapRequest::Next),
            "step" | "s" => self.dap_request = Some(DapRequest::Step),
            "stepout" | "so" => self.dap_request = Some(DapRequest::StepOut),
            "bt" | "stack" => self.dap_request = Some(DapRequest::Backtrace),
            "print" | "p" if arg.is_empty() => {
                self.status = Some(":print needs an expression".to_string())
            }
            "print" | "p" => self.dap_request = Some(DapRequest::Print(arg.to_string())),
            "kill" | "stop" => self.dap_request = Some(DapRequest::Kill),
            _ => self.status = Some(string_fmt_unknown(cmd)),
        }
    }

    /// To the next match of the last search text, or the one before.
    fn search_again(&mut self, back: bool) {
        if self.last_search.is_empty() {
            return;
        }
        match self.text.find(&self.last_search, back) {
            Some(((r, c), wrapped)) => {
                self.text.set_cursor(r, c);
                if wrapped {
                    self.status = Some("search wrapped".to_string());
                }
            }
            None => self.status = Some(string_fmt_not_found(&self.last_search)),
        }
    }

    fn page(&mut self, up: bool) {
        if up {
            self.move_up(PAGE);
        } else {
            self.move_down(PAGE);
        }
    }

    /// Run a `TextBuffer` motion `n` times -- the count-prefix repeater for the
    /// buffer-level motions (wrap-aware j/k loop on `self` directly instead).
    fn repeat(&mut self, n: usize, f: impl Fn(&mut TextBuffer)) {
        for _ in 0..n {
            f(&mut self.text);
        }
    }

    /// Jump to 1-based line `n` (clamped), column 0 -- the `{count}G` / `{count}g`
    /// go-to-line form.
    fn goto_line(&mut self, n: usize) {
        self.text.set_cursor(n.saturating_sub(1), 0);
    }
}

/// Lines moved per PageUp/PageDown (a fixed step; viewport-relative paging is a
/// nicety deferred -- the editor does not know the viewport height).
const PAGE: usize = 20;

/// Upper bound on a typed count prefix -- a guard against an absurd `9999999w`
/// spinning the motion loop (motions clamp at the buffer edge, but the loop
/// still runs; this caps it).
const COUNT_MAX: usize = 100_000;

/// One `[Space]` which-key menu entry: a single key + a description (rendered
/// like a `:` command line), invoked by pressing the key.
#[derive(Clone, Copy)]
struct MenuItem {
    key: char,
    label: &'static str,
    action: MenuAction,
}

#[derive(Clone, Copy)]
enum MenuAction {
    ClipboardCopy,
    ClipboardPaste,
    FilePicker,
    BufferPicker,
    NextBuffer,
    PrevBuffer,
    CloseBuffer,
    ToggleWrap,
    Save,
    Quit,
    /// Open the `[Space]d` debug submenu (a no-op report without a session).
    DebugSubmenu,
    /// The debug submenu's panel toggles + evaluate shortcut.
    ToggleSidebar,
    ToggleConsole,
    ToggleZoom,
    Evaluate,
}

/// The `[Space]` menu over a selection: the shared clipboard, and nothing that would
/// take the selection away.
const VISUAL_MENU: &[MenuItem] = &[
    MenuItem {
        key: 'y',
        label: "copy selection to clipboard",
        action: MenuAction::ClipboardCopy,
    },
    MenuItem {
        key: 'p',
        label: "paste clipboard",
        action: MenuAction::ClipboardPaste,
    },
];

/// The fixed `[Space]` menu (Helix bindings where they map; nora-specific where
/// they don't). A richer / user-extensible set accretes later.
const MENU: &[MenuItem] = &[
    MenuItem {
        key: 'y',
        label: "copy selections to clipboard",
        action: MenuAction::ClipboardCopy,
    },
    MenuItem {
        key: 'p',
        label: "paste clipboard",
        action: MenuAction::ClipboardPaste,
    },
    MenuItem {
        key: 'f',
        label: "open file picker",
        action: MenuAction::FilePicker,
    },
    MenuItem {
        key: 'b',
        label: "open buffer picker",
        action: MenuAction::BufferPicker,
    },
    MenuItem {
        key: 'n',
        label: "next buffer",
        action: MenuAction::NextBuffer,
    },
    MenuItem {
        key: 'N',
        label: "previous buffer",
        action: MenuAction::PrevBuffer,
    },
    MenuItem {
        key: 'c',
        label: "close buffer",
        action: MenuAction::CloseBuffer,
    },
    MenuItem {
        key: 'w',
        label: "toggle soft-wrap",
        action: MenuAction::ToggleWrap,
    },
    MenuItem {
        key: 'd',
        label: "debug submenu",
        action: MenuAction::DebugSubmenu,
    },
    MenuItem {
        key: 's',
        label: "save file",
        action: MenuAction::Save,
    },
    MenuItem {
        key: 'q',
        label: "quit",
        action: MenuAction::Quit,
    },
];

/// The `[Space]d` debug submenu (reachable only while a session is live). The
/// panel toggles + the evaluate shortcut; breakpoints / watches / goroutine
/// switch / the resource inspector arrive with their mechanisms (8f-3 / 8g).
const DEBUG_MENU: &[MenuItem] = &[
    MenuItem {
        key: 'v',
        label: "toggle the sidebar",
        action: MenuAction::ToggleSidebar,
    },
    MenuItem {
        key: 'c',
        label: "toggle the console",
        action: MenuAction::ToggleConsole,
    },
    MenuItem {
        key: 'z',
        label: "zoom the focused pane",
        action: MenuAction::ToggleZoom,
    },
    MenuItem {
        key: 'e',
        label: "evaluate an expression",
        action: MenuAction::Evaluate,
    },
];

/// A `"<name>: on"` / `"<name>: off"` status line for a toggle.
fn on_off(name: &str, on: bool) -> String {
    let mut s = String::from(name);
    s.push_str(if on { ": on" } else { ": off" });
    s
}

/// Map a function key to a debugger command -- the muscle-memory hot-keys
/// active in Normal mode while a session is live (NORA-IDE-UX section 4).
/// `Shift` distinguishes the paired keys (F5 continue / Shift-F5 stop; F11
/// step-into / Shift-F11 step-out). Returns `None` for every non-hot-key, so
/// ordinary Normal-mode keys pass straight through untouched.
fn debug_hotkey(key: KeyEvent) -> Option<DapRequest> {
    let shift = key.mods.contains(Mods::SHIFT);
    match key.code {
        KeyCode::F(5) if shift => Some(DapRequest::Kill),
        KeyCode::F(5) => Some(DapRequest::Continue),
        KeyCode::F(10) => Some(DapRequest::Next),
        KeyCode::F(11) if shift => Some(DapRequest::StepOut),
        KeyCode::F(11) => Some(DapRequest::Step),
        _ => None,
    }
}

/// A fuzzy subsequence match (case-insensitive): every char of `query` appears in
/// `candidate` in order. An empty query matches everything.
fn fuzzy_match(query: &str, candidate: &str) -> bool {
    let mut q = query.chars().map(|c| c.to_ascii_lowercase());
    let mut want = match q.next() {
        Some(c) => c,
        None => return true,
    };
    for cc in candidate.chars().map(|c| c.to_ascii_lowercase()) {
        if cc == want {
            want = match q.next() {
                Some(c) => c,
                None => return true,
            };
        }
    }
    false
}

/// The `:` ex-commands as `(name, description)`, for the live command popup
/// (C2). Mirrors the verbs handled in `run_command`; a drift here is cosmetic
/// (the popup is help text, not the dispatcher).
const COMMANDS: &[(&str, &str)] = &[
    ("w", "write the buffer (:w <name> to save-as)"),
    ("wq", "write the buffer and quit"),
    ("q", "quit (blocked if there are unsaved changes)"),
    ("q!", "quit, discarding the unsaved changes of this buffer"),
    ("qa!", "quit, discarding every unsaved change"),
    ("e", "open a file in a new buffer (:e <name>)"),
    (
        "e!",
        "read this file again, or open another beside unsaved changes",
    ),
    ("bn", "next buffer"),
    ("bp", "previous buffer"),
    ("bd", "close the current buffer"),
    ("bd!", "close the buffer, discarding changes"),
    ("help", "open the manual in a new buffer"),
    ("debug", "start debugging a program (:debug <prog>)"),
    ("break", "set a breakpoint (:break <func>)"),
    ("cont", "continue the debuggee (:c)"),
    ("next", "step over one line (:n)"),
    ("step", "step into a call (:s)"),
    ("stepout", "step out of the function (:so)"),
    ("bt", "show the call stack"),
    ("print", "evaluate an expression (:p <expr>)"),
    ("kill", "end the debug session"),
];

/// The scratch-buffer name of the built-in manual (`:help`); also the sentinel
/// `open_help` checks to avoid stacking duplicates.
const HELP_NAME: &str = "*help*";

/// The built-in manual shown by `:help`. Kept accurate to the bindings in
/// `normal`/`insert`/`visual`, the `:` commands, and the `[Space]` menu -- a
/// drift here misleads a new user, so update it alongside any binding change.
/// Lines stay within ~70 columns so an 80-wide console reads them without wrap.
const HELP_TEXT: &str = r#"                       Nora -- Quick Reference

Nora is a MODAL editor: a key does different things in each mode. Press
Esc to return to NORMAL at any time. Close this help with q (or :bd, or
Space then c) to return to your work.

  MODES
    NORMAL   navigate + run operators (the resting mode)
    INSERT   type text                   enter from NORMAL: i a o A
    VISUAL   select a range              enter from NORMAL: v  or  %
    COMMAND  the : command or / search line  enter: :  or  /
    VIEW     a read-only buffer (this one)

  NORMAL -- moving
    1-9 <key>     a count repeats the next motion / edit (5j, 3w, 2d, 3x);
                    {n}G or {n}g jumps to line n
    h j k l       left / down / up / right (or the arrow keys)
    0  $          start / end of line (or Home / End)
    g g   g e     top / bottom of the buffer  ( G also goes to the bottom )
    w  b  e       next-word / prev-word / word-end (punctuation-aware)
    W             next WORD (whitespace-delimited; spans punctuation)
    f<c> F<c>     jump onto the next / previous <c> on the line
    t<c> T<c>     jump just before / after the next / prev <c>
    ;  ,          repeat the last f/F/t/T -- same / reversed
    m m           jump to the matching bracket  ( ) [ ] { }
    mi<o> ma<o>   select inside / around an object <o>:
                    ( ) [ ] { } " '  or  w (the word)
    PageUp/Down   scroll a page

  NORMAL -- editing
    i  a          insert before / after the cursor
    o             open a new line below and insert
    A             append at the end of the line
    x             delete the character under the cursor
    d             delete the current line
    p             paste the yank register, which is local to this editor
    u             undo
    v             start a visual selection
    %             select the whole buffer
    /  then  n    search forward, then repeat; N repeats it backward
    :             run a command (see below)
    Space         open the which-key menu (see below)

  INSERT
    type to insert text        Esc        return to NORMAL
    Enter new line             Backspace  delete back
    Delete delete forward      Tab        four spaces
    arrows / Home / End        move without leaving INSERT

  VISUAL -- the selection extends as you move (h j k l w b g G 0 $)
    y    yank (copy) the selection        d / x  delete (cut) it
    Space y    copy it to the session clipboard   Space p  paste that clipboard
    c    change: delete it and drop to INSERT
    s    select within: type a word, Enter puts a cursor per match
    Esc  clear the selection

  MULTI-CURSOR (Helix-style) -- edit many places at once
    %               select the whole buffer
    s <word> Enter  put a cursor on every match of <word>
    c               delete the matches and drop to INSERT
    ...type...      your edit lands at every cursor at once
    Esc             commit (the cursors stay, ready for more)
    d               instead of c: just delete every match
    ,               collapse back to a single cursor

  COMMAND  (press :, type the command, Enter to run)
    :w [name]   write the buffer (:w name = save-as)
    :w! [name]  the same, over a file nora has not read
    :wq         write and quit         :q   quit (warns if unsaved)
    :q!         quit, discarding this buffer's unsaved changes
    :qa!        quit, discarding those of every buffer
    :e <name>   open a file in a new buffer, or go to the one it is in
    :e! [name]  the same beside unsaved changes; no name: read this file again
    :bn  :bp    next / previous buffer
    :bd  :bd!   close the buffer ( ! discards unsaved changes )
    :help       open this manual

  A SAVE THAT BROKE OFF
    Beside NAME there can be a copy, and nora says so when you open NAME:
      NAME.nora-save   the text of a save that did not end
      NAME.nora-kept   an unsaved text whose terminal went away
    Where nora may make no file it is at home, with a % for every / of
    the whole name:  ~/%etc%motd.nora-save
    To take it back:  nora NAME.nora-save  and then  :w! NAME

  THE Space MENU  (press Space, then one key)
    y  copy to the session clipboard      p  paste the session clipboard
    f  open file picker        b  open buffer picker
    n  next buffer             N  previous buffer
    c  close buffer            w  toggle soft-wrap
    d  debug submenu           s  save file
    q  quit

  LANGUAGE SERVER  (Go buffers, when the toolchain is installed)
    Errors and warnings appear as you edit: the line number is tinted,
    and the message for the cursor's line shows on the status bar. The
    right of the status bar counts them ( 2E 1W = 2 errors, 1 warning ).
    ] d   [ d     jump to the next / previous diagnostic (wraps)
    K             describe the symbol under the cursor -- any key closes
    g d           go to the definition (opens another file if it is there)
    Ctrl-N        in INSERT: offer completions
                    Ctrl-N / Ctrl-P or the arrows  move the selection
                    Enter or Tab   accept       Esc   cancel
                    keep typing    dismiss it and carry on
    Nothing here needs the server: without one, the editor is unchanged.

  DEBUGGER  (Go programs, when Ambush is installed)
    :debug <prog>   start debugging a compiled binary; it stops at entry
    :break <func>   set a breakpoint by function name (main.total)
    :cont   :c      continue until the next breakpoint or exit
    :next   :n      step over one source line
    :step   :s      step into a call     :stepout  :so   step back out
    :bt             show the call stack (in a scratch buffer)
    :print <expr>   evaluate an expression at the stopped frame  (:p)
    :kill           end the session
    Hot keys while stopped (NORMAL mode):  F5 continue   F10 step over
      F11 step into    Shift-F11 step out    Shift-F5 stop

  THE DEBUG DASHBOARD  (appears while stopped: a sidebar + a console)
    Tab           move focus:  editor -> Variables -> Call Stack ->
                    Goroutines -> Console -> back to the editor
    On a focused sidebar tile:
      j k  g G    select a row / jump to the top / bottom
      l  h        expand / collapse -- a struct, slice or map in
                    Variables; the Program/Debug tabs in the Console
      Enter       act:  Call Stack jumps the editor to the frame;
                    Goroutines switches the inspected goroutine
      Esc         return focus to the editor
    The Call Stack is a UNIFIED user->kernel stack: your Go frames,
      an ember "-- kernel --" divider, then the kernel frames the
      program is stopped in -- the cross-boundary view.
    Space d  ->  panel toggles:  v sidebar  c console  z zoom  e eval
    The status bar reports where it stopped and each result.

  A DEMO is baked in to explore all of this:
    nora /goroot/demo/nora-demo.go    read it (with Go diagnostics)
    :debug /goroot/bin/nora-demo      then  :break main.total   :cont

That's everything. Happy editing!
"#;

/// Whitespace test as a free fn (for `Option::is_some_and` in `word_object`).
fn char_ws(c: char) -> bool {
    c.is_whitespace()
}

/// `""` -> `None`, else `Some(trimmed)`. For an optional command argument.
fn opt(arg: &str) -> Option<String> {
    if arg.is_empty() {
        None
    } else {
        Some(arg.to_string())
    }
}

// Small no_std format helpers (avoid pulling `format!` into the hot path's
// signature; each is one allocation).
fn string_fmt_saved(path: &str, bytes: usize) -> String {
    let mut s = String::from("\"");
    s.push_str(path);
    s.push_str("\" ");
    s.push_str(&itoa(bytes));
    s.push_str("B written");
    s
}

fn string_fmt_unknown(cmd: &str) -> String {
    let mut s = String::from("unknown command: ");
    s.push_str(cmd);
    s
}

fn string_fmt_not_found(pat: &str) -> String {
    let mut s = String::from("not found: ");
    s.push_str(pat);
    s
}

fn string_fmt_buffers(idx: usize, total: usize) -> String {
    let mut s = String::from("[");
    s.push_str(&itoa(idx));
    s.push('/');
    s.push_str(&itoa(total));
    s.push(']');
    s
}

fn itoa(mut n: usize) -> String {
    if n == 0 {
        return String::from("0");
    }
    let mut buf = [0u8; 20];
    let mut i = buf.len();
    while n > 0 {
        i -= 1;
        buf[i] = b'0' + (n % 10) as u8;
        n /= 10;
    }
    // SAFETY: buf[i..] is ASCII digits.
    String::from(core::str::from_utf8(&buf[i..]).unwrap_or("0"))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::save::{Digest, Found};
    use kaua::event::KeyEvent;

    fn ch(c: char) -> KeyEvent {
        KeyEvent::char(c)
    }
    fn code(c: KeyCode) -> KeyEvent {
        KeyEvent::new(c)
    }

    fn type_str(ed: &mut Editor, s: &str) {
        for c in s.chars() {
            ed.handle_key(ch(c));
        }
    }

    #[test]
    fn an_edit_at_every_caret_takes_whole_letters() {
        let mut ed = Editor::new(None, "e\u{301}x e\u{301}x", false);
        ed.carets = alloc::vec![Sel { anchor: (0, 2), head: (0, 2) }, Sel { anchor: (0, 6), head: (0, 6) }];
        ed.multi_apply(MultiEdit::Backspace);
        assert_eq!(ed.text.content().trim_end(), "x x");
        assert_eq!(ed.carets.iter().map(|c| c.head).collect::<Vec<_>>(), [(0, 0), (0, 2)]);

        let mut ed = Editor::new(None, "e\u{301}x e\u{301}x", false);
        ed.carets = alloc::vec![Sel { anchor: (0, 0), head: (0, 0) }, Sel { anchor: (0, 4), head: (0, 4) }];
        ed.delete_all_carets();
        assert_eq!(ed.text.content().trim_end(), "x x");
        assert_eq!(ed.carets.iter().map(|c| c.head).collect::<Vec<_>>(), [(0, 0), (0, 2)]);
    }

    #[test]
    fn matches_that_share_a_letter_take_nothing_else() {
        for (line, pat, left) in [
            ("a\u{301}x\u{301}xyzw tail", "\u{301}x", "yzw tail"),
            ("e\u{301}\u{301}xyz", "\u{301}", "xyz"),
            ("\u{e17}\u{e35}\u{e48}\u{e17}\u{e35}\u{e48}\u{e17} abc", "\u{e35}\u{e48}\u{e17}", " abc"),
        ] {
            let mut ed = Editor::new(None, line, false);
            ed.run_split(pat);
            ed.delete();
            assert_eq!(ed.text.line(0), left, "{line:?} {pat:?}");
        }
    }

    #[test]
    fn a_completion_takes_the_typed_word_and_nothing_before_it() {
        for (line, want) in [
            ("x.\u{915}\u{941}", "x.NAME"),
            ("ab \u{e17}\u{e35}", "ab NAME"),
            ("p.\u{1112}\u{1161}\u{11ab}", "p.NAME"),
            ("p.han", "p.NAME"),
        ] {
            let mut ed = Editor::new(None, line, false);
            ed.text.move_end();
            ed.mode = Mode::Insert;
            ed.completion_prefix = ed.word_prefix_at_cursor();
            ed.completion = alloc::vec![Candidate { label: String::new(), detail: None, insert: String::from("NAME") }];
            ed.accept_completion(0);
            assert_eq!(ed.text.line(0), want, "{line:?}");
        }
    }

    #[test]
    fn a_search_back_stops_behind_a_letter_with_its_mark() {
        let mut ed = Editor::new(None, "a x\u{301}bc", false);
        ed.text.set_cursor(0, 5);
        ed.find_char(FindKind::BackwardTill, 'x');
        assert_eq!(ed.text.cursor(), (0, 4));
    }

    #[test]
    fn many_rows_down_are_as_many_single_ones() {
        let line = "abcde\u{65e5}\u{672c}\u{8a9e}fghe\u{301}\u{301}jk";
        let text = alloc::format!("{line}\n0123456789\n\n{line}\nab\n0123456789");
        for (tw, col) in (0..8).flat_map(|tw| (0..15).map(move |col| (tw, col))) {
            for n in 0..14 {
                let [mut once, mut each] = [0, 0].map(|_| {
                    let mut ed = Editor::new(None, &text, false);
                    if tw > 0 {
                        ed.toggle_wrap();
                    }
                    ed.scroll_to(tw.max(1), 5);
                    ed.text.set_cursor(0, col);
                    ed
                });
                once.move_down(n);
                (0..n).for_each(|_| each.move_down(1));
                assert_eq!(once.text.cursor(), each.text.cursor(), "{n} down from {col} at {tw}");
                once.move_up(n / 2 + 1);
                (0..n / 2 + 1).for_each(|_| each.move_up(1));
                assert_eq!(once.text.cursor(), each.text.cursor(), "{n} down from {col} and half up at {tw}");
            }
        }
    }

    #[test]
    fn a_append_stays_on_its_line() {
        for (text, keys, want) in [
            ("one\ntwo", "$aX", "oneX\ntwo"),
            ("\ntwo", "aX", "X\ntwo"),
            ("one\ntwo", "aX", "oXne\ntwo"),
            ("e\u{301}\ntwo", "aX", "e\u{301}X\ntwo"),
            ("one", "$aX", "oneX"),
        ] {
            let mut ed = Editor::new(None, text, false);
            type_str(&mut ed, keys);
            assert_eq!(ed.text.content(), want, "{keys} on {text:?}");
        }
    }

    /// The text with its carets as letters of their own in it, edited the plain way.
    struct Plain(Vec<Result<char, usize>>);

    impl Plain {
        fn of(ed: &Editor) -> Plain {
            let mut all = Vec::new();
            for (row, line) in ed.text.lines().iter().enumerate() {
                if row > 0 {
                    all.push(Ok('\n'));
                }
                for (col, c) in line.chars().map(Some).chain([None]).enumerate() {
                    let here = ed.carets.iter().enumerate().filter(|(_, s)| s.head == (row, col));
                    all.extend(here.map(|(i, _)| Err(i)));
                    all.extend(c.map(Ok));
                }
            }
            Plain(all)
        }

        /// A caret among a letter's marks goes behind them.
        fn settle(&mut self) {
            let marks = |c: &Result<char, usize>| matches!(c, Ok(c) if textnav::joins(*c) && *c != '\0');
            for i in (0..self.0.len()).rev().filter(|i| self.0[*i].is_err()).collect::<Vec<_>>() {
                let begins = self.0[..i].iter().rev().find(|c| c.is_ok()).is_none_or(|c| *c == Ok('\n'));
                let mut to = i;
                while !begins && self.0[to + 1..].iter().find(|c| c.is_ok()).is_some_and(marks) {
                    to += 1;
                    while self.0[to].is_err() {
                        to += 1;
                    }
                }
                let caret = self.0.remove(i);
                self.0.insert(to, caret);
            }
        }

        fn edit(&mut self, n: usize, edit: MultiEdit) {
            for caret in 0..n {
                let at = self.0.iter().position(|c| *c == Err(caret)).unwrap();
                match edit {
                    MultiEdit::Char(c) => self.0.insert(at, Ok(c)),
                    MultiEdit::Newline => self.0.insert(at, Ok('\n')),
                    MultiEdit::Backspace => {
                        while let Some(i) = self.0[..self.0.iter().position(|c| *c == Err(caret)).unwrap()].iter().rposition(|c| c.is_ok()) {
                            let gone = self.0.remove(i).unwrap();
                            let first = self.0[..i].iter().rev().find(|c| c.is_ok()).is_none_or(|c| *c == Ok('\n'));
                            if gone == '\n' || gone == '\0' || !textnav::joins(gone) || first {
                                break;
                            }
                        }
                    }
                }
                self.settle();
            }
        }

        fn text(&self) -> String {
            self.0.iter().filter_map(|c| c.ok()).collect()
        }
    }

    #[test]
    fn every_caret_edits_where_it_stands() {
        let mut seed = 7u32;
        let mut below = |n: usize| {
            seed = seed.wrapping_mul(1_103_515_245).wrapping_add(12_345);
            (seed >> 16) as usize % n
        };
        let letters = ["a", "b", "a", "\u{65e5}", "e\u{301}", "\u{301}", "\n", "\n", "\0", "a\u{323}\u{301}"];
        let (mut at_one_place, mut joined) = (0, 0);
        for round in 0..6000 {
            let text: String = (0..below(9) + 1).map(|_| letters[below(letters.len())]).collect();
            let mut ed = Editor::new(None, &text, false);
            ed.run_split(["a", "\u{65e5}", "e\u{301}", "b"][below(4)]);
            if ed.carets.is_empty() {
                continue;
            }
            ed.delete_all_carets();
            let mut plain = Plain::of(&ed);
            let n = ed.carets.len();
            at_one_place += ed.carets.windows(2).filter(|w| w[0].head == w[1].head).count();
            let mut done = String::new();
            for _ in 0..below(6) + 1 {
                let edit = match below(9) {
                    0..=2 => MultiEdit::Backspace,
                    3 => MultiEdit::Newline,
                    4 | 5 => MultiEdit::Char('\u{301}'),
                    6 => MultiEdit::Char('\u{65e5}'),
                    _ => MultiEdit::Char('z'),
                };
                joined += ed.carets.iter().filter(|c| matches!(edit, MultiEdit::Backspace) && c.head.1 == 0 && c.head.0 > 0).count();
                done.push_str(match edit {
                    MultiEdit::Backspace => "<",
                    MultiEdit::Newline => "/",
                    MultiEdit::Char('\u{301}') => "'",
                    MultiEdit::Char('z') => "z",
                    MultiEdit::Char(_) => "W",
                });
                ed.multi_apply(edit);
                plain.edit(n, edit);
                assert_eq!(ed.text.content(), plain.text(), "round {round}: {done} on {text:?}");
                assert_eq!(Plain::of(&ed).0, plain.0, "round {round}: {done} on {text:?}");
            }
        }
        assert!(at_one_place > 200 && joined > 200, "{at_one_place} at one place, {joined} lines joined");
    }

    #[test]
    fn a_wrapped_line_is_walked_straight_up_and_down() {
        // At 5 cells: abcde / two wide letters and a blank cell / fgh.
        let mut ed = Editor::new(None, "abcde\u{65e5}\u{672c}\u{8a9e}fgh", false);
        ed.toggle_wrap();
        ed.scroll_to(5, 5);
        ed.text.set_cursor(0, 3);
        let mut seen = alloc::vec::Vec::new();
        for _ in 0..3 {
            ed.move_down(1);
            seen.push(ed.text.cursor().1);
        }
        // From d onto the second wide letter, whose first cell is over f; the last row stays.
        assert_eq!(seen, [6, 8, 8]);
        ed.text.set_cursor(0, 4);
        ed.move_down(1);
        assert_eq!(ed.text.cursor().1, 6, "the row is a cell short");
        ed.move_up(1);
        assert_eq!(ed.text.cursor().1, 2);
    }

    #[test]
    fn insert_text_then_escape() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch('i'));
        assert_eq!(ed.mode, Mode::Insert);
        type_str(&mut ed, "hello");
        ed.handle_key(code(KeyCode::Esc));
        assert_eq!(ed.mode, Mode::Normal);
        assert_eq!(ed.text.content(), "hello");
        assert!(ed.modified);
    }

    #[test]
    fn enter_in_insert_splits() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch('i'));
        type_str(&mut ed, "ab");
        ed.handle_key(code(KeyCode::Enter));
        type_str(&mut ed, "cd");
        assert_eq!(ed.text.content(), "ab\ncd");
    }

    #[test]
    fn o_opens_a_line_below() {
        let mut ed = Editor::new(None, "first", false);
        ed.handle_key(ch('o'));
        type_str(&mut ed, "second");
        ed.handle_key(code(KeyCode::Esc));
        assert_eq!(ed.text.content(), "first\nsecond");
        assert_eq!(ed.mode, Mode::Normal);
    }

    #[test]
    fn normal_navigation_hjkl() {
        let mut ed = Editor::new(None, "abc\ndef", false);
        ed.handle_key(ch('l'));
        ed.handle_key(ch('j'));
        assert_eq!(ed.text.cursor(), (1, 1));
        ed.handle_key(ch('0'));
        assert_eq!(ed.text.cursor(), (1, 0));
        ed.handle_key(ch('G'));
        assert_eq!(ed.text.cursor().0, 1);
        ed.handle_key(ch('g')); // goto prefix
        ed.handle_key(ch('g'));
        assert_eq!(ed.text.cursor().0, 0);
    }

    #[test]
    fn x_deletes_and_undo_restores() {
        let mut ed = Editor::new(None, "abc", false);
        ed.handle_key(ch('x')); // delete 'a'
        assert_eq!(ed.text.content(), "bc");
        ed.handle_key(ch('u')); // undo
        assert_eq!(ed.text.content(), "abc");
    }

    #[test]
    fn dd_deletes_the_line() {
        let mut ed = Editor::new(None, "a\nb\nc", false);
        ed.handle_key(ch('j')); // to line 1
        ed.handle_key(ch('d'));
        assert_eq!(ed.text.content(), "a\nc");
    }

    #[test]
    fn visual_yank_and_paste() {
        let mut ed = Editor::new(None, "hello", false);
        ed.handle_key(ch('v')); // visual at (0,0)
        ed.handle_key(ch('l')); // extend to (0,1) -> "he"
        ed.handle_key(ch('l')); // (0,2) -> "hel"
        ed.handle_key(ch('y')); // yank "hel"
        assert_eq!(ed.mode, Mode::Normal);
        ed.handle_key(ch('$')); // end of line
        ed.handle_key(ch('p')); // paste at end
        assert_eq!(ed.text.content(), "hellohel");
    }

    #[test]
    fn visual_delete_cuts_selection() {
        let mut ed = Editor::new(None, "abcdef", false);
        ed.handle_key(ch('v'));
        ed.handle_key(ch('l'));
        ed.handle_key(ch('l')); // select "abc"
        ed.handle_key(ch('d'));
        assert_eq!(ed.text.content(), "def");
        assert_eq!(ed.mode, Mode::Normal);
    }

    #[test]
    fn command_write_raises_save_request() {
        let mut ed = Editor::new(Some("/f".to_string()), "x", false);
        type_str(&mut ed, ":w");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(
            ed.take_request(),
            Some(Request::Save {
                to: None,
                over: false
            })
        );
        assert_eq!(ed.mode, Mode::Normal);
    }

    #[test]
    fn command_save_as_carries_name() {
        let mut ed = Editor::new(None, "x", false);
        type_str(&mut ed, ":w out.txt");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(
            ed.take_request(),
            Some(Request::Save {
                to: Some("out.txt".to_string()),
                over: false
            })
        );
    }

    #[test]
    fn command_q_guards_unsaved() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch('i'));
        type_str(&mut ed, "z");
        ed.handle_key(code(KeyCode::Esc));
        type_str(&mut ed, ":q");
        ed.handle_key(code(KeyCode::Enter));
        assert!(!ed.quit); // blocked: modified
        type_str(&mut ed, ":q!");
        ed.handle_key(code(KeyCode::Enter));
        assert!(ed.quit);
    }

    #[test]
    fn command_wq_saves_and_quits() {
        let mut ed = Editor::new(Some("/f".to_string()), "x", false);
        type_str(&mut ed, ":wq");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(
            ed.take_request(),
            Some(Request::Save {
                to: None,
                over: false
            })
        );
        assert!(!ed.quit); // not before the save is done
        ed.mark_saved("/f".to_string(), "x", None);
        assert!(ed.quit);
    }

    #[test]
    fn a_wq_whose_save_fails_stays() {
        let mut ed = Editor::new(Some("/f".to_string()), "x", false);
        type_str(&mut ed, ":wq");
        ed.handle_key(code(KeyCode::Enter));
        ed.take_request();
        ed.save_failed("/f", "/f: permission denied".to_string(), None, None);
        assert!(!ed.quit);
        assert_eq!(ed.status.as_deref(), Some("/f: permission denied"));
        type_str(&mut ed, ":q");
        ed.handle_key(code(KeyCode::Enter));
        assert!(!ed.quit); // the text is nowhere yet
        // A later save is a save, not the rest of that `:wq`.
        type_str(&mut ed, ":w g");
        ed.handle_key(code(KeyCode::Enter));
        ed.mark_saved("g".to_string(), "x", None);
        assert!(!ed.quit);
    }

    fn command(ed: &mut Editor, line: &str) {
        type_str(ed, line);
        ed.handle_key(code(KeyCode::Enter));
    }

    #[test]
    fn a_quit_that_discards_gives_up_one_buffer() {
        let mut ed = changed_behind();
        ed.modified = true;
        command(&mut ed, ":q");
        assert_eq!(
            ed.status.as_deref(),
            Some("unsaved changes in b (:q! to discard)")
        );
        command(&mut ed, ":q!");
        assert!(!ed.quit);
        assert_eq!((ed.filename.as_deref(), ed.buffer_count()), (Some("a"), 1));
        assert_eq!(
            ed.status.as_deref(),
            Some("unsaved changes in a (:q! to discard)")
        );
        command(&mut ed, ":q!");
        assert!(ed.quit);
        let mut ed = changed_behind();
        command(&mut ed, ":qa!");
        assert!(ed.quit);
    }

    /// Names that lead to a file, and the content that every one of them has.
    struct See<'a>(&'a dyn Fn(&str) -> Option<Stamp>, Option<&'a str>);
    impl Sight for See<'_> {
        fn real(&self, _: &str) -> Option<crate::save::Real> {
            None
        }
        fn at(&self, path: &str) -> Option<Stamp> {
            (self.0)(path)
        }
        fn text(&self, _: &str) -> Option<Digest> {
            self.1.map(|t| Digest::of(t.as_bytes()))
        }
        fn copy(&self, _: &str) -> Found {
            Found::Nothing
        }
    }
    const NOWHERE: &dyn Sight = &See(&|_| None, None);

    /// The file `path` with its content number `vers`.
    fn stamp(path: u64, vers: u32) -> Option<Stamp> {
        Some(Stamp {
            dev: 1,
            path,
            vers,
            len: 0,
            mtime: 0,
        })
    }

    /// Whether a plain `:w` to `path` goes through, and the words if not.
    fn plain(ed: &Editor, path: &str, there: Option<Stamp>, sight: &dyn Sight) -> String {
        let got = ed.may_replace(path, there, false, sight);
        assert!(!got.is_ok() || ed.may_replace(path, there, true, sight).is_ok());
        got.err().unwrap_or("goes".to_string())
    }

    const CHANGED: &str = "changed on the disk (:w! replaces, :e! rereads)";
    const EXISTS: &str = "the file exists (:w! replaces, :e! rereads)";

    #[test]
    fn a_plain_save_replaces_only_what_the_text_came_from() {
        let mut ed = Editor::new(Some("a".to_string()), "", false);
        // Not there when it was opened.
        assert_eq!(plain(&ed, "a", stamp(7, 1), NOWHERE), EXISTS);
        assert_eq!(plain(&ed, "a", None, NOWHERE), EXISTS);
        assert_eq!(ed.may_replace("a", stamp(7, 1), true, NOWHERE), Ok(()));
        ed.mark_saved("a".to_string(), "a's", stamp(7, 1));
        assert_eq!(plain(&ed, "a", stamp(7, 1), NOWHERE), "goes");
        assert_eq!(plain(&ed, "a", stamp(7, 2), NOWHERE), CHANGED);
        assert_eq!(ed.may_replace("a", stamp(7, 2), true, NOWHERE), Ok(()));
        assert_eq!(plain(&ed, "a", stamp(8, 1), NOWHERE), CHANGED);
        ed.open_buffer(Some("b".to_string()), "b's");
        assert_eq!(plain(&ed, "b", stamp(8, 1), NOWHERE), EXISTS);
        ed.mark_from_disk("b's", stamp(8, 1));
        assert_eq!(plain(&ed, "b", stamp(8, 1), NOWHERE), "goes");
        // The other buffer's file, by its name, by another one, and by force.
        let sight = &See(&|n| stamp(if n == "a" { 7 } else { 8 }, 9), None);
        for over in [false, true] {
            let held = Err("open in another buffer (:e! a shows it)".to_string());
            assert_eq!(ed.may_replace("a", None, over, NOWHERE), held);
            assert_eq!(ed.may_replace("./a", stamp(7, 3), over, sight), held);
        }
        command(&mut ed, ":e! a");
        assert_eq!(
            (ed.take_request(), ed.filename.as_deref()),
            (None, Some("a"))
        );
        assert_eq!(plain(&ed, "a", stamp(7, 1), NOWHERE), "goes");
        // What a save that broke off left there is its own to write over.
        ed.save_failed("a", "why".to_string(), stamp(7, 4), None);
        assert_eq!(plain(&ed, "a", stamp(7, 4), NOWHERE), "goes");
        assert_eq!(plain(&ed, "a", stamp(7, 5), NOWHERE), CHANGED);
        assert_eq!(
            plain(&ed, "a", stamp(7, 5), &See(&|_| None, Some("a's"))),
            CHANGED
        );
        for (line, over) in [(":w c", false), (":w! c", true)] {
            command(&mut ed, line);
            assert_eq!(
                ed.take_request(),
                Some(Request::Save {
                    to: Some("c".to_string()),
                    over
                })
            );
        }
        command(&mut ed, ":wq!");
        assert_eq!(
            ed.take_request(),
            Some(Request::Save {
                to: None,
                over: true
            })
        );
        assert!(!ed.quit);
    }

    #[test]
    fn an_advice_is_a_command_for_the_file_that_it_is_about() {
        let mut ed = Editor::new(Some("a".to_string()), "a's", false);
        ed.mark_from_disk("a's", stamp(7, 1));
        let words = plain(&ed, "b", stamp(8, 1), NOWHERE);
        assert_eq!(words, "the file exists (:w! b replaces it)");
        // The same file, changed, by another name.
        let words = plain(&ed, "./a", stamp(7, 2), NOWHERE);
        assert_eq!(words, "changed on the disk (:w! ./a replaces it)");
        let long = "/home/michael/work";
        let words = plain(&ed, long, stamp(8, 1), NOWHERE);
        assert_eq!(
            words,
            "the file exists (:w! /home/michael/work replaces it)"
        );
        ed.open_buffer(Some(long.to_string()), "");
        ed.prev_buffer();
        assert_eq!(
            plain(&ed, long, None, NOWHERE),
            "open in another buffer (:e! /home/michael/work shows it)"
        );
        // The file of the buffer itself is what a command without a name takes.
        for (line, want) in [
            (
                ":w!",
                Request::Save {
                    to: None,
                    over: true,
                },
            ),
            (":e!", Request::Reload("a".to_string())),
        ] {
            command(&mut ed, line);
            assert_eq!(ed.take_request(), Some(want));
        }
        let mut ed = Editor::new(None, "", false);
        command(&mut ed, ":e!");
        assert_eq!(ed.take_request(), None);
        assert_eq!(ed.status.as_deref(), Some(":e! needs a filename"));
    }

    #[test]
    fn a_file_with_the_same_text_has_not_changed() {
        let mut ed = Editor::new(Some("a".to_string()), "a's", false);
        ed.mark_from_disk("a's", stamp(7, 1));
        let same = &See(&|_| None, Some("a's"));
        let other = &See(&|_| None, Some("a'z"));
        // A chmod or a new link; a checkout that brought the text back; a server without stat.
        for there in [stamp(7, 2), stamp(9, 1), None] {
            assert_eq!(plain(&ed, "a", there, same), "goes");
            assert_eq!(plain(&ed, "a", there, other), CHANGED);
        }
        assert_eq!(plain(&ed, "./a", stamp(7, 2), same), "goes");
        // The text of another file is not this one's to replace, whatever it is.
        assert!(plain(&ed, "b", stamp(8, 1), same).contains(":w! b "));
        ed.mark_saved("a".to_string(), "a'z", None);
        assert_eq!(plain(&ed, "a", None, other), "goes");
        assert_eq!(plain(&ed, "a", None, same), CHANGED);
        // Without a version two changes in one second have one stamp.
        ed.mark_from_disk("a's", stamp(7, 0));
        assert_eq!(plain(&ed, "a", stamp(7, 0), other), CHANGED);
        assert_eq!(plain(&ed, "a", stamp(7, 0), same), "goes");
        assert_eq!(plain(&ed, "a", stamp(7, 0), NOWHERE), "goes");
        assert_eq!(plain(&ed, "a", stamp(7, 1), NOWHERE), CHANGED);
    }

    #[test]
    fn one_file_has_one_buffer() {
        let mut ed = changed_behind();
        command(&mut ed, ":e a");
        assert_eq!((ed.take_request(), ed.buffer_count()), (None, 2));
        assert_eq!(
            (ed.filename.as_deref(), ed.text.content().as_str()),
            (Some("a"), "z")
        );
        // Its own file is read again only over a text that is saved, or by force.
        command(&mut ed, ":e a");
        assert_eq!(ed.take_request(), None);
        command(&mut ed, ":e! a");
        assert_eq!(ed.take_request(), Some(Request::Reload("a".to_string())));
        ed.reload("new", stamp(7, 2));
        assert_eq!((ed.text.content().as_str(), ed.modified), ("new", false));
        assert_eq!(plain(&ed, "a", stamp(7, 2), NOWHERE), "goes");
        ed.jump_to(Some("b".to_string()), 0, 2);
        assert_eq!(
            (ed.take_request(), ed.filename.as_deref()),
            (None, Some("b"))
        );
        assert_eq!(ed.text.cursor(), (0, 2));
    }

    #[test]
    fn one_file_has_one_buffer_under_any_name() {
        let mut ed = changed_behind();
        ed.mark_from_disk("b's", stamp(8, 1));
        ed.prev_buffer();
        ed.mark_from_disk("", stamp(7, 1));
        ed.next_buffer();
        // Another file has a's name, or none has; a new one has the number of the old.
        for sight in [NOWHERE, &See(&|_| stamp(9, 1), None)] {
            assert!(!ed.show_file("new", stamp(7, 6).unwrap(), sight));
            assert_eq!(ed.may_replace("new", stamp(7, 6), true, sight), Ok(()));
        }
        let sight = &See(&|n| (n == "a").then(|| stamp(7, 5)).flatten(), None);
        // A language server says the whole path, where the person typed a name.
        ed.jump_to(Some("/d/a".to_string()), 0, 1);
        assert_eq!(ed.take_request(), Some(Request::Open("/d/a".to_string())));
        assert!(ed.show_file("/d/a", stamp(7, 5).unwrap(), sight));
        assert_eq!((ed.filename.as_deref(), ed.buffer_count()), (Some("a"), 2));
        assert_eq!(
            (ed.text.content().as_str(), ed.text.cursor()),
            ("z", (0, 1))
        );
        assert_eq!(ed.status.as_deref(), Some("a is open already"));
        // It is the text of the content it was read from, and no newer one.
        assert_eq!(plain(&ed, "a", stamp(7, 5), NOWHERE), CHANGED);
        // The server of another buffer's file is not asked about a file that it cannot have.
        let away = |s: Option<Stamp>| s.map(|s| Stamp { dev: 2, ..s });
        ed.mark_from_disk("z", away(stamp(7, 5)));
        ed.next_buffer();
        let own = |n: &str| {
            assert_ne!(n, "a");
            stamp(8, 1)
        };
        let silent = &See(&own, None);
        assert!(!ed.show_file("c", stamp(7, 5).unwrap(), silent));
        assert_eq!(ed.may_replace("c", stamp(7, 5), true, silent), Ok(()));
    }

    #[test]
    fn a_failed_save_leaves_a_text_that_is_unsaved() {
        let mut ed = Editor::new(Some("a".to_string()), "the only copy", false);
        ed.mark_from_disk("the only copy", stamp(7, 1));
        command(&mut ed, ":w");
        // The one that failed is not the text's own.
        for now in [None, stamp(8, 1)] {
            ed.save_failed("b", "not saved: b: no such file".to_string(), now, None);
            assert!(!ed.modified);
            assert_eq!(plain(&ed, "a", stamp(7, 1), NOWHERE), "goes");
        }
        let why = "not saved: ./a: no space left".to_string();
        ed.save_failed("./a", why, stamp(7, 2), None);
        assert_eq!(plain(&ed, "a", stamp(7, 2), NOWHERE), "goes");
        assert!(ed.modified);
        ed.modified = false;
        ed.save_failed("a", "not saved: a: no space left".to_string(), None, None);
        command(&mut ed, ":q");
        assert!(!ed.quit);
        let mut ed = Editor::new(Some("new".to_string()), "", false);
        let why = "not saved: new: permission denied".to_string();
        ed.save_failed("new", why, None, None);
        command(&mut ed, ":q");
        assert!(ed.quit); // there is no text
    }

    #[test]
    fn a_buffer_remembers_its_copies() {
        let spare = |name: &str, of: &str| Spare {
            name: name.to_string(),
            text: Digest::of(b"a's"),
            of: of.to_string(),
        };
        let mut ed = Editor::new(Some("a".to_string()), "a's", false);
        ed.mark_left(Left {
            spares: vec![spare("a.nora-save", "a")],
            other: Some("a.nora-kept".to_string()),
            more: 0,
        });
        let words = "another text of a is in a.nora-kept";
        assert_eq!(ed.status.as_deref(), Some(words));
        let mut two = Editor::new(Some("a".to_string()), "a's", false);
        two.mark_left(Left {
            other: Some("a.nora-kept".to_string()),
            more: 1,
            ..Default::default()
        });
        let words = "2 other texts of a, the newest in a.nora-kept";
        assert_eq!(two.status.as_deref(), Some(words));
        let second = Some(spare("a.nora-save-2", "a"));
        ed.save_failed("a", "why".to_string(), stamp(7, 2), second);
        let of_c = spare("c.nora-save", "c");
        ed.save_failed("c", "why".to_string(), stamp(9, 2), Some(of_c.clone()));
        ed.open_buffer(Some("b".to_string()), "");
        ed.mark_left(Left::default());
        assert_eq!(ed.status.as_deref(), Some("[2/2]"));
        assert!(ed.spares().is_empty());
        ed.prev_buffer();
        let of_a = [spare("a.nora-save", "a"), spare("a.nora-save-2", "a")];
        assert_eq!((&ed.spares()[..2], ed.spares().len()), (&of_a[..], 3));
        // The one of another file is still the only whole text of that one.
        ed.drop_spares("a");
        assert_eq!(ed.spares(), [of_c]);
    }

    #[test]
    fn words_behind_a_save_hide_none_of_it() {
        let mut ed = Editor::new(Some("/env/x.go".to_string()), "x", false);
        ed.mark_taken("/env/x.go".to_string(), "x", None);
        ed.add_status("; not formatted: why");
        assert_eq!(
            ed.status.as_deref(),
            Some("\"/env/x.go\" 1B written, but to no disk; not formatted: why")
        );
    }

    #[test]
    fn a_late_definition_does_not_move_a_person_who_types() {
        let mut ed = Editor::new(Some("a".to_string()), "one\ntwo", false);
        for keys in [":w out", "i", "g"] {
            type_str(&mut ed, keys);
            ed.jump_to(Some("b".to_string()), 4, 0);
            ed.jump_to(None, 1, 0);
            assert_eq!(
                (ed.take_request(), ed.text.cursor()),
                (None, (0, 0)),
                "{keys}"
            );
            assert_eq!(ed.status.as_deref(), Some("definition: a:2"), "{keys}");
            ed.handle_key(code(KeyCode::Esc));
        }
        ed.jump_to(Some("b".to_string()), 4, 1);
        assert_eq!(ed.take_request(), Some(Request::Open("b".to_string())));
        ed.open_failed("b: permission denied".to_string());
        ed.open_buffer(Some("c".to_string()), "1\n2\n3\n4\n5");
        assert_eq!(ed.text.cursor(), (0, 0)); // not the place meant for b
    }

    #[test]
    fn a_save_that_no_disk_has_keeps_the_editor() {
        let mut ed = Editor::new(Some("/env/X".to_string()), "", false);
        command(&mut ed, ":wq");
        ed.mark_taken("/env/X".to_string(), "xxx", None);
        assert!(!ed.quit);
        assert_eq!(
            ed.status.as_deref(),
            Some("\"/env/X\" 3B written, but to no disk")
        );
        command(&mut ed, ":q");
        assert!(ed.quit);
    }

    #[test]
    fn what_is_unsaved_is_known_by_name_and_text() {
        let mut ed = changed_behind();
        assert_eq!(ed.unsaved(), [(Some("a".to_string()), "z".to_string())]);
        ed.modified = true;
        assert_eq!(ed.unsaved().len(), 2);
        ed.mark_saved("b".to_string(), "xxx", None);
        ed.prev_buffer();
        ed.mark_saved("a".to_string(), "x", None);
        assert!(ed.unsaved().is_empty());
    }

    #[test]
    fn a_save_that_did_not_begin_changes_nothing() {
        let mut ed = Editor::new(None, "", false);
        type_str(&mut ed, ":wq");
        ed.handle_key(code(KeyCode::Enter));
        ed.save_refused("no file name".to_string());
        assert_eq!(
            (ed.quit, ed.modified, ed.status.as_deref()),
            (false, false, Some("no file name"))
        );
        type_str(&mut ed, ":q");
        ed.handle_key(code(KeyCode::Enter));
        assert!(ed.quit);
    }

    /// Two buffers, of which the first is changed and out of sight.
    fn changed_behind() -> Editor {
        let mut ed = Editor::new(Some("a".to_string()), "", false);
        ed.handle_key(ch('i'));
        type_str(&mut ed, "z");
        ed.handle_key(code(KeyCode::Esc));
        ed.open_buffer(Some("b".to_string()), "b's");
        assert!(!ed.modified);
        ed
    }

    #[test]
    fn a_quit_asks_about_every_buffer() {
        for keys in [":q", " q"] {
            let mut ed = changed_behind();
            type_str(&mut ed, keys);
            if keys == ":q" {
                ed.handle_key(code(KeyCode::Enter));
            }
            assert!(!ed.quit, "{keys}");
            assert_eq!((ed.filename.as_deref(), ed.text.content().as_str()), (Some("a"), "z"), "{keys}");
            ed.mark_saved("a".to_string(), "x", None);
            type_str(&mut ed, ":q");
            ed.handle_key(code(KeyCode::Enter));
            assert!(ed.quit, "{keys}");
        }
    }

    #[test]
    fn a_wq_saves_one_buffer_and_shows_the_other() {
        let mut ed = changed_behind();
        type_str(&mut ed, ":wq");
        ed.handle_key(code(KeyCode::Enter));
        ed.mark_saved("b".to_string(), "xxx", None);
        assert!(!ed.quit);
        assert_eq!(ed.filename.as_deref(), Some("a"));
        type_str(&mut ed, ":wq");
        ed.handle_key(code(KeyCode::Enter));
        ed.mark_saved("a".to_string(), "x", None);
        assert!(ed.quit);
    }

    #[test]
    fn command_e_raises_open_request() {
        let mut ed = Editor::new(None, "", false);
        type_str(&mut ed, ":e other");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.take_request(), Some(Request::Open("other".to_string())));
    }

    /// Run a `:` command line and return whatever debug request it raised.
    fn run_dap(ed: &mut Editor, line: &str) -> Option<DapRequest> {
        type_str(ed, line);
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.mode, Mode::Normal);
        ed.take_dap_request()
    }

    #[test]
    fn command_debug_raises_launch() {
        let mut ed = Editor::new(None, "", false);
        assert_eq!(
            run_dap(&mut ed, ":debug /goroot/bin/prog"),
            Some(DapRequest::Launch("/goroot/bin/prog".to_string()))
        );
    }

    #[test]
    fn command_break_raises_break_by_alias() {
        let mut ed = Editor::new(None, "", false);
        assert_eq!(
            run_dap(&mut ed, ":break main.parkLoop"),
            Some(DapRequest::Break("main.parkLoop".to_string()))
        );
        assert_eq!(
            run_dap(&mut ed, ":br main.other"),
            Some(DapRequest::Break("main.other".to_string()))
        );
    }

    #[test]
    fn command_print_raises_print() {
        let mut ed = Editor::new(None, "", false);
        assert_eq!(
            run_dap(&mut ed, ":print main.Sentinel"),
            Some(DapRequest::Print("main.Sentinel".to_string()))
        );
        assert_eq!(
            run_dap(&mut ed, ":p x + 1"),
            Some(DapRequest::Print("x + 1".to_string()))
        );
    }

    #[test]
    fn command_debug_control_verbs_and_aliases() {
        let mut ed = Editor::new(None, "", false);
        for (line, want) in [
            (":cont", DapRequest::Continue),
            (":c", DapRequest::Continue),
            (":next", DapRequest::Next),
            (":n", DapRequest::Next),
            (":step", DapRequest::Step),
            (":s", DapRequest::Step),
            (":stepout", DapRequest::StepOut),
            (":so", DapRequest::StepOut),
            (":bt", DapRequest::Backtrace),
            (":stack", DapRequest::Backtrace),
            (":kill", DapRequest::Kill),
            (":stop", DapRequest::Kill),
        ] {
            assert_eq!(run_dap(&mut ed, line), Some(want), "verb {line}");
        }
    }

    #[test]
    fn command_debug_empty_args_are_guarded() {
        let mut ed = Editor::new(None, "", false);
        // Each argument-taking verb reports rather than raising a request.
        for line in [":debug", ":break", ":print"] {
            assert_eq!(run_dap(&mut ed, line), None, "{line} must not raise");
            assert!(ed.status.is_some(), "{line} must report");
            ed.status = None;
        }
    }

    #[test]
    fn command_backspace_exits_on_empty() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch(':'));
        ed.handle_key(code(KeyCode::Backspace)); // erase ':'
        assert_eq!(ed.mode, Mode::Normal);
    }

    #[test]
    fn search_moves_cursor_and_n_repeats() {
        let mut ed = Editor::new(None, "foo\nbar\nfoo", false);
        type_str(&mut ed, "/foo");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.text.cursor(), (2, 0)); // next "foo" after (0,0)
        assert_eq!(ed.status, None);
        ed.handle_key(ch('n'));
        assert_eq!(ed.text.cursor(), (0, 0)); // wrapped
        assert_eq!(ed.status.as_deref(), Some("search wrapped"));
    }

    #[test]
    fn n_and_shift_n_search_both_ways_and_extend_a_selection() {
        let mut ed = Editor::new(None, "foo\nbar foo\nfoo", false);
        ed.handle_key(ch('N'));
        assert_eq!((ed.text.cursor(), ed.status.take()), ((0, 0), None), "nothing searched for yet");
        type_str(&mut ed, "/foo");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.text.cursor(), (1, 4));
        ed.handle_key(ch('N'));
        assert_eq!((ed.text.cursor(), ed.status.take()), ((0, 0), None));
        ed.handle_key(ch('N'));
        assert_eq!((ed.text.cursor(), ed.status.take().as_deref()), ((2, 0), Some("search wrapped")));
        ed.handle_key(ch('v'));
        ed.handle_key(ch('N'));
        assert_eq!(ed.selection(), Some(((1, 4), (2, 0))));
        ed.handle_key(ch('n'));
        assert_eq!(ed.selection(), Some(((2, 0), (2, 0))));
        assert_eq!(ed.mode, Mode::Visual);
    }

    #[test]
    fn readonly_blocks_edits_and_q_quits() {
        let mut ed = Editor::new(None, "abc", true);
        ed.handle_key(ch('x')); // ignored
        assert_eq!(ed.text.content(), "abc");
        assert_eq!(ed.mode_str(), "VIEW");
        ed.handle_key(ch('q'));
        assert!(ed.quit);
    }

    #[test]
    fn scroll_follows_cursor() {
        let mut ed = Editor::new(None, "0\n1\n2\n3\n4\n5\n6\n7", false);
        // viewport 3 rows; move to row 5. (wrap off -> width is irrelevant.)
        for _ in 0..5 {
            ed.handle_key(ch('j'));
        }
        ed.scroll_to(80, 3);
        assert_eq!(ed.top, 3); // rows 3,4,5 visible
        ed.handle_key(ch('g')); // gg -> back to top
        ed.handle_key(ch('g'));
        ed.scroll_to(80, 3);
        assert_eq!(ed.top, 0);
    }

    #[test]
    fn space_menu_esc_closes() {
        let mut ed = Editor::new(None, "x", false);
        ed.handle_key(ch(' '));
        assert!(ed.menu_open());
        ed.handle_key(code(KeyCode::Esc));
        assert_eq!(ed.mode, Mode::Normal);
        assert!(!ed.menu_open());
    }

    #[test]
    fn space_menu_quit_guards_unsaved() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch('i'));
        type_str(&mut ed, "z");
        ed.handle_key(code(KeyCode::Esc)); // modified
        ed.handle_key(ch(' ')); // menu
        ed.handle_key(ch('q')); // 'q' = quit
        assert!(!ed.quit); // blocked: unsaved changes
        assert_eq!(ed.mode, Mode::Normal);
    }

    #[test]
    fn wrap_scroll_keeps_cursor_on_a_long_line() {
        // One 200-char line; wrap on; tw 10, height 5.
        let line: String = core::iter::repeat('a').take(200).collect();
        let mut ed = Editor::new(None, &line, false);
        ed.toggle_wrap();
        ed.text.set_cursor(0, 150); // visual sub 15
        ed.scroll_to(10, 5);
        // cursor sub 15 placed on the last of 5 visible rows -> top_sub 11.
        assert_eq!(ed.top, 0);
        assert_eq!(ed.top_sub, 11);
        // moving home re-anchors to the top.
        ed.text.set_cursor(0, 0);
        ed.scroll_to(10, 5);
        assert_eq!(ed.top_sub, 0);
    }

    #[test]
    fn open_buffer_replaces_pristine_then_adds() {
        let mut ed = Editor::new(None, "", false); // pristine (empty, unnamed)
        assert_eq!(ed.buffer_count(), 1);
        ed.open_buffer(Some("a".to_string()), "AAA");
        assert_eq!(ed.buffer_count(), 1); // replaced in place
        assert_eq!(ed.text.content(), "AAA");
        assert_eq!(ed.filename.as_deref(), Some("a"));
        ed.open_buffer(Some("b".to_string()), "BBB");
        assert_eq!(ed.buffer_count(), 2); // added (no longer pristine)
        assert_eq!(ed.text.content(), "BBB");
    }

    #[test]
    fn buffer_edits_persist_across_switch() {
        let mut ed = Editor::new(Some("a".to_string()), "AAA", false);
        ed.open_buffer(Some("b".to_string()), "BBB"); // active b
        ed.handle_key(ch('i'));
        type_str(&mut ed, "Z");
        ed.handle_key(code(KeyCode::Esc));
        assert_eq!(ed.text.content(), "ZBBB");
        ed.prev_buffer(); // -> a
        assert_eq!(ed.text.content(), "AAA");
        ed.next_buffer(); // -> b
        assert_eq!(ed.text.content(), "ZBBB"); // b's edit preserved
    }

    #[test]
    fn close_buffer_guards_unsaved_and_removes() {
        let mut ed = Editor::new(Some("a".to_string()), "AAA", false);
        ed.open_buffer(Some("b".to_string()), "BBB");
        ed.handle_key(ch('i'));
        type_str(&mut ed, "Z");
        ed.handle_key(code(KeyCode::Esc));
        assert!(ed.modified);
        ed.close_buffer(false); // guarded
        assert_eq!(ed.buffer_count(), 2);
        ed.close_buffer(true); // forced
        assert_eq!(ed.buffer_count(), 1);
        assert_eq!(ed.text.content(), "AAA");
        ed.close_buffer(true); // last buffer can't close
        assert_eq!(ed.buffer_count(), 1);
    }

    #[test]
    fn buffer_indicator_shows_only_when_multiple() {
        let mut ed = Editor::new(None, "x", false);
        assert_eq!(ed.buffer_indicator(), None);
        ed.open_buffer(Some("b".to_string()), "y");
        assert_eq!(ed.buffer_indicator(), Some("[2/2]".to_string()));
        ed.prev_buffer();
        assert_eq!(ed.buffer_indicator(), Some("[1/2]".to_string()));
    }

    #[test]
    fn insert_mode_arrows_navigate_without_leaving_insert() {
        // A2: Helix-style -- arrows move the cursor in Insert mode.
        let mut ed = Editor::new(None, "abc\ndef", false);
        ed.handle_key(ch('i')); // Insert at (0,0)
        ed.handle_key(code(KeyCode::Right));
        assert_eq!(ed.text.cursor(), (0, 1));
        ed.handle_key(code(KeyCode::Down));
        assert_eq!(ed.text.cursor(), (1, 1));
        ed.handle_key(code(KeyCode::Home));
        assert_eq!(ed.text.cursor(), (1, 0));
        assert_eq!(ed.mode, Mode::Insert); // arrows do not exit Insert
    }

    #[test]
    fn wrap_vertical_move_steps_visual_rows() {
        // A3: in soft-wrap, Down moves one VISUAL row (staying on the long logical
        // line) before crossing to the next line; Up reverses it.
        let mut ed = Editor::new(None, "0123456789abcdefghij\nxyz", false); // line 0 = 20 chars
        ed.toggle_wrap();
        ed.scroll_to(10, 5); // tw=10 -> line 0 spans 2 visual rows; caches vp_tw
        assert_eq!(ed.text.cursor(), (0, 0));
        ed.move_down(1); // visual row 1 of line 0 (same logical line)
        assert_eq!(ed.text.cursor(), (0, 10));
        ed.move_down(1); // now cross to line 1
        assert_eq!(ed.text.cursor(), (1, 0));
        ed.move_up(1); // back to the last visual row of line 0
        assert_eq!(ed.text.cursor(), (0, 10));
    }

    #[test]
    fn horizontal_scroll_anchor_tracks_the_cursor() {
        // A1: a long line, cursor past the viewport width -> `left` advances so the
        // cursor column stays within [left, left+tw).
        let mut ed = Editor::new(None, "0123456789abcdefghijKLMNOP", false);
        assert_eq!(ed.left, 0);
        for _ in 0..15 {
            ed.text.move_right();
        }
        ed.scroll_to(10, 5); // tw=10, cursor at col 15 -> left = 15+1-10 = 6
        assert_eq!(ed.left, 6);
        // Move back to the start -> left re-anchors to 0.
        ed.text.move_home();
        ed.scroll_to(10, 5);
        assert_eq!(ed.left, 0);
    }

    #[test]
    fn space_menu_is_which_key() {
        // C1: Space opens a which-key menu; a bound key runs its action + closes;
        // an unbound key just dismisses (no arrow navigation, no selection).
        let mut ed = Editor::new(None, "hello", false);
        ed.handle_key(ch(' '));
        assert!(ed.menu_open());
        ed.handle_key(ch('w')); // 'w' = toggle soft-wrap
        assert!(!ed.menu_open());
        assert!(ed.wrap);
        ed.handle_key(ch(' '));
        assert!(ed.menu_open());
        ed.handle_key(ch('z')); // unbound
        assert!(!ed.menu_open());
        assert!(ed.wrap); // unchanged
    }

    #[test]
    fn buffer_picker_navigates_and_switches() {
        // C3: Space-b opens an arrow-selectable buffer list; Enter switches.
        let mut ed = Editor::new(Some("alpha".to_string()), "x", false);
        ed.open_buffer(Some("beta".to_string()), "y"); // active = beta (1)
        ed.handle_key(ch(' '));
        ed.handle_key(ch('b'));
        assert_eq!(ed.buffer_picker_sel(), Some(1)); // starts at the active buffer
        ed.handle_key(code(KeyCode::Up));
        assert_eq!(ed.buffer_picker_sel(), Some(0));
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.buffer_picker_sel(), None);
        assert_eq!(ed.buffer_indicator(), Some("[1/2]".to_string())); // active now alpha
    }

    #[test]
    fn file_picker_fuzzy_filters_and_opens_in_a_new_buffer() {
        // C3: Space-f -> a fuzzy filter over the cwd files; Enter raises Open.
        let mut ed = Editor::new(None, "", false);
        ed.open_file_picker(alloc::vec![
            String::from("main.rs"),
            String::from("lib.rs"),
            String::from("Cargo.toml"),
        ]);
        assert!(ed.file_picker_state().is_some());
        assert_eq!(ed.file_picker_filtered().len(), 3); // empty query matches all
        ed.handle_key(ch('r'));
        ed.handle_key(ch('s')); // fuzzy "rs" -> main.rs, lib.rs (subsequence)
        assert_eq!(
            ed.file_picker_filtered(),
            alloc::vec![String::from("main.rs"), String::from("lib.rs")]
        );
        ed.handle_key(code(KeyCode::Enter)); // open sel 0
        assert_eq!(ed.take_request(), Some(Request::Open("main.rs".to_string())));
        assert!(ed.file_picker_state().is_none());
    }

    #[test]
    fn fuzzy_match_is_case_insensitive_subsequence() {
        assert!(fuzzy_match("", "anything"));
        assert!(fuzzy_match("mrs", "main.rs"));
        assert!(fuzzy_match("MRS", "main.rs"));
        assert!(!fuzzy_match("xyz", "main.rs"));
        assert!(!fuzzy_match("rsm", "main.rs")); // order matters
    }

    #[test]
    fn command_completions_filter_by_prefix() {
        // C2: the ':' command popup lists matching ex-commands; '/' search has none.
        let mut ed = Editor::new(None, "x", false);
        ed.handle_key(ch(':')); // ":" lists every command
        assert_eq!(ed.command_completions().len(), COMMANDS.len());
        ed.handle_key(ch('w')); // ":w" -> w, wq
        let names: alloc::vec::Vec<&str> = ed.command_completions().iter().map(|c| c.0).collect();
        assert_eq!(names, alloc::vec!["w", "wq"]);
        // '/' search gets no command list.
        let mut s = Editor::new(None, "x", false);
        s.handle_key(ch('/'));
        assert!(s.command_completions().is_empty());
    }

    // -- multi-cursor (Helix %, s, ,) -------------------------------------

    #[test]
    fn percent_selects_whole_buffer() {
        let mut ed = Editor::new(None, "ab\ncd", false);
        ed.handle_key(ch('%'));
        assert_eq!(ed.mode, Mode::Visual);
        assert_eq!(ed.selection(), Some(((0, 0), (1, 2)))); // (0,0)..(last row, end)
    }

    #[test]
    fn s_splits_matches_into_carets() {
        let mut ed = Editor::new(None, "foo foo foo", false);
        ed.handle_key(ch('%'));
        ed.handle_key(ch('s'));
        type_str(&mut ed, "foo");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.carets().len(), 3);
        assert_eq!(ed.selection_ranges().len(), 3);
        assert_eq!(ed.mode, Mode::Visual);
        assert_eq!(ed.text.cursor(), (0, 2)); // primary head = first match's last char
    }

    #[test]
    fn s_no_match_keeps_single_cursor() {
        let mut ed = Editor::new(None, "abc", false);
        ed.handle_key(ch('%'));
        ed.handle_key(ch('s'));
        type_str(&mut ed, "zzz");
        ed.handle_key(code(KeyCode::Enter));
        assert!(ed.carets().is_empty());
        assert_eq!(ed.status.as_deref(), Some("no matches"));
    }

    #[test]
    fn comma_collapses_to_primary() {
        let mut ed = Editor::new(None, "a a a", false);
        ed.handle_key(ch('%'));
        ed.handle_key(ch('s'));
        type_str(&mut ed, "a");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.carets().len(), 3);
        ed.handle_key(ch(','));
        assert!(ed.carets().is_empty());
        assert_eq!(ed.mode, Mode::Normal);
        assert_eq!(ed.text.cursor(), (0, 0)); // primary head
    }

    #[test]
    fn split_prompt_collects_then_escape_cancels() {
        let mut ed = Editor::new(None, "foo", false);
        ed.handle_key(ch('%'));
        ed.handle_key(ch('s'));
        ed.handle_key(ch('f'));
        ed.handle_key(ch('o'));
        assert_eq!(ed.split_buf(), Some("fo"));
        ed.handle_key(code(KeyCode::Esc));
        assert_eq!(ed.split_buf(), None); // cancelled, no carets
        assert!(ed.carets().is_empty());
    }

    #[test]
    fn change_then_multi_insert_edits_all_carets() {
        // The full flow: foo foo foo -> %, s "foo" Enter -> c -> "bar" -> Esc -> ,
        let mut ed = Editor::new(None, "foo foo foo", false);
        ed.handle_key(ch('%'));
        ed.handle_key(ch('s'));
        type_str(&mut ed, "foo");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.carets().len(), 3);
        ed.handle_key(ch('c'));
        assert_eq!(ed.mode, Mode::Insert);
        assert_eq!(ed.text.content(), "  "); // the three "foo" removed
        type_str(&mut ed, "bar");
        assert_eq!(ed.text.content(), "bar bar bar"); // inserted at every caret
        ed.handle_key(code(KeyCode::Esc));
        assert_eq!(ed.mode, Mode::Normal);
        ed.handle_key(ch(','));
        assert!(ed.carets().is_empty());
        assert_eq!(ed.text.content(), "bar bar bar");
    }

    #[test]
    fn multi_insert_backspace_at_every_caret() {
        let mut ed = Editor::new(None, "a a a", false);
        ed.handle_key(ch('%'));
        ed.handle_key(ch('s'));
        type_str(&mut ed, "a");
        ed.handle_key(code(KeyCode::Enter));
        ed.handle_key(ch('c'));
        type_str(&mut ed, "xy");
        assert_eq!(ed.text.content(), "xy xy xy");
        ed.handle_key(code(KeyCode::Backspace));
        assert_eq!(ed.text.content(), "x x x"); // a backspace at each caret
    }

    #[test]
    fn change_on_a_single_selection() {
        // `c` with a single visual selection (no carets) deletes it -> Insert.
        let mut ed = Editor::new(None, "hello", false);
        ed.handle_key(ch('v'));
        ed.handle_key(ch('l')); // select "he" (0,0)..(0,1)
        ed.handle_key(ch('c'));
        assert_eq!(ed.mode, Mode::Insert);
        assert_eq!(ed.text.content(), "llo");
        ed.handle_key(ch('X'));
        assert_eq!(ed.text.content(), "Xllo");
    }

    #[test]
    fn stray_key_collapses_multi_normal() {
        let mut ed = Editor::new(None, "a a a", false);
        ed.handle_key(ch('%'));
        ed.handle_key(ch('s'));
        type_str(&mut ed, "a");
        ed.handle_key(code(KeyCode::Enter));
        ed.handle_key(ch('c'));
        type_str(&mut ed, "z");
        ed.handle_key(code(KeyCode::Esc)); // multi-Normal, 3 carets
        assert_eq!(ed.carets().len(), 3);
        ed.handle_key(ch('l')); // a stray key collapses to the primary, then acts
        assert!(ed.carets().is_empty());
        assert_eq!(ed.mode, Mode::Normal);
    }

    fn visual_over(ed: &mut Editor, right: usize) {
        ed.handle_key(ch('v'));
        for _ in 0..right {
            ed.handle_key(ch('l'));
        }
    }

    #[test]
    fn space_y_copies_the_selection_and_leaves_the_local_register() {
        let mut ed = Editor::new(None, "hello world", false);
        visual_over(&mut ed, 2);
        ed.handle_key(ch('y')); // the register holds "hel", locally
        assert_eq!(ed.take_clipboard_request(), None);
        ed.handle_key(ch('0'));
        visual_over(&mut ed, 4);
        ed.handle_key(ch(' '));
        assert_eq!(ed.mode_str(), "VIS");
        assert!(ed.menu_open());
        ed.handle_key(ch('y'));
        assert_eq!(
            ed.take_clipboard_request(),
            Some(ClipboardRequest::Copy("hello".to_string()))
        );
        assert_eq!(ed.mode, Mode::Normal);
        assert_eq!(ed.selection(), None);
        ed.handle_key(ch('p')); // plain p is still the local register
        assert_eq!(ed.text.content(), "hellhelo world");
    }

    #[test]
    fn several_selections_join_with_lf() {
        let mut ed = Editor::new(None, "foo bar foo", false);
        ed.handle_key(ch('%'));
        ed.handle_key(ch('s'));
        type_str(&mut ed, "foo");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.carets().len(), 2);
        ed.handle_key(ch(' '));
        ed.handle_key(ch('y'));
        assert_eq!(
            ed.take_clipboard_request(),
            Some(ClipboardRequest::Copy("foo\nfoo".to_string()))
        );
    }

    #[test]
    fn space_y_with_nothing_selected_asks_nothing() {
        let mut ed = Editor::new(None, "hello", false);
        ed.handle_key(ch(' '));
        ed.handle_key(ch('y'));
        assert_eq!(ed.take_clipboard_request(), None);
        assert_eq!(ed.mode, Mode::Normal);
    }

    #[test]
    fn the_menu_over_a_selection_closes_back_to_it() {
        for key in [code(KeyCode::Esc), ch(' '), ch('z')] {
            let mut ed = Editor::new(None, "hello", false);
            visual_over(&mut ed, 2);
            ed.handle_key(ch(' '));
            assert!(ed.selection().is_some(), "a menu takes no selection away");
            ed.handle_key(key);
            assert_eq!(ed.mode, Mode::Visual);
            assert_eq!(ed.selection(), Some(((0, 0), (0, 2))));
        }
    }

    #[test]
    fn space_p_asks_and_the_text_lands_as_one_undo_step() {
        let mut ed = Editor::new(None, "ab", false);
        ed.handle_key(ch('l'));
        ed.handle_key(ch(' '));
        ed.handle_key(ch('p'));
        let into = ed.buffer_id();
        assert_eq!(ed.take_clipboard_request(), Some(ClipboardRequest::Paste(into)));
        assert_eq!(ed.text.content(), "ab", "nothing lands before it arrives");
        assert!(ed.paste_text(into, "1\n2"));
        assert_eq!(ed.text.content(), "a1\n2b");
        assert!(ed.modified);
        ed.handle_key(ch('u'));
        assert_eq!(ed.text.content(), "ab");
    }

    #[test]
    fn a_read_only_buffer_neither_asks_for_a_paste_nor_takes_one() {
        let mut ed = Editor::new(None, "ab", true);
        ed.handle_key(ch(' '));
        ed.handle_key(ch('p'));
        assert_eq!(ed.take_clipboard_request(), None);
        assert!(!ed.paste_text(ed.buffer_id(), "x"));
        assert_eq!(ed.text.content(), "ab");
        assert!(!ed.modified);
        // Reading is what a read-only buffer is for, so copying still works.
        visual_over(&mut ed, 1);
        ed.handle_key(ch(' '));
        ed.handle_key(ch('y'));
        assert_eq!(
            ed.take_clipboard_request(),
            Some(ClipboardRequest::Copy("ab".to_string()))
        );
    }

    #[test]
    fn a_paste_that_arrives_at_a_prompt_changes_nothing() {
        let mut ed = Editor::new(None, "ab", false);
        ed.handle_key(ch(':'));
        assert!(!ed.paste_text(ed.buffer_id(), "x"));
        assert_eq!(ed.text.content(), "ab");
        assert_eq!(ed.command_buf(), Some(":"));
    }

    #[test]
    fn a_paste_lands_while_typing_and_drops_a_selection_it_moved() {
        let mut ed = Editor::new(None, "ab", false);
        ed.handle_key(ch('i'));
        assert!(ed.paste_text(ed.buffer_id(), "x"));
        assert_eq!(ed.mode, Mode::Insert);
        ed.handle_key(code(KeyCode::Esc));
        visual_over(&mut ed, 1);
        assert!(ed.paste_text(ed.buffer_id(), "y"));
        assert_eq!(ed.mode, Mode::Normal);
        assert_eq!(ed.selection(), None);
    }

    fn ask_for_a_paste(ed: &mut Editor) -> BufferId {
        ed.handle_key(ch(' '));
        ed.handle_key(ch('p'));
        match ed.take_clipboard_request() {
            Some(ClipboardRequest::Paste(into)) => into,
            other => panic!("not a paste: {:?}", other),
        }
    }

    #[test]
    fn a_paste_lands_in_the_buffer_that_asked_or_nowhere() {
        let mut ed = Editor::new(Some("a".into()), "aa", false);
        let into = ask_for_a_paste(&mut ed);
        ed.open_buffer(Some("b".into()), "bb");
        assert!(!ed.paste_text(into, "x"));
        assert_eq!(ed.text.content(), "bb");
        assert!(!ed.modified);
        assert_eq!(
            ed.status.as_deref(),
            Some("clipboard: the buffer that asked is not showing; nothing pasted")
        );
        ed.prev_buffer();
        assert!(ed.paste_text(into, "x"), "it is back where it was asked");
        assert_eq!(ed.text.content(), "xaa");
    }

    #[test]
    fn an_answer_waiting_when_the_next_paste_is_taken_goes_to_who_asked_it() {
        let mut ed = Editor::new(Some("a".into()), "aa", false);
        let mut askers = PasteAskers::default();
        askers.asked(ask_for_a_paste(&mut ed));
        ed.open_buffer(Some("b".into()), "bb");
        askers.asked(ask_for_a_paste(&mut ed));

        let first = askers.answered().expect("the first asker");
        assert!(!ed.paste_text(first, "from a's request"));
        assert_eq!(ed.text.content(), "bb", "a's answer does not land in b");
        assert!(!ed.modified);

        let second = askers.answered().expect("the second asker");
        assert!(ed.paste_text(second, "x"));
        assert_eq!(ed.text.content(), "xbb");
        assert!(askers.answered().is_none());
    }

    #[test]
    fn the_buffer_that_moves_into_a_closed_ones_place_is_not_the_one_that_asked() {
        let mut ed = Editor::new(Some("a".into()), "aa", false);
        ed.open_buffer(Some("b".into()), "bb");
        ed.open_buffer(Some("c".into()), "cc");
        ed.prev_buffer();
        let into = ask_for_a_paste(&mut ed);
        ed.close_buffer(false);
        assert_eq!(ed.text.content(), "cc");
        assert!(!ed.paste_text(into, "x"));
        assert_eq!(ed.text.content(), "cc");
        assert!(!ed.modified);
    }

    #[test]
    fn an_empty_paste_changes_nothing() {
        let mut ed = Editor::new(None, "ab", false);
        let rev = ed.text.rev();
        assert!(!ed.paste_text(ed.buffer_id(), ""));
        assert_eq!(ed.text.rev(), rev);
        assert!(!ed.modified);
        assert_eq!(ed.status.as_deref(), Some("clipboard: it is empty; nothing pasted"));
        ed.handle_key(ch('u'));
        assert_eq!(ed.text.content(), "ab");
    }

    #[test]
    fn a_second_clipboard_key_in_a_burst_says_so_and_keeps_the_first() {
        let mut ed = Editor::new(None, "hello", false);
        visual_over(&mut ed, 1);
        ed.handle_key(ch(' '));
        ed.handle_key(ch('y'));
        ed.handle_key(ch(' '));
        ed.handle_key(ch('p'));
        assert_eq!(
            ed.status.as_deref(),
            Some("clipboard: still busy with the last request")
        );
        visual_over(&mut ed, 1);
        ed.handle_key(ch(' '));
        ed.handle_key(ch('y'));
        assert_eq!(ed.mode, Mode::Visual, "the selection is still there to copy");
        assert_eq!(
            ed.take_clipboard_request(),
            Some(ClipboardRequest::Copy("he".to_string()))
        );
    }

    #[test]
    fn a_copy_exports_crlf_and_cr_as_lf() {
        let mut ed = Editor::new(None, "one\r\ntwo\rthree", false);
        ed.handle_key(ch('%'));
        ed.handle_key(ch(' '));
        ed.handle_key(ch('y'));
        assert_eq!(
            ed.take_clipboard_request(),
            Some(ClipboardRequest::Copy("one\ntwo\nthree".to_string()))
        );
        assert_eq!(ed.text.content(), "one\r\ntwo\rthree", "the buffer is not changed");
    }

    // The keys usr/kaua-term-probe/src/stopped_nora.rs sends: its last check counts whole
    // words, so these are what keeps them whole.
    fn append(ed: &mut Editor, text: &str) {
        ed.handle_key(ch('A'));
        type_str(ed, text);
        ed.handle_key(code(KeyCode::Esc));
    }

    fn copy_the_first_five(ed: &mut Editor) -> Option<ClipboardRequest> {
        ed.handle_key(ch('0'));
        visual_over(ed, 4);
        ed.handle_key(ch(' '));
        ed.handle_key(ch('y'));
        ed.take_clipboard_request()
    }

    #[test]
    fn the_stopped_copy_probes_words_stay_whole() {
        let mut ed = Editor::new(None, "", false);
        append(&mut ed, "bravo");
        assert_eq!(
            copy_the_first_five(&mut ed),
            Some(ClipboardRequest::Copy("bravo".to_string()))
        );
        append(&mut ed, "charlie");
        append(&mut ed, "delta");
        assert_eq!(ed.text.content(), "bravocharliedelta");
    }

    #[test]
    fn the_stopped_copy_probes_paste_lands_past_what_it_copied() {
        let mut ed = Editor::new(None, "", false);
        append(&mut ed, "alpha");
        copy_the_first_five(&mut ed);
        append(&mut ed, "");
        let into = ask_for_a_paste(&mut ed);
        assert!(ed.paste_text(into, "alpha"));
        assert_eq!(ed.text.content(), "alphaalpha");
    }

    #[test]
    fn previous_buffer_moved_to_capital_n() {
        let mut ed = Editor::new(Some("a".to_string()), "", false);
        ed.open_buffer(Some("b".to_string()), "");
        assert_eq!(ed.filename.as_deref(), Some("b"));
        ed.handle_key(ch(' '));
        ed.handle_key(ch('N'));
        assert_eq!(ed.filename.as_deref(), Some("a"));
    }

    #[test]
    fn d_deletes_all_selections() {
        let mut ed = Editor::new(None, "foo bar foo", false);
        ed.handle_key(ch('%'));
        ed.handle_key(ch('s'));
        type_str(&mut ed, "foo");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.carets().len(), 2);
        ed.handle_key(ch('d')); // delete every selection, stay in multi-Normal
        assert_eq!(ed.text.content(), " bar ");
        assert_eq!(ed.mode, Mode::Normal);
        assert_eq!(ed.carets().len(), 2); // carets preserved at the deletion points
        ed.handle_key(ch(',')); // collapse to single
        assert!(ed.carets().is_empty());
    }

    // -- find-char + match-bracket ---------------------------------------

    #[test]
    fn find_char_forward_then_repeat() {
        let mut ed = Editor::new(None, "abcabc", false);
        ed.handle_key(ch('f'));
        ed.handle_key(ch('c'));
        assert_eq!(ed.text.cursor(), (0, 2));
        ed.handle_key(ch(';')); // repeat forward
        assert_eq!(ed.text.cursor(), (0, 5));
        ed.handle_key(ch(',')); // repeat reversed
        assert_eq!(ed.text.cursor(), (0, 2));
    }

    #[test]
    fn find_till_and_backward() {
        let mut ed = Editor::new(None, "a.b.c", false);
        ed.handle_key(ch('t'));
        ed.handle_key(ch('.')); // just before the first '.' (col 1) -> col 0
        assert_eq!(ed.text.cursor(), (0, 0));
        ed.text.move_end();
        ed.handle_key(ch('F'));
        ed.handle_key(ch('a')); // back onto 'a' at col 0
        assert_eq!(ed.text.cursor(), (0, 0));
    }

    #[test]
    fn match_bracket_jumps_both_ways() {
        let mut ed = Editor::new(None, "(a (b) c)", false);
        ed.handle_key(ch('m'));
        ed.handle_key(ch('m'));
        assert_eq!(ed.text.cursor(), (0, 8)); // '(' at 0 -> matching ')' at 8
        ed.handle_key(ch('m'));
        ed.handle_key(ch('m'));
        assert_eq!(ed.text.cursor(), (0, 0)); // ')' at 8 -> '(' at 0
    }

    #[test]
    fn match_bracket_across_lines() {
        let mut ed = Editor::new(None, "{\n  x\n}", false);
        ed.handle_key(ch('m'));
        ed.handle_key(ch('m'));
        assert_eq!(ed.text.cursor(), (2, 0)); // '{' (0,0) -> '}' (2,0)
    }

    // -- word motions (w / W / e / b) -------------------------------------

    #[test]
    fn word_motions_are_punctuation_aware() {
        let mut ed = Editor::new(None, "foo.bar baz", false);
        ed.handle_key(ch('w'));
        assert_eq!(ed.text.cursor(), (0, 3)); // small w stops at "."
        ed.handle_key(ch('e'));
        assert_eq!(ed.text.cursor(), (0, 6)); // e -> end of "bar"
        ed.handle_key(ch('W'));
        assert_eq!(ed.text.cursor(), (0, 8)); // W (WORD) -> "baz"
        ed.handle_key(ch('b'));
        assert_eq!(ed.text.cursor(), (0, 4)); // b -> start of "bar"
    }

    #[test]
    fn visual_e_extends_to_word_end() {
        let mut ed = Editor::new(None, "foo bar", false);
        ed.handle_key(ch('v'));
        ed.handle_key(ch('e'));
        assert_eq!(ed.selection(), Some(((0, 0), (0, 2)))); // "foo"
    }

    // -- text objects (mi<o> / ma<o>) -------------------------------------

    #[test]
    fn text_object_inside_parens() {
        let mut ed = Editor::new(None, "foo(bar)baz", false);
        ed.text.set_cursor(0, 5); // inside, on 'a'
        ed.handle_key(ch('m'));
        ed.handle_key(ch('i'));
        ed.handle_key(ch('('));
        assert_eq!(ed.mode, Mode::Visual);
        assert_eq!(ed.selection(), Some(((0, 4), (0, 6)))); // "bar"
    }

    #[test]
    fn text_object_around_braces() {
        let mut ed = Editor::new(None, "a{bc}d", false);
        ed.text.set_cursor(0, 2); // inside
        ed.handle_key(ch('m'));
        ed.handle_key(ch('a'));
        ed.handle_key(ch('{'));
        assert_eq!(ed.selection(), Some(((0, 1), (0, 4)))); // "{bc}"
    }

    #[test]
    fn text_object_inside_word() {
        let mut ed = Editor::new(None, "foo bar", false);
        ed.text.set_cursor(0, 5); // in "bar"
        ed.handle_key(ch('m'));
        ed.handle_key(ch('i'));
        ed.handle_key(ch('w'));
        assert_eq!(ed.selection(), Some(((0, 4), (0, 6)))); // "bar"
    }

    #[test]
    fn text_object_quotes() {
        let mut ed = Editor::new(None, "say \"hi\" now", false);
        ed.text.set_cursor(0, 6); // inside the quotes
        ed.handle_key(ch('m'));
        ed.handle_key(ch('i'));
        ed.handle_key(ch('"'));
        assert_eq!(ed.selection(), Some(((0, 5), (0, 6)))); // "hi"
    }

    #[test]
    fn text_object_change_replaces_inside() {
        // mi( then c replaces the parens content (the headline use).
        let mut ed = Editor::new(None, "f(xy)", false);
        ed.text.set_cursor(0, 2); // on 'x'
        ed.handle_key(ch('m'));
        ed.handle_key(ch('i'));
        ed.handle_key(ch('('));
        ed.handle_key(ch('c')); // change selection -> Insert
        assert_eq!(ed.mode, Mode::Insert);
        assert_eq!(ed.text.content(), "f()");
        type_str(&mut ed, "Z");
        assert_eq!(ed.text.content(), "f(Z)");
    }

    #[test]
    fn text_object_empty_pair_is_a_noop() {
        let mut ed = Editor::new(None, "f()", false);
        ed.text.set_cursor(0, 1); // on '('
        ed.handle_key(ch('m'));
        ed.handle_key(ch('i'));
        ed.handle_key(ch('(')); // nothing inside -> no selection, stays Normal
        assert_eq!(ed.mode, Mode::Normal);
        assert_eq!(ed.selection(), None);
    }

    // -- count prefix (3w / 5j / 2d / {n}G) -------------------------------

    #[test]
    fn count_repeats_a_motion() {
        let mut ed = Editor::new(None, "alpha beta gamma delta", false);
        ed.handle_key(ch('3'));
        ed.handle_key(ch('w')); // 3 words forward
        assert_eq!(ed.text.cursor(), (0, 17)); // "delta"
    }

    #[test]
    fn count_resets_after_use() {
        let mut ed = Editor::new(None, "abcdefghij", false);
        ed.handle_key(ch('3'));
        ed.handle_key(ch('l')); // (0,3)
        ed.handle_key(ch('l')); // count was consumed -> +1 -> (0,4)
        assert_eq!(ed.text.cursor(), (0, 4));
    }

    #[test]
    fn multi_digit_count_and_zero_is_a_digit_mid_count() {
        let mut ed = Editor::new(None, "0123456789abc", false);
        ed.handle_key(ch('1'));
        ed.handle_key(ch('0')); // count = 10 (0 is a digit mid-count)
        ed.handle_key(ch('l'));
        assert_eq!(ed.text.cursor(), (0, 10));
    }

    #[test]
    fn bare_zero_is_move_home() {
        let mut ed = Editor::new(None, "hello", false);
        ed.handle_key(ch('$')); // end
        ed.handle_key(ch('0')); // home (no count in progress)
        assert_eq!(ed.text.cursor(), (0, 0));
    }

    #[test]
    fn count_deletes_n_lines_one_undo() {
        let mut ed = Editor::new(None, "a\nb\nc\nd", false);
        ed.handle_key(ch('2'));
        ed.handle_key(ch('d')); // delete 2 lines
        assert_eq!(ed.text.content(), "c\nd");
        ed.handle_key(ch('u')); // one undo reverts both
        assert_eq!(ed.text.content(), "a\nb\nc\nd");
    }

    #[test]
    fn count_x_deletes_n_chars() {
        let mut ed = Editor::new(None, "abcdef", false);
        ed.handle_key(ch('3'));
        ed.handle_key(ch('x'));
        assert_eq!(ed.text.content(), "def");
    }

    #[test]
    fn count_g_jumps_to_line_else_top_bottom() {
        let mut ed = Editor::new(None, "1\n2\n3\n4\n5", false);
        ed.handle_key(ch('3'));
        ed.handle_key(ch('G')); // -> line 3
        assert_eq!(ed.text.cursor(), (2, 0));
        ed.handle_key(ch('G')); // bare -> bottom
        assert_eq!(ed.text.cursor().0, 4);
        ed.handle_key(ch('g')); // gg -> top (the goto prefix, 8e-2c)
        ed.handle_key(ch('g'));
        assert_eq!(ed.text.cursor().0, 0);
    }

    // -- :help manual buffer + the corner hint ----------------------------

    #[test]
    fn help_command_opens_readonly_manual() {
        let mut ed = Editor::new(None, "", false); // pristine
        type_str(&mut ed, ":help");
        ed.handle_key(code(KeyCode::Enter));
        // Added a buffer (never replaced the pristine one), now read-only.
        assert_eq!(ed.buffer_count(), 2);
        assert!(ed.readonly);
        assert_eq!(ed.mode_str(), "VIEW");
        assert!(ed.text.content().contains("Quick Reference"));
        assert!(ed.text.content().contains("MULTI-CURSOR"));
        // The manual covers the debugger dashboard + the baked demo (drift guard:
        // a binding change must keep the help accurate).
        assert!(ed.text.content().contains("DEBUG DASHBOARD"));
        assert!(ed.text.content().contains("-- kernel --"));
        assert!(ed.text.content().contains("nora-demo"));
    }

    #[test]
    fn help_is_not_duplicated() {
        let mut ed = Editor::new(None, "", false);
        type_str(&mut ed, ":help");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.buffer_count(), 2);
        // ':' + command mode work in a read-only buffer; a second :help no-ops.
        type_str(&mut ed, ":help");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.buffer_count(), 2);
    }

    #[test]
    fn readonly_q_closes_buffer_when_multiple() {
        let mut ed = Editor::new(Some("work".to_string()), "my work", false);
        type_str(&mut ed, ":help");
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.buffer_count(), 2);
        ed.handle_key(ch('q')); // close help, return to work (do NOT quit nora)
        assert!(!ed.quit);
        assert_eq!(ed.buffer_count(), 1);
        assert!(!ed.readonly);
        assert_eq!(ed.text.content(), "my work");
    }

    #[test]
    fn readonly_q_quits_a_lone_view() {
        let mut ed = Editor::new(None, "abc", true); // nora -R, single buffer
        ed.handle_key(ch('q'));
        assert!(ed.quit);
    }

    #[test]
    fn show_hint_only_on_a_pristine_buffer() {
        let mut ed = Editor::new(None, "", false);
        assert!(ed.show_hint()); // pristine: unnamed, empty, unmodified, Normal
        ed.handle_key(ch('i'));
        assert!(!ed.show_hint()); // Insert mode -- you are working now
        type_str(&mut ed, "z");
        ed.handle_key(code(KeyCode::Esc));
        assert!(!ed.show_hint()); // modified
        // A named buffer never shows it.
        let named = Editor::new(Some("f".to_string()), "", false);
        assert!(!named.show_hint());
    }

    // -- the language-server surface (8e-2c) ------------------------------

    fn ctrl(c: char) -> KeyEvent {
        KeyEvent::with(KeyCode::Char(c), kaua::event::Mods::CTRL)
    }

    fn diag(line: usize, col: usize, msg: &str) -> crate::diag::LineDiag {
        crate::diag::LineDiag {
            line,
            col,
            end_col: col,
            severity: crate::diag::Severity::Error,
            message: msg.to_string(),
        }
    }

    #[test]
    fn goto_prefix_gg_ge_and_gd() {
        let mut ed = Editor::new(None, "1\n2\n3", false);
        ed.handle_key(ch('G')); // bottom
        assert_eq!(ed.text.cursor().0, 2);
        ed.handle_key(ch('g'));
        ed.handle_key(ch('g'));
        assert_eq!(ed.text.cursor().0, 0);
        ed.handle_key(ch('g'));
        ed.handle_key(ch('e'));
        assert_eq!(ed.text.cursor().0, 2);
        // `gd` raises the request; it does NOT move the cursor itself (the
        // answer is asynchronous).
        let before = ed.text.cursor();
        ed.handle_key(ch('g'));
        ed.handle_key(ch('d'));
        assert_eq!(ed.take_lsp_request(), Some(LspRequest::Definition));
        assert_eq!(ed.text.cursor(), before);
        // Taken once.
        assert_eq!(ed.take_lsp_request(), None);
    }

    #[test]
    fn goto_prefix_unknown_key_cancels_without_acting() {
        let mut ed = Editor::new(None, "1\n2\n3", false);
        ed.handle_key(ch('G'));
        ed.handle_key(ch('g'));
        ed.handle_key(ch('z')); // not a goto target
        // Neither moved nor requested -- and crucially not treated as a fresh
        // normal-mode `z` either.
        assert_eq!(ed.text.cursor().0, 2);
        assert_eq!(ed.take_lsp_request(), None);
        // The prefix is spent: a following `g` starts a NEW prefix.
        ed.handle_key(ch('g'));
        ed.handle_key(ch('g'));
        assert_eq!(ed.text.cursor().0, 0);
    }

    #[test]
    fn count_g_still_goes_to_a_line_despite_the_prefix() {
        let mut ed = Editor::new(None, "1\n2\n3\n4\n5", false);
        ed.handle_key(ch('3'));
        ed.handle_key(ch('g')); // an explicit count binds directly
        assert_eq!(ed.text.cursor(), (2, 0));
    }

    #[test]
    fn bracket_d_walks_diagnostics_and_echoes_the_message() {
        let mut ed = Editor::new(None, "a\nb\nc\nd\ne", false);
        ed.diags.set(alloc::vec![
            diag(1, 0, "first"),
            diag(3, 0, "second"),
        ]);
        ed.handle_key(ch(']'));
        ed.handle_key(ch('d'));
        assert_eq!(ed.text.cursor().0, 1);
        assert_eq!(ed.status.as_deref(), Some("first"));
        ed.handle_key(ch(']'));
        ed.handle_key(ch('d'));
        assert_eq!(ed.text.cursor().0, 3);
        // Wraps forward.
        ed.handle_key(ch(']'));
        ed.handle_key(ch('d'));
        assert_eq!(ed.text.cursor().0, 1);
        // And backward.
        ed.handle_key(ch('['));
        ed.handle_key(ch('d'));
        assert_eq!(ed.text.cursor().0, 3);
    }

    #[test]
    fn bracket_d_with_no_diagnostics_says_so_and_stays_put() {
        let mut ed = Editor::new(None, "a\nb", false);
        ed.handle_key(ch('j'));
        ed.handle_key(ch(']'));
        ed.handle_key(ch('d'));
        assert_eq!(ed.text.cursor().0, 1);
        assert_eq!(ed.status.as_deref(), Some("no diagnostics"));
    }

    #[test]
    fn a_diagnostic_column_lands_the_cursor_in_char_coordinates() {
        // The regression for the byte-vs-char column mismatch: with a
        // multi-byte character before the span, a BYTE column would overshoot.
        // "aé" is 3 bytes but 2 chars, so a diagnostic at char column 2 is the
        // 'x' -- a byte column 2 would be inside 'é'.
        let mut ed = Editor::new(None, "aéx", false);
        ed.diags.set(alloc::vec![diag(0, 2, "here")]);
        ed.handle_key(ch(']'));
        ed.handle_key(ch('d'));
        assert_eq!(ed.text.cursor(), (0, 2));
        assert_eq!(ed.text.char_at(0, 2), Some('x'));
    }

    #[test]
    fn diagnostic_past_the_buffer_end_clamps_rather_than_escaping() {
        let mut ed = Editor::new(None, "a\nb", false);
        // The server is a version behind: it published against a longer file.
        ed.diags.set(alloc::vec![diag(99, 40, "stale")]);
        ed.handle_key(ch(']'));
        ed.handle_key(ch('d'));
        let (row, col) = ed.text.cursor();
        assert!(row < ed.text.line_count());
        assert!(col <= ed.text.char_len(row));
    }

    #[test]
    fn k_requests_hover_and_the_next_key_dismisses_it() {
        let mut ed = Editor::new(None, "abc", false);
        ed.handle_key(ch('K'));
        assert_eq!(ed.take_lsp_request(), Some(LspRequest::Hover));
        // A tab in a server's text is room, where one of the buffer is a letter.
        ed.show_hover("func F(\n\tx int) error".to_string());
        assert_eq!(ed.hover(), Some("func F(\n    x int) error"));
        // The dismissing key STILL does its job -- hover never costs a stroke.
        ed.handle_key(ch('l'));
        assert_eq!(ed.hover(), None);
        assert_eq!(ed.text.cursor(), (0, 1));
    }

    #[test]
    fn an_empty_hover_answer_reports_instead_of_opening_a_blank_box() {
        let mut ed = Editor::new(None, "abc", false);
        ed.show_hover("   \n\n".to_string());
        assert_eq!(ed.hover(), None);
        assert_eq!(ed.status.as_deref(), Some("no hover information"));
    }

    fn cand(label: &str, insert: &str) -> Candidate {
        Candidate {
            label: label.to_string(),
            detail: None,
            insert: insert.to_string(),
        }
    }

    #[test]
    fn ctrl_n_in_insert_requests_completion() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch('i'));
        type_str(&mut ed, "fm");
        ed.handle_key(ctrl('n'));
        assert_eq!(ed.take_lsp_request(), Some(LspRequest::Completion));
        // The ctrl key did not type an 'n'.
        assert_eq!(ed.text.content(), "fm");
    }

    #[test]
    fn accepting_a_completion_replaces_the_typed_prefix() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch('i'));
        type_str(&mut ed, "fmt.Pri");
        ed.show_completion(alloc::vec![cand("Println", "Println")]);
        assert!(ed.completion_state().is_some());
        ed.handle_key(code(KeyCode::Enter));
        // The prefix is the word chars only -- `fmt.` is not swallowed.
        assert_eq!(ed.text.content(), "fmt.Println");
        assert_eq!(ed.mode, Mode::Insert);
        // One undo reverts the whole completion, not half of it.
        ed.handle_key(code(KeyCode::Esc));
        ed.handle_key(ch('u'));
        assert_eq!(ed.text.content(), "fmt.Pri");
    }

    #[test]
    fn completion_selection_wraps_and_esc_cancels() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch('i'));
        type_str(&mut ed, "P");
        ed.show_completion(alloc::vec![cand("Print", "Print"), cand("Println", "Println")]);
        assert_eq!(ed.completion_state().map(|(_, s)| s), Some(0));
        ed.handle_key(ctrl('n'));
        assert_eq!(ed.completion_state().map(|(_, s)| s), Some(1));
        ed.handle_key(ctrl('n')); // wraps
        assert_eq!(ed.completion_state().map(|(_, s)| s), Some(0));
        ed.handle_key(ctrl('p')); // wraps backwards
        assert_eq!(ed.completion_state().map(|(_, s)| s), Some(1));
        ed.handle_key(code(KeyCode::Esc));
        assert!(ed.completion_state().is_none());
        assert_eq!(ed.mode, Mode::Insert);
        assert_eq!(ed.text.content(), "P"); // nothing inserted
    }

    #[test]
    fn typing_through_the_completion_popup_closes_it_and_types() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch('i'));
        type_str(&mut ed, "P");
        ed.show_completion(alloc::vec![cand("Print", "Print")]);
        ed.handle_key(ch('r'));
        assert!(ed.completion_state().is_none());
        // The key was not swallowed: the stale list closes AND the char lands.
        assert_eq!(ed.text.content(), "Pr");
    }

    #[test]
    fn an_empty_or_late_completion_answer_never_opens_a_popup() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch('i'));
        ed.show_completion(Vec::new());
        assert!(ed.completion_state().is_none());
        assert_eq!(ed.status.as_deref(), Some("no completions"));
        // A late answer arriving after the user left Insert is dropped: it
        // would otherwise complete into a mode that never asked.
        ed.handle_key(code(KeyCode::Esc));
        assert_eq!(ed.mode, Mode::Normal);
        ed.show_completion(alloc::vec![cand("Print", "Print")]);
        assert!(ed.completion_state().is_none());
        assert_eq!(ed.mode, Mode::Normal);
    }

    #[test]
    fn jump_to_moves_within_the_current_file() {
        let mut ed = Editor::new(Some("a.go".to_string()), "1\n2\n3\n4", false);
        ed.jump_to(Some("a.go".to_string()), 2, 0);
        assert_eq!(ed.text.cursor(), (2, 0));
        assert_eq!(ed.take_request(), None); // no file op needed
        // A None path means "wherever we are".
        ed.jump_to(None, 3, 0);
        assert_eq!(ed.text.cursor(), (3, 0));
    }

    #[test]
    fn a_cross_file_jump_opens_then_positions() {
        let mut ed = Editor::new(Some("a.go".to_string()), "x", false);
        ed.jump_to(Some("b.go".to_string()), 2, 1);
        // The editor cannot read the file; it asks the binary to.
        assert_eq!(ed.take_request(), Some(Request::Open("b.go".to_string())));
        // The cursor lands once the buffer exists.
        ed.open_buffer(Some("b.go".to_string()), "aa\nbb\ncc");
        assert_eq!(ed.text.cursor(), (2, 1));
        // The parked jump is spent -- a later unrelated open must not inherit it.
        ed.open_buffer(Some("c.go".to_string()), "zz\nyy\nxx");
        assert_eq!(ed.text.cursor(), (0, 0));
    }

    #[test]
    fn jump_to_open_basename_moves_cursor_in_the_active_buffer() {
        // A debugger frame's host DWARF path shares the basename of the open guest
        // buffer -> move the cursor in place, no new buffer (the single-file case).
        let mut ed = Editor::new(Some("/goroot/demo/nora-demo.go".to_string()), "0\n1\n2\n3\n", false);
        assert!(ed.jump_to_open_basename("nora-demo.go", 2, 0));
        assert_eq!(ed.text.cursor(), (2, 0));
        assert_eq!(ed.buffer_count(), 1);
        assert_eq!(ed.take_request(), None); // no Open request raised
    }

    #[test]
    fn jump_to_open_basename_switches_to_a_matching_open_buffer() {
        let mut ed = Editor::new(Some("/x/a.go".to_string()), "a0\na1\n", false);
        ed.open_buffer(Some("/y/b.go".to_string()), "b0\nb1\nb2\n"); // active becomes b.go
        assert!(ed.jump_to_open_basename("a.go", 1, 0));
        assert_eq!(ed.filename.as_deref(), Some("/x/a.go")); // switched back to a.go
        assert_eq!(ed.text.cursor(), (1, 0));
        assert_eq!(ed.buffer_count(), 2); // no new buffer
    }

    #[test]
    fn jump_to_open_basename_absent_source_is_false_and_opens_nothing() {
        let mut ed = Editor::new(Some("/goroot/demo/nora-demo.go".to_string()), "0\n1\n", false);
        assert!(!ed.jump_to_open_basename("proc.go", 5, 0)); // a stdlib frame, not open
        assert_eq!(ed.buffer_count(), 1); // no blank buffer created
        assert_eq!(ed.take_request(), None);
    }

    #[test]
    fn a_completion_mode_with_no_candidates_fails_closed_into_insert() {
        // The mode and the list must agree; if they ever drift, a keypress
        // must not divide by zero.
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(ch('i'));
        ed.show_completion(alloc::vec![cand("Print", "Print")]);
        ed.completion.clear(); // simulate the drift
        ed.handle_key(ctrl('n'));
        assert_eq!(ed.mode, Mode::Insert);
    }

    #[test]
    fn a_buffer_switch_drops_hover_and_completion() {
        let mut ed = Editor::new(Some("a.go".to_string()), "abc", false);
        ed.show_hover("about a.go".to_string());
        assert!(ed.hover().is_some());
        ed.open_buffer(Some("b.go".to_string()), "def");
        // Overlays describe a position in the file we just left.
        assert!(ed.hover().is_none());
        assert!(ed.completion_state().is_none());
    }

    // -- the debugger dashboard (8f-2) --------------------------------------

    fn dbg_view() -> DebugView {
        DebugView {
            status: "stopped: breakpoint at main.parkLoop".to_string(),
            frames: alloc::vec![crate::debug::StackRow::go(
                "main.parkLoop".to_string(),
                "child.go:23".to_string(),
            )],
            locals: alloc::vec![crate::debug::VarRow {
                name: "i".to_string(),
                value: "3".to_string(),
                depth: 0,
                expandable: false,
                expanded: false,
            }],
            goroutines: alloc::vec![crate::debug::GoroutineRow {
                id: 1,
                state: "running".to_string(),
            }],
            console: alloc::vec!["stopped".to_string()],
        }
    }

    #[test]
    fn the_dashboard_is_collapsed_until_a_view_is_pushed() {
        let mut ed = Editor::new(Some("m.go".to_string()), "package main", false);
        assert!(!ed.debugging());
        assert!(ed.debug_view().is_none());
        ed.set_debug_view(Some(dbg_view()));
        assert!(ed.debugging());
        // Opening focuses the source buffer (NORA-IDE-UX section 2.2).
        assert_eq!(ed.dash().focus, DashPane::Editor);
        ed.set_debug_view(None);
        assert!(!ed.debugging());
    }

    #[test]
    fn a_mid_session_refresh_keeps_the_current_focus() {
        // A stop pushes a fresh view; it must not yank focus off the tile the
        // user was reading.
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        ed.handle_key(code(KeyCode::Tab)); // focus Variables
        assert_eq!(ed.dash().focus, DashPane::Variables);
        ed.set_debug_view(Some(dbg_view())); // a later stop refreshes the data
        assert_eq!(ed.dash().focus, DashPane::Variables);
    }

    #[test]
    fn follow_debug_marks_and_follows_the_stopped_line() {
        // The DWARF source path is the host build path, so the match is by
        // basename against the open (guest-path) buffer.
        let mut ed = Editor::new(
            Some("/goroot/demo/nora-demo.go".to_string()),
            "a\nb\nc\nd\ne",
            false,
        );
        ed.follow_debug("nora-demo.go", 3);
        assert_eq!(ed.debug_line_row(), Some(3));
        assert_eq!(ed.text.cursor().0, 3); // followed: cursor at the stopped line
        // A stop in a DIFFERENT file does not mark this buffer (nor move here).
        ed.follow_debug("other.go", 1);
        assert_eq!(ed.debug_line_row(), None);
        assert_eq!(ed.text.cursor().0, 3);
        // Back to this file: marked + followed again; then cleared on resume.
        ed.follow_debug("nora-demo.go", 2);
        assert_eq!(ed.debug_line_row(), Some(2));
        ed.clear_debug_line();
        assert_eq!(ed.debug_line_row(), None);
    }

    #[test]
    fn tab_cycles_dashboard_focus_only_while_debugging() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        // Not debugging: Tab is inert in Normal (no session to focus).
        ed.handle_key(code(KeyCode::Tab));
        assert!(!ed.debugging());
        assert_eq!(ed.mode, Mode::Normal);

        ed.set_debug_view(Some(dbg_view()));
        ed.handle_key(code(KeyCode::Tab));
        assert_eq!(ed.dash().focus, DashPane::Variables);
        ed.handle_key(code(KeyCode::Tab));
        assert_eq!(ed.dash().focus, DashPane::CallStack);
        ed.handle_key(code(KeyCode::Tab));
        assert_eq!(ed.dash().focus, DashPane::Goroutines);
        ed.handle_key(code(KeyCode::Tab));
        assert_eq!(ed.dash().focus, DashPane::Console);
        ed.handle_key(code(KeyCode::Tab)); // wraps back to the editor
        assert_eq!(ed.dash().focus, DashPane::Editor);
    }

    // -- the navigable dashboard (8f-2b-1) ---------------------------------

    fn dbg_view_n(frames: usize, locals: usize, gors: usize) -> DebugView {
        DebugView {
            status: "stopped".to_string(),
            frames: (0..frames)
                .map(|i| crate::debug::StackRow::go(
                    alloc::format!("f{}", i),
                    alloc::format!("m.go:{}", i),
                ))
                .collect(),
            locals: (0..locals)
                .map(|i| crate::debug::VarRow {
                    name: alloc::format!("v{}", i),
                    value: i.to_string(),
                    depth: 0,
                    expandable: false,
                    expanded: false,
                })
                .collect(),
            goroutines: (0..gors)
                .map(|i| crate::debug::GoroutineRow {
                    id: i as i64,
                    state: "running".to_string(),
                })
                .collect(),
            console: alloc::vec!["x".to_string()],
        }
    }

    /// Focus a specific tile by cycling Tab from the editor.
    fn focus_tile(ed: &mut Editor, target: DashPane) {
        for _ in 0..6 {
            if ed.dash().focus == target {
                return;
            }
            ed.handle_key(code(KeyCode::Tab));
        }
        panic!("could not reach {:?}", target);
    }

    #[test]
    fn dashboard_j_k_move_the_focused_tiles_selection() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view_n(3, 0, 0)));
        focus_tile(&mut ed, DashPane::CallStack);
        assert_eq!(ed.dash().stack_sel, 0);
        ed.handle_key(ch('j'));
        assert_eq!(ed.dash().stack_sel, 1);
        ed.handle_key(ch('j'));
        ed.handle_key(ch('j')); // clamps at the last row (2)
        assert_eq!(ed.dash().stack_sel, 2);
        ed.handle_key(ch('k'));
        assert_eq!(ed.dash().stack_sel, 1);
        ed.handle_key(ch('g')); // top
        assert_eq!(ed.dash().stack_sel, 0);
        ed.handle_key(ch('G')); // bottom
        assert_eq!(ed.dash().stack_sel, 2);
    }

    #[test]
    fn dashboard_selection_clamps_when_the_data_shrinks() {
        // A stop shrinks the stack under a stale selection; the next move clamps
        // to the live row count first, so the selection can never point off the
        // end.
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view_n(3, 0, 0)));
        focus_tile(&mut ed, DashPane::CallStack);
        ed.handle_key(ch('G')); // stack_sel = 2
        assert_eq!(ed.dash().stack_sel, 2);
        ed.set_debug_view(Some(dbg_view_n(1, 0, 0))); // refresh: one frame now
        ed.handle_key(ch('j')); // clamp 2 -> 0 (max), then +1 -> stays 0
        assert_eq!(ed.dash().stack_sel, 0);
    }

    #[test]
    fn dashboard_h_l_toggle_the_locals_group_from_row_0() {
        // Per-node expand (8f-2b-3): `h`/`l` act on the row under the cursor. The
        // group toggle lives on row 0; a plain (non-expandable) leaf is inert.
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view_n(0, 2, 0))); // two plain leaves
        focus_tile(&mut ed, DashPane::Variables);
        assert!(ed.dash().locals_expanded);
        // On a plain leaf, `h`/`l` do nothing (no children, not the group).
        ed.handle_key(ch('j'));
        assert_eq!(ed.dash().var_sel, 1);
        ed.handle_key(ch('h'));
        assert!(ed.dash().locals_expanded); // still open
        assert_eq!(ed.take_dap_request(), None); // a plain leaf raises no request
        // Back on the group row, `h` collapses it.
        ed.handle_key(ch('k'));
        assert_eq!(ed.dash().var_sel, 0);
        ed.handle_key(ch('h'));
        assert!(!ed.dash().locals_expanded);
        assert_eq!(ed.dash().var_sel, 0);
        ed.handle_key(ch('j')); // only the group node -> no move
        assert_eq!(ed.dash().var_sel, 0);
        ed.handle_key(ch('l')); // expand again
        assert!(ed.dash().locals_expanded);
        ed.handle_key(ch('j'));
        assert_eq!(ed.dash().var_sel, 1);
    }

    #[test]
    fn dashboard_l_h_on_an_expandable_variable_raise_expand_and_collapse() {
        // A variable row whose value is structured (expandable): `l`/`h` raise
        // ExpandVar/CollapseVar with the flattened variable index (var_sel - 1),
        // which the host resolves against its own tree + fetches lazily.
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        let mut dv = dbg_view_n(1, 0, 0);
        dv.locals = alloc::vec![crate::debug::VarRow {
            name: "p".to_string(),
            value: "*main.T".to_string(),
            depth: 0,
            expandable: true,
            expanded: false,
        }];
        ed.set_debug_view(Some(dv));
        focus_tile(&mut ed, DashPane::Variables);
        // Row 0 = the "locals" group; row 1 = the expandable variable.
        ed.handle_key(ch('j'));
        assert_eq!(ed.dash().var_sel, 1);
        ed.handle_key(ch('l'));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::ExpandVar(0)));
        ed.handle_key(ch('h'));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::CollapseVar(0)));
    }

    #[test]
    fn dashboard_l_h_step_the_console_tabs() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view_n(1, 1, 1)));
        focus_tile(&mut ed, DashPane::Console);
        assert_eq!(ed.dash().console_tab, 0); // Program
        ed.handle_key(ch('l'));
        assert_eq!(ed.dash().console_tab, 1); // Debug
        ed.handle_key(ch('h'));
        assert_eq!(ed.dash().console_tab, 0);
    }

    #[test]
    fn dashboard_esc_returns_focus_to_the_editor() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view_n(2, 0, 0)));
        focus_tile(&mut ed, DashPane::CallStack);
        ed.handle_key(code(KeyCode::Esc));
        assert_eq!(ed.dash().focus, DashPane::Editor);
    }

    #[test]
    fn dashboard_keys_are_inert_over_a_focused_editor() {
        // A session is live but the editor holds focus: `j` is an ordinary text
        // motion (moves the cursor down), never a tile move. This is the whole
        // no-regression contract -- editing is unchanged while debugging.
        let mut ed = Editor::new(Some("m.go".to_string()), "one\ntwo", false);
        ed.set_debug_view(Some(dbg_view_n(2, 0, 0)));
        assert_eq!(ed.dash().focus, DashPane::Editor);
        ed.handle_key(ch('j'));
        assert_eq!(ed.text.cursor().0, 1); // the buffer cursor moved down
        assert_eq!(ed.dash().stack_sel, 0); // the tile selection did not move
    }

    #[test]
    fn dashboard_enter_on_the_call_stack_raises_select_frame() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view_n(3, 0, 0)));
        focus_tile(&mut ed, DashPane::CallStack);
        ed.handle_key(ch('j')); // stack_sel = 1
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::SelectFrame(1)));
    }

    #[test]
    fn dashboard_enter_on_goroutines_raises_select_goroutine() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view_n(1, 0, 3)));
        focus_tile(&mut ed, DashPane::Goroutines);
        ed.handle_key(ch('G')); // gor_sel = 2 (last)
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::SelectGoroutine(2)));
    }

    #[test]
    fn dashboard_enter_clamps_a_stale_selection_before_selecting() {
        // The stack shrinks under a bottom-pinned selection; Enter must name a
        // live row (the clamp), never the stale off-the-end index.
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view_n(3, 0, 0)));
        focus_tile(&mut ed, DashPane::CallStack);
        ed.handle_key(ch('G')); // stack_sel = 2
        ed.set_debug_view(Some(dbg_view_n(1, 0, 0))); // refresh: one frame now
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::SelectFrame(0)));
    }

    #[test]
    fn dashboard_enter_is_inert_on_the_variables_and_console_tiles() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view_n(1, 2, 1)));
        focus_tile(&mut ed, DashPane::Variables);
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.take_dap_request(), None);
        focus_tile(&mut ed, DashPane::Console);
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.take_dap_request(), None);
    }

    #[test]
    fn dashboard_enter_is_inert_over_an_empty_tile() {
        // No frames to select: Enter raises nothing (never an out-of-range index).
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view_n(0, 0, 1)));
        focus_tile(&mut ed, DashPane::CallStack);
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.take_dap_request(), None);
    }

    #[test]
    fn dashboard_enter_over_a_focused_editor_raises_no_request() {
        // A live session but the editor holds focus: Enter is an ordinary text
        // key, never a tile action -- the no-regression contract for editing
        // while debugging.
        let mut ed = Editor::new(Some("m.go".to_string()), "one\ntwo", false);
        ed.set_debug_view(Some(dbg_view_n(2, 0, 0)));
        assert_eq!(ed.dash().focus, DashPane::Editor);
        ed.handle_key(code(KeyCode::Enter));
        assert_eq!(ed.take_dap_request(), None);
    }

    // -- the debugger hot-keys (8f-2c-1) -----------------------------------

    /// A bare function key (no modifiers).
    fn fkey(n: u8) -> KeyEvent {
        code(KeyCode::F(n))
    }

    #[test]
    fn f_keys_drive_the_debug_loop_while_a_session_is_live() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        ed.handle_key(fkey(5));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::Continue));
        ed.handle_key(fkey(10));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::Next));
        ed.handle_key(fkey(11));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::Step));
    }

    #[test]
    fn shift_f_keys_step_out_and_stop() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        ed.handle_key(KeyEvent::with(KeyCode::F(11), kaua::event::Mods::SHIFT));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::StepOut));
        ed.handle_key(KeyEvent::with(KeyCode::F(5), kaua::event::Mods::SHIFT));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::Kill));
    }

    #[test]
    fn the_hot_keys_fire_while_a_sidebar_tile_is_focused() {
        // Muscle memory: F5 continues whether the editor or a tile has focus (the
        // hot-key check precedes the tile-nav redirect). A hot-key is not a focus
        // change, so the tile the user was reading stays focused.
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        focus_tile(&mut ed, DashPane::Variables);
        ed.handle_key(fkey(5));
        assert_eq!(ed.take_dap_request(), Some(DapRequest::Continue));
        assert_eq!(ed.dash().focus, DashPane::Variables);
    }

    #[test]
    fn f_keys_are_inert_without_a_session() {
        // No session -> the F-keys are ordinary unbound Normal-mode keys: no
        // debug command, no edit, no mode change.
        let mut ed = Editor::new(Some("m.go".to_string()), "abc", false);
        assert!(!ed.debugging());
        ed.handle_key(fkey(5));
        ed.handle_key(fkey(10));
        assert_eq!(ed.take_dap_request(), None);
        assert_eq!(ed.text.content(), "abc"); // buffer untouched
        assert_eq!(ed.mode, Mode::Normal);
    }

    #[test]
    fn hot_keys_do_not_fire_in_insert_mode() {
        // Deliberately Normal-mode-only: while typing code, F5 must not step the
        // debuggee. (Esc first -- the daily-driver debug view is Normal anyway.)
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        ed.handle_key(ch('i'));
        assert_eq!(ed.mode, Mode::Insert);
        ed.handle_key(fkey(5));
        assert_eq!(ed.take_dap_request(), None);
    }

    // -- the [Space]d debug submenu + panel toggles (8f-2c-2) --------------

    /// Open the `[Space]d` debug submenu (assumes a live session).
    fn open_debug_menu(ed: &mut Editor) {
        ed.handle_key(ch(' ')); // [Space] -> the root which-key menu
        ed.handle_key(ch('d')); // d -> the debug submenu
    }

    #[test]
    fn space_d_opens_the_debug_submenu_only_while_debugging() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        // No session: [Space]d reports rather than opening the submenu.
        open_debug_menu(&mut ed);
        assert_eq!(ed.mode, Mode::Normal);
        assert!(!ed.menu_open());
        // With a session it enters the submenu.
        ed.set_debug_view(Some(dbg_view()));
        open_debug_menu(&mut ed);
        assert_eq!(ed.mode, Mode::DebugMenu);
        assert!(ed.menu_open());
    }

    #[test]
    fn the_debug_submenu_lists_the_panel_toggles() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        open_debug_menu(&mut ed);
        let keys: Vec<char> = ed.menu_entries().iter().map(|(k, _)| *k).collect();
        assert!(keys.contains(&'v') && keys.contains(&'c') && keys.contains(&'z'));
        assert!(keys.contains(&'e'));
        // The root menu's entries are NOT shown in the submenu.
        assert!(!keys.contains(&'f')); // 'f' = the root file picker
    }

    #[test]
    fn the_debug_submenu_toggles_the_panels() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        assert!(ed.dash().show_sidebar && ed.dash().show_console && !ed.dash().zoom);
        open_debug_menu(&mut ed);
        ed.handle_key(ch('v'));
        assert!(!ed.dash().show_sidebar);
        assert_eq!(ed.mode, Mode::Normal); // a which-key key runs + closes
        open_debug_menu(&mut ed);
        ed.handle_key(ch('c'));
        assert!(!ed.dash().show_console);
        open_debug_menu(&mut ed);
        ed.handle_key(ch('z'));
        assert!(ed.dash().zoom);
    }

    #[test]
    fn hiding_a_focused_panel_returns_focus_to_the_editor() {
        // Hiding the sidebar while one of its tiles is focused must not strand
        // the focus on an invisible pane.
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        focus_tile(&mut ed, DashPane::CallStack);
        open_debug_menu(&mut ed); // [Space] reaches the menu from a focused tile
        ed.handle_key(ch('v'));
        assert!(!ed.dash().show_sidebar);
        assert_eq!(ed.dash().focus, DashPane::Editor);
    }

    #[test]
    fn tab_skips_a_hidden_panel() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        open_debug_menu(&mut ed);
        ed.handle_key(ch('c')); // hide the console
        assert!(!ed.dash().show_console);
        // Tab from Goroutines wraps straight to the editor, skipping the console.
        focus_tile(&mut ed, DashPane::Goroutines);
        ed.handle_key(code(KeyCode::Tab));
        assert_eq!(ed.dash().focus, DashPane::Editor);
    }

    #[test]
    fn the_debug_submenu_e_opens_the_print_command_line() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        open_debug_menu(&mut ed);
        ed.handle_key(ch('e'));
        assert_eq!(ed.command_buf(), Some(":print "));
    }

    #[test]
    fn the_debug_submenu_is_esc_dismissable() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        open_debug_menu(&mut ed);
        assert_eq!(ed.mode, Mode::DebugMenu);
        ed.handle_key(code(KeyCode::Esc));
        assert_eq!(ed.mode, Mode::Normal);
        assert!(ed.dash().show_sidebar); // no toggle happened
    }

    #[test]
    fn a_new_session_resets_the_panel_toggles() {
        let mut ed = Editor::new(Some("m.go".to_string()), "x", false);
        ed.set_debug_view(Some(dbg_view()));
        open_debug_menu(&mut ed);
        ed.handle_key(ch('v')); // hide the sidebar this session
        assert!(!ed.dash().show_sidebar);
        ed.set_debug_view(None); // session ends
        ed.set_debug_view(Some(dbg_view())); // a fresh session
        assert!(ed.dash().show_sidebar); // the full dashboard is back
        assert!(!ed.dash().zoom);
    }
}
