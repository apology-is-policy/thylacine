//! nora in a tile whose size changes (kaua::query::read_winsize), driven by
//! tools/interactive/nora-tile.exp. A tile is a kaua-term on two pipes with ut in it, as
//! halcyond makes one, and nora is started by typing its name.
//!
//! /dev/winsize is the console's size and never a tile's, so an editor that asks it after a
//! resize draws for the wrong terminal. A tile with more rows than the console shows that in
//! the place of the status row. In one with fewer rows the surplus is cut off at the last row
//! and looks right, so there the view has to follow the cursor. When nora has ended the shell
//! goes on below the line that started it, and knows how wide the tile is now. A line that
//! wraps stands in its editor while the tile gets wider and narrower: the terminal cuts its rows
//! anew, and the shell has to find it again. (Where it goes
//! on was wrong when nora saved the cursor on the alternate screen, over the shell's. It saves
//! none in a tile any more, so vt's own tests are what holds the terminal to a slot per screen.)
use ::alloc::{format, string::String, vec, vec::Vec};
use kaua_term::{
    wire::{encode_input, parse_record, FrameDecoder, Input},
    Control, Record,
};
use libthyla_rs::{
    env,
    fs::{self, File},
    io::{Read, Write},
    process::{pipe, Child, Command, Stdio},
    time::{monotonic_ns, sleep, Duration},
    *,
};

pub(crate) type Result<T = ()> = core::result::Result<T, &'static str>;

pub(crate) const PATIENCE_NS: u64 = 10_000_000_000;
const TICK_MS: i32 = 50;
const LINES: usize = 200;
pub(crate) const PROMPT: char = '\u{22a2}';
const FILE: &str = "nora-tile.txt";
/// No tile of this probe is larger.
const MAX_ROWS: usize = 128;
const MAX_COLS: usize = 256;

pub(crate) struct Tile {
    child: Child,
    down: File,
    up: File,
    frames: FrameDecoder,
    pub(crate) cells: Vec<char>,
    cols: usize,
    pub(crate) rows: usize,
    /// The status that the terminal gave for its program.
    pub(crate) exit: Option<i32>,
}

/// What `listen` says when there is no more to hear.
pub(crate) const ENDED: &str = "the tile has ended";
/// How long halcyond waits for the terminal of a closed pane before it kills it.
const GRACE_NS: u64 = 2_000_000_000;

impl Tile {
    pub(crate) fn start(cols: u16, rows: u16) -> Result<Self> {
        Self::host(cols, rows, &[String::from("/bin/ut")])
    }

    /// A tile with this command in it.
    pub(crate) fn host(cols: u16, rows: u16, argv: &[String]) -> Result<Self> {
        let (up, up_end) = pipe().map_err(|_| "the pipe up")?;
        let (down_end, down) = pipe().map_err(|_| "the pipe down")?;
        let mut command = Command::new("/bin/kaua-term");
        command
            .arg(format!("{}", cols))
            .arg(format!("{}", rows))
            .args(argv)
            .stdin(Stdio::File(down_end))
            .stdout(Stdio::File(up_end));
        let child = command.spawn().map_err(|_| "spawn a tile")?;
        Ok(Self {
            child,
            down,
            up,
            frames: FrameDecoder::new(),
            cells: vec![' '; MAX_ROWS * MAX_COLS],
            cols: cols as usize,
            rows: rows as usize,
            exit: None,
        })
    }

    fn send(&mut self, input: &Input) -> Result {
        let mut wire = Vec::new();
        encode_input(input, &mut wire);
        self.down.write_all(&wire).map_err(|_| "write to the tile")
    }

    pub(crate) fn type_text(&mut self, text: &str) -> Result {
        self.send(&Input::Text(text.as_bytes().to_vec()))
    }

    pub(crate) fn resize(&mut self, cols: u16, rows: u16) -> Result {
        // What stood there is no evidence for what is drawn next.
        self.cells.fill(' ');
        self.cols = cols as usize;
        self.rows = rows as usize;
        self.send(&Input::Resize { cols, rows })
    }

