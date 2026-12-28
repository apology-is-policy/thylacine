// A test's script: what a person at the Mac does with the window, read line by line from a pipe while the
// app runs. The script keeps the time: a step is taken when its line comes.
//   down <key> [<flags>]     a key goes down; <key> is its code (kVK_*), <flags> NSEvent's modifiers, all in hex
//   up <key> [<flags>]       and up
//   flags <key> <flags>      a modifier's own key goes down or up; <flags> are the modifiers down after it
//   move <x>,<y>             the pointer to a pixel of the guest's screen, with the modifiers of the last `flags`;
//                            drag the same with the button down
//   press <x>,<y>            the left button goes down there; release: and up
//   size <w>x<h>             the window's content, in points
//   dump <file>              the window's picture as a PPM
use std::fs::File;
use std::io::{BufRead, BufReader};
use std::path::PathBuf;

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Hand {
    Down,
    Up,
    Flags,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Mouse {
    Move,
    Drag,
    Press,
    Release,
}

#[derive(Debug, PartialEq)]
pub enum Step {
    Key(Hand, u16, usize),
    Mouse(Mouse, u32, u32, usize),
    Size(f64, f64),
    Dump(String),
}

impl Step {
    pub fn of(line: &str) -> Option<Step> {
        let (what, rest) = line.split_once(' ')?;
        let hex = |s: &str| usize::from_str_radix(s, 16).ok();
        let key = |hand, needs_flags: bool| {
            let (code, flags) = match rest.split_once(' ') {
                Some((code, flags)) => (code, hex(flags)?),
                None if needs_flags => return None,
                None => (rest, 0),
            };
            Some(Step::Key(hand, u16::from_str_radix(code, 16).ok()?, flags))
        };
        let at = |how| {
            let (x, y) = rest.split_once(',')?;
            Some(Step::Mouse(how, x.parse().ok()?, y.parse().ok()?, 0))
        };
        match what {
            "down" => key(Hand::Down, false),
            "up" => key(Hand::Up, false),
            "flags" => key(Hand::Flags, true),
            "move" => at(Mouse::Move),
            "drag" => at(Mouse::Drag),
            "press" => at(Mouse::Press),
            "release" => at(Mouse::Release),
            "size" => {
                let (w, h) = rest.split_once('x')?;
                let (w, h) = (w.parse::<u32>().ok()?, h.parse::<u32>().ok()?);
                (w > 0 && h > 0).then_some(Step::Size(w.into(), h.into()))
            }
            "dump" => (!rest.is_empty()).then(|| Step::Dump(rest.into())),
            _ => None,
        }
    }
}

/// Reads the pipe to its end, and has each step taken by `play`. The open waits for the script's end of it.
pub fn follow(path: PathBuf, play: impl Fn(Step) + Send + 'static) {
    std::thread::Builder::new()
        .name("script".into())
        .spawn(move || {
            let file = match File::open(&path) {
                Ok(file) => file,
                Err(e) => return eprintln!("script: {}: {e}", path.display()),
            };
            let mut down = 0;
            for line in BufReader::new(file).split(b'\n') {
                let line = match line {
                    Ok(line) => String::from_utf8_lossy(&line).into_owned(),
                    Err(e) => return eprintln!("script: {e}"),
                };
                match Step::of(&line) {
                    Some(Step::Mouse(how, x, y, _)) => play(Step::Mouse(how, x, y, down)),
                    Some(step) => {
                        if let Step::Key(Hand::Flags, _, flags) = step {
                            down = flags;
                        }
                        play(step)
                    }
                    None => eprintln!("script: not a step: {line}"),
                }
            }
            eprintln!("script: over");
        })
        .expect("a thread for the script");
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn each_step_is_read_and_nothing_else_is_one() {
        for (line, step) in [
            ("down 24", Step::Key(Hand::Down, 0x24, 0)),
            ("up 0 20000", Step::Key(Hand::Up, 0, 0x20000)),
            ("flags 38 20002", Step::Key(Hand::Flags, 0x38, 0x20002)),
            ("flags 38 0", Step::Key(Hand::Flags, 0x38, 0)),
            ("move 0,0", Step::Mouse(Mouse::Move, 0, 0, 0)),
            ("drag 10,20", Step::Mouse(Mouse::Drag, 10, 20, 0)),
            ("press 2559,1599", Step::Mouse(Mouse::Press, 2559, 1599, 0)),
            ("release 7,8", Step::Mouse(Mouse::Release, 7, 8, 0)),
            ("size 1280x800", Step::Size(1280.0, 800.0)),
            ("dump /a b/c.ppm", Step::Dump("/a b/c.ppm".into())),
        ] {
            assert_eq!(Step::of(line), Some(step), "{line}");
        }
        for line in [
            "",
            "down",
            "down ",
            "down g",
            "down 10000",
            "down 24 ",
            "down 24 x",
            "flags 38",
            "move 1",
            "move 1,-1",
            "move 1,2,3",
            "size 0x800",
            "size 1280",
            "size 1e3x800",
            "dump",
            "dump ",
            "Down 24",
            " down 24",
            "quit now",
        ] {
            assert_eq!(Step::of(line), None, "{line:?}");
        }
    }

    #[test]
    fn a_pipe_is_followed_to_its_end_and_a_bad_line_is_passed_over() {
        let dir = std::env::temp_dir().join(format!("script-{}", std::process::id()));
        std::fs::create_dir(&dir).unwrap();
        let file = dir.join("steps");
        let steps = b"down 24\nnonsense\nup \xff\nup 24\nflags 37 100008\npress 1,2\nflags 37 0\nmove 3,4\nsize 900x700";
        std::fs::write(&file, steps).unwrap();
        let (tell, told) = std::sync::mpsc::channel();
        follow(file, move |step| tell.send(step).unwrap());
        let all: Vec<Step> = told.iter().collect();
        std::fs::remove_dir_all(&dir).unwrap();
        assert_eq!(
            all,
            [
                Step::Key(Hand::Down, 0x24, 0),
                Step::Key(Hand::Up, 0x24, 0),
                Step::Key(Hand::Flags, 0x37, 0x100008),
                Step::Mouse(Mouse::Press, 1, 2, 0x100008),
                Step::Key(Hand::Flags, 0x37, 0),
                Step::Mouse(Mouse::Move, 3, 4, 0),
                Step::Size(900.0, 700.0)
            ]
        );
    }
}
