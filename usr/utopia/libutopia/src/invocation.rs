// The command line of `ut`: its options, and what they are followed by.
//
//     ut [--consctl-fd N] [--home DIR]                       a session at the terminal
//     ut [--consctl-fd N] [--home DIR] SCRIPT [ARG...]       a script, then the end
//     ut [--consctl-fd N] [--home DIR] --run PROGRAM [ARG...]    one program, then the end
//
// The options stand before the operand. What follows it belongs to the script or the
// program, whatever it looks like; of an option given twice the last counts.

use alloc::string::String;
use alloc::vec::Vec;

#[derive(Debug, PartialEq, Eq)]
pub enum What {
    Session,
    Script { path: String, args: Vec<String> },
    Run(Vec<String>),
}

#[derive(Debug, PartialEq, Eq)]
pub struct Invocation {
    pub consctl_fd: Option<i32>,
    pub home: Option<String>,
    pub what: What,
}

/// `operands` is argv without the program's own name. The `Err` is what to say of it.
pub fn parse<'a>(mut operands: impl Iterator<Item = &'a [u8]>) -> Result<Invocation, &'static str> {
    let text = |w: &[u8]| {
        core::str::from_utf8(w)
            .map(String::from)
            .map_err(|_| "an argument is not UTF-8")
    };
    let mut inv = Invocation {
        consctl_fd: None,
        home: None,
        what: What::Session,
    };
    while let Some(word) = operands.next() {
        match word {
            b"--consctl-fd" => {
                // A consctl fd is an inherited one behind the three of stdio. A lower number
                // would have the mode's text written into a stream, and a false `consctl ok`.
                inv.consctl_fd = operands
                    .next()
                    .and_then(|v| core::str::from_utf8(v).ok())
                    .filter(|v| v.bytes().all(|b| b.is_ascii_digit()))
                    .and_then(|v| v.parse().ok())
                    .filter(|fd| *fd >= 3);
            }
            b"--home" => inv.home = Some(text(operands.next().ok_or("--home needs a directory")?)?),
            b"--run" => {
                let words = operands.map(text).collect::<Result<Vec<_>, _>>()?;
                if words.is_empty() {
                    return Err("--run needs a program");
                }
                inv.what = What::Run(words);
                break;
            }
            path => {
                inv.what = What::Script {
                    path: text(path)?,
                    args: operands.map(text).collect::<Result<_, _>>()?,
                };
                break;
            }
        }
    }
    Ok(inv)
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    fn of(words: &[&str]) -> Result<Invocation, &'static str> {
        parse(words.iter().map(|w| w.as_bytes()))
    }

    fn list(words: &[&str]) -> Vec<String> {
        words.iter().map(|w| String::from(*w)).collect()
    }

    #[test]
    fn the_shells_that_are_started_today() {
        // The boot check, login's, a pane's, a `#!` line's, halcyond's halcyon.rc.
        let bare = of(&[]).unwrap();
        assert_eq!((bare.consctl_fd, bare.home, bare.what), (None, None, What::Session));
        let login = of(&["--consctl-fd", "3", "--home", "/home/cora"]).unwrap();
        assert_eq!(login.consctl_fd, Some(3));
        assert_eq!(login.home.as_deref(), Some("/home/cora"));
        assert_eq!(login.what, What::Session);
        let script = of(&["/bin/dora", "a", "b"]).unwrap();
        let (path, args) = (String::from("/bin/dora"), list(&["a", "b"]));
        assert_eq!(script.what, What::Script { path, args });
        let rc = of(&["--home", "/home/cora", "/home/cora/lib/halcyon.rc"]).unwrap();
        assert_eq!(rc.home.as_deref(), Some("/home/cora"));
        assert!(matches!(rc.what, What::Script { args, .. } if args.is_empty()));
    }

    #[test]
    fn a_program_to_run_has_its_words_as_they_are() {
        let words = ["nora", "--home", "x;y", "$HOME", "", "--run"];
        let inv = of(&[&["--home", "/home/cora", "--run"][..], &words[..]].concat()).unwrap();
        assert_eq!(inv.home.as_deref(), Some("/home/cora"));
        assert_eq!(inv.what, What::Run(list(&words)));
        assert_eq!(of(&["--run"]), Err("--run needs a program"));
    }

    #[test]
    fn what_follows_a_script_is_the_scripts() {
        let inv = of(&["s.ut", "--home", "/x", "--consctl-fd", "5", "--run"]).unwrap();
        assert_eq!((inv.consctl_fd, inv.home), (None, None));
        let args = list(&["--home", "/x", "--consctl-fd", "5", "--run"]);
        assert_eq!(inv.what, What::Script { path: String::from("s.ut"), args });
    }

    #[test]
    fn the_last_of_an_option_counts() {
        let inv = of(&["--home", "/a", "--home", "/b"]).unwrap();
        assert_eq!(inv.home.as_deref(), Some("/b"));
        assert_eq!(of(&["--home"]), Err("--home needs a directory"));
    }

    #[test]
    fn a_consctl_fd_lies_behind_stdio() {
        for bad in ["0", "2", "-1", "+3", "", "x", "3x", "99999999999999999999"] {
            assert_eq!(of(&["--consctl-fd", bad]).unwrap().consctl_fd, None, "{}", bad);
        }
        assert_eq!(of(&["--consctl-fd", "3"]).unwrap().consctl_fd, Some(3));
        assert_eq!(of(&["--consctl-fd"]).unwrap().consctl_fd, None);
    }

    #[test]
    fn a_word_that_is_no_text_is_refused() {
        for words in [vec![&b"--run"[..], b"\xff"], vec![b"\xff"], vec![b"s", b"\xff"], vec![b"--home", b"\xff"]] {
            assert_eq!(parse(words.into_iter()), Err("an argument is not UTF-8"));
        }
    }
}
