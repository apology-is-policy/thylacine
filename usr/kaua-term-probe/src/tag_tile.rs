//! A tile whose program is the pane's tag, as halcyond hosts it: nobody typed its name at a
//! prompt. Driven by tools/interactive/tag-tile.exp.
//!
//! A program there needs from its host what a shell gives the programs it starts: a terminal
//! that is its session's, so that a resize, ^C and the hangup reach it, and for an editor its
//! keys one by one. The shell that runs it adds two things: a program that ^Z has stopped
//! leaves a prompt behind it, and an editor whose pane is closed hears of that and keeps what
//! was not saved. And it reads nothing into the words. Each is looked at by itself.
use crate::nora_tile::{Result, Tile, ENDED, PROMPT};
use ::alloc::{format, string::String, vec::Vec};
use libhalcyon::tag::tile_command;
use libthyla_rs::{
    env,
    fs::{self, File},
    io::{Read, Write},
    t_putstr,
    time::{monotonic_ns, sleep, Duration},
};

const FILE: &str = "tag-tile.txt";
const LINES: usize = 200;
const WORD: &str = "typed-in-a-tag";

/// A pane with this tag.
fn host(tag: &str) -> Result<Tile> {
    let home = env::var("HOME").ok_or("no home")?;
    Tile::host(80, 24, &tile_command(tag, Some(&home)))
}

fn line(n: usize) -> String {
    format!("line-{:03}", n)
}

/// The text from its first line, and in the last row the mode.
fn fills(t: &Tile, mode: &str) -> bool {
    t.row(t.rows - 1).contains(mode) && (1..t.rows - 1).all(|r| t.row(r).contains(&line(r + 1)))
}

fn look(name: &str, seen: Result) -> bool {
    t_putstr(&match seen {
        Ok(()) => format!("tag-tile: {}: yes\n", name),
        Err(why) => format!("tag-tile: {}: NO, {}\n", name, why),
    });
    seen.is_ok()
}

/// The same of a tile that is still there. If something is wrong, what it shows goes to the log.
fn look_at(tile: &Tile, name: &str, seen: Result) -> bool {
    let rows = if seen.is_err() { tile.rows } else { 0 };
    for r in (0..rows).filter(|r| !tile.row(*r).trim().is_empty()) {
        t_putstr(&format!("tag-tile: row {}: {:?}\n", r, tile.row(r).trim_end()));
    }
    look(name, seen)
}

/// The tile ends by itself, since its program has.
fn ends(tile: &mut Tile) -> Result {
    let limit = monotonic_ns() + 5_000_000_000;
    while monotonic_ns() < limit {
        match tile.listen() {
            Ok(()) => {}
            Err(ENDED) => return Ok(()),
            broken => return broken,
        }
    }
    Err("the program is still there")
}

/// And it says how the program ended.
fn ends_with(tile: &mut Tile, status: i32) -> Result {
    ends(tile)?;
    match tile.exit {
        Some(s) if s == status => Ok(()),
        Some(_) => Err("another status"),
        None => Err("no status"),
    }
}

fn editor(path: &str) -> Result<bool> {
    let mut tile = host(&format!("nora {}", path))?;
    let up = tile.until("no editor", |t| fills(t, " NOR "));
    let mut good = look_at(&tile, "an editor fills its tile", up);
    let keys = tile.type_text(&format!("i{}", WORD)).and_then(|()| {
        tile.until("the keys do not reach it one by one", |t| {
            fills(t, " INS ") && t.row(0).contains(WORD)
        })
    });
    good &= look_at(&tile, "it gets its keys", keys);
    let size = tile.resize(100, 40).and_then(|()| {
        tile.until("it draws for the size it started with", |t| {
            fills(t, " INS ")
        })
    });
    good &= look_at(&tile, "it follows its tile's size", size);
    let quit = tile
        .type_text("\x1b")
        .and_then(|()| sleep(Duration::from_millis(300)).map_err(|_| "sleep"))
        .and_then(|()| tile.type_text(":q!\r"))
        .and_then(|()| ends_with(&mut tile, 0));
    good &= look_at(&tile, "the tile ends with it", quit);
    let _ = tile.end(quit.is_err());
    Ok(good)
}

/// A program that reads lines, and leaves ^C at its default. The line is typed at once, with
/// Enter as the key gives it: the terminal is the program's before the program is there.
fn reader() -> Result<bool> {
    let mut tile = host("cat")?;
    let echo = tile.type_text("a-line\r").and_then(|()| {
        tile.until("no line comes back", |t| {
            (0..t.rows).filter(|r| t.row(*r).contains("a-line")).count() == 2
        })
    });
    let mut good = look_at(&tile, "a program that reads lines gets them", echo);
    let gone = tile.type_text("\x03").and_then(|()| ends(&mut tile));
    good &= look_at(&tile, "^C ends it", gone);
    let _ = tile.end(gone.is_err());
    Ok(good)
}

/// The words are the program's as they stand, whatever the shell's language makes of them.
fn words() -> Result<bool> {
    let mut tile = host("echo one;two $HOME 'a * | cat")?;
    let said = tile.until("something else came out", |t| {
        t.row(0).trim_end() == "one;two $HOME 'a * | cat"
    });
    let good = look_at(&tile, "its words stay words", said);
    let _ = tile.end(said.is_err());
    Ok(good)
}