    /// Takes what the tile has drawn, waiting one tick for it.
    pub(crate) fn listen(&mut self) -> Result {
        let mut p = TPollFd {
            fd: self.up.as_raw_fd(),
            events: T_POLLIN,
            revents: 0,
        };
        // SAFETY: one valid entry.
        if unsafe { t_poll(&mut p, 1, TICK_MS) } <= 0 {
            return Ok(());
        }
        let mut chunk = [0u8; 4096];
        match self.up.read(&mut chunk) {
            Ok(0) | Err(_) => return Err(ENDED),
            Ok(n) => self.frames.push(&chunk[..n]),
        }
        while let Some(frame) = self.frames.next_frame() {
            let (tag, body) = frame.map_err(|_| "a frame of the tile")?;
            match parse_record(tag, &body) {
                Ok(Record::CellDiff { changed, .. }) => {
                    for (r, c, cell) in changed {
                        let (r, c) = (r as usize, c as usize);
                        if r < MAX_ROWS && c < MAX_COLS {
                            self.cells[r * MAX_COLS + c] = cell.ch;
                        }
                    }
                }
                Ok(Record::Control(Control::Exit(status))) => self.exit = Some(status),
                _ => {}
            }
        }
        Ok(())
    }

    pub(crate) fn row(&self, r: usize) -> String {
        self.cells[r * MAX_COLS..(r + 1) * MAX_COLS].iter().collect()
    }

    pub(crate) fn until(&mut self, why: &'static str, done: impl Fn(&Self) -> bool) -> Result {
        let limit = monotonic_ns().saturating_add(PATIENCE_NS);
        while !done(self) {
            if monotonic_ns() >= limit {
                return Err(why);
            }
            self.listen()?;
        }
        Ok(())
    }

    /// nora fills the tile: the text from its first line, and the status in the last row, with
    /// the cursor's line and column against the right edge.
    fn is_filled(&self) -> bool {
        let edge = (self.rows - 1) * MAX_COLS + self.cols;
        self.row(self.rows - 1).contains("NOR")
            && self.cells[edge - 4..edge] == ['1', ':', '1', ' ']
            && (0..self.rows - 1).all(|r| self.row(r).contains(&line(r + 1)))
    }

    /// The shell asks for the next command right below the line that started nora.
    fn is_back(&self) -> bool {
        (1..self.rows).any(|r| {
            let above = self.row(r - 1);
            above.contains(PROMPT) && above.contains(FILE) && self.row(r).contains(PROMPT)
        })
    }

    /// What stands in the tile, without the ends of its rows.
    fn text(&self) -> String {
        (0..self.rows).map(|r| self.row(r).chars().take(self.cols).collect::<String>()).collect()
    }

    fn shows(&self, n: usize) -> bool {
        (0..self.rows - 1).any(|r| self.row(r).contains(&line(n)))
    }

    /// The shell ends with the pipe. A nora that is still there would keep the terminal and its
    /// host alive, so after a failure the host is killed, and both read the end of their input.
    pub(crate) fn end(self, failed: bool) -> Result {
        let Self {
            mut child,
            down,
            up,
            ..
        } = self;
        if failed {
            let _ = child.kill();
        }
        drop(down);
        drop(up);
        child.wait().map(|_| ()).map_err(|_| "wait for the tile")
    }

    /// The pane is closed: the terminal ends by itself, whatever still holds it.
    pub(crate) fn hang_up(self) -> Result {
        let Self {
            mut child,
            down,
            up: _up,
            ..
        } = self;
        drop(down);
        let limit = monotonic_ns().saturating_add(GRACE_NS);
        while monotonic_ns() < limit {
            match child.try_wait() {
                Ok(None) => {
                    let _ = sleep(Duration::from_millis(20));
                }
                Ok(Some(_)) => return Ok(()),
                Err(_) => return Err("wait for the tile"),
            }
        }
        let _ = child.kill();
        let _ = child.wait();
        Err("it stays until it is killed")
    }
}