/// What halcyond gets to know of the end, and where a program starts.
fn statuses() -> Result<bool> {
    let home = env::var("HOME").ok_or("no home")?;
    let runs = [
        ("its status is the tile's", "false", 1, ""),
        ("a program that is not there says so", "no-such-program x", 127, "ut: no-such-program: no such file or namespace entry"),
        ("it starts in the home", "pwd", 0, home.as_str()),
    ];
    let mut good = true;
    for (name, tag, status, says) in runs {
        let mut tile = host(tag)?;
        let gone = ends_with(&mut tile, status);
        let said = match tile.row(0).trim_end() == says {
            true => Ok(()),
            false => Err("something else came out"),
        };
        good &= look_at(&tile, name, gone.and(said));
        let _ = tile.end(gone.is_err());
    }
    Ok(good)
}

/// A stopped program leaves a shell, which goes on when the program has ended. The program
/// reads nothing: a read that waits when ^Z comes is not taken back, and gets the shell's keys.
fn stopped() -> Result<bool> {
    const JOB: &str = "debug-child fgtick";
    const TICK: &str = "FGTICK";
    fn at(t: &Tile, words: &str) -> Option<usize> {
        (0..t.rows).find(|r| t.row(*r).trim_end() == words)
    }
    fn prompt_is_last(t: &Tile) -> bool {
        let last = (0..t.rows).rev().find(|r| !t.row(*r).trim().is_empty());
        last.is_some_and(|r| t.row(r).contains(PROMPT))
    }
    let mut tile = host(JOB)?;
    let stop = tile
        .until("it does not hold the terminal", |t| at(t, TICK).is_some())
        .and_then(|()| match (0..tile.rows).any(|r| tile.row(r).contains(PROMPT)) {
            false => tile.type_text("\x1a"),
            true => Err("a prompt before anything was stopped"),
        })
        .and_then(|()| {
            tile.until("no prompt", |t| {
                prompt_is_last(t)
                    && (0..t.rows).any(|r| t.row(r).contains("Stopped") && t.row(r).contains(JOB))
            })
        });
    let mut good = look_at(&tile, "^Z leaves a prompt", stop);
    let again = tile
        .type_text("fg\r")
        .and_then(|()| {
            // It ticks only while the terminal is its own.
            tile.until("it does not go on", |t| {
                at(t, JOB).is_some_and(|named| (named..t.rows).any(|r| t.row(r).trim_end() == TICK))
            })
        })
        .and_then(|()| tile.type_text("\x03"))
        .and_then(|()| tile.until("no prompt behind its end", prompt_is_last));
    good &= look_at(&tile, "it goes on, and the shell after it", again);
    let gone = tile.type_text("exit\r").and_then(|()| ends(&mut tile));
    good &= look_at(&tile, "the shell ends the tile", gone);
    let _ = tile.end(gone.is_err());
    Ok(good)
}

/// The pane is closed over a text that was not saved.
fn closed(path: &str) -> Result<bool> {
    let kept = format!("{}.nora-kept", path);
    let _ = fs::remove_file(&kept);
    let mut tile = host(&format!("nora {}", path))?;
    let typed = tile.until("no editor", |t| fills(t, " NOR ")).and_then(|()| {
        tile.type_text(&format!("i{}", WORD))?;
        tile.until("no text", |t| t.row(0).contains(WORD))
    });
    // The editor holds the terminal still, and hears of the end by it.
    let gone = look("a closed pane takes its terminal along", tile.hang_up());
    let limit = monotonic_ns() + 5_000_000_000;
    let mut text = String::new();
    while typed.is_ok() && !text.contains(WORD) && monotonic_ns() < limit {
        let _ = sleep(Duration::from_millis(50));
        text.clear();
        let _ = File::open(&kept).and_then(|mut f| f.read_to_string(&mut text));
    }
    let _ = fs::remove_file(&kept);
    let seen = match text.contains(WORD) {
        true => Ok(()),
        false => typed.and(Err("the text is gone")),
    };
    Ok(gone & look("an editor whose pane is closed keeps its text", seen))
}

fn test() -> Result<bool> {
    let path = format!("{}/{}", env::var("HOME").ok_or("no home")?, FILE);
    let text: String = (1..=LINES).map(|n| line(n) + "\n").collect();
    File::create(&path)
        .and_then(|mut f| f.write_all(text.as_bytes()))
        .map_err(|_| "the file to edit")?;
    // Its own directory would be the home without the shell's doing.
    env::set_current_dir("/").map_err(|_| "leave the home")?;
    let seen = editor(&path);
    let after = closed(&path);
    let _ = fs::remove_file(&path);
    Ok(seen? & after? & reader()? & words()? & statuses()? & stopped()?)
}

pub fn run() -> i64 {
    match test() {
        Ok(true) => {
            t_putstr("tag-tile: PASS -- a tag's program has its terminal\n");
            0
        }
        Ok(false) => {
            t_putstr("tag-tile: FAIL -- a tag's program lacks what a shell would give it\n");
            1
        }
        Err(why) => {
            t_putstr(&format!("tag-tile: FAIL -- {}\n", why));
            1
        }
    }
}