fn line(n: usize) -> String {
    format!("line-{:03}", n)
}

pub(crate) fn console() -> Result<String> {
    let mut f = File::open("/dev/winsize").map_err(|_| "open /dev/winsize")?;
    let mut buf = [0u8; 32];
    let n = f.read(&mut buf).map_err(|_| "read /dev/winsize")?;
    Ok(String::from_utf8_lossy(&buf[..n]).trim().into())
}

fn test() -> Result {
    let console = console()?;
    t_putstr(&format!("nora-tile: the console says `{}`\n", console));
    let rows: usize = console
        .rsplit(' ')
        .next()
        .and_then(|r| r.parse().ok())
        .unwrap_or(0);
    // Without a size nobody can take it for the tile's.
    if rows == 0 {
        return Err("the console has no size");
    }
    if rows + 10 > MAX_ROWS || rows < 30 {
        return Err("no tile is both larger and smaller than this console");
    }

    let path = format!("{}/{}", env::var("HOME").ok_or("no home")?, FILE);
    let mut text = String::new();
    for n in 1..=LINES {
        text.push_str(&line(n));
        text.push('\n');
    }
    File::create(&path)
        .and_then(|mut f| f.write_all(text.as_bytes()))
        .map_err(|_| "the file to edit")?;

    let seen = Tile::start(80, 24).and_then(|mut tile| {
        let seen = edit(&mut tile, &path, rows);
        let ended = tile.end(seen.is_err());
        seen.and(ended)
    });
    let _ = fs::remove_file(&path);
    seen?;
    t_putstr("nora-tile: PASS -- nora draws for its tile, larger or smaller than the console\n");
    Ok(())
}

fn edit(tile: &mut Tile, path: &str, rows: usize) -> Result {
    tile.until("no prompt in the tile", |t| {
        t.cells.iter().any(|c| *c == PROMPT)
    })?;
    tile.type_text(&format!("nora {}\n", path))?;
    tile.until("nora does not fill the tile it starts in", Tile::is_filled)?;

    let taller = rows as u16 + 10;
    tile.resize(100, taller)?;
    tile.until("nora does not fill a tile with more rows than the console", Tile::is_filled)?;

    tile.resize(60, 12)?;
    tile.until("nora does not fill a tile with fewer rows than the console", Tile::is_filled)?;
    // Line 21 is outside this tile and inside the console.
    tile.type_text("jjjjjjjjjjjjjjjjjjjj")?;
    tile.until("the view does not follow the cursor in the small tile", |t| t.shows(21))?;

    tile.type_text(":q!\r")?;
    tile.until("the shell does not go on below the line that started nora", Tile::is_back)?;

    // A line that is longer than this tile and shorter than the one the shell started in. Its
    // editor draws it anew for each key, and with a wrong width not over the last drawing.
    const TYPED: usize = 64;
    for _ in 0..TYPED {
        tile.type_text("Q")?;
        tile.listen()?;
    }
    tile.type_text("Z")?;
    let count = |t: &Tile, x: char| t.cells.iter().filter(|c| **c == x).count();
    tile.until("the shell does not know the width of the tile it is back in", |t| {
        t.cells.contains(&'Z') && count(t, 'Q') == TYPED
    })?;

    // The key comes behind the size, so with its letter there the shell has drawn the line again.
    let prompts = count(&*tile, PROMPT);
    for (cols, key) in [(100, 'Y'), (30, 'X'), (60, 'W')] {
        tile.resize(cols, 12)?;
        tile.type_text(&String::from(key))?;
        tile.until("a line that wraps is not found again in a tile of another width", |t| {
            let whole = count(t, 'Q') == TYPED && count(t, PROMPT) == prompts;
            whole && t.cells.contains(&key) && t.text().contains(FILE)
        })?;
    }
    Ok(())
}

pub fn run() -> i64 {
    match test() {
        Ok(()) => 0,
        Err(why) => {
            t_putstr(&format!("nora-tile: FAIL -- {}\n", why));
            1
        }
    }
}
