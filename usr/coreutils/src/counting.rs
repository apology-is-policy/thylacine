// The host tests' allocator: the system's, counting what each thread asks
// for, so a test can show a loop holds nothing however long its input.

extern crate std;

use core::alloc::{GlobalAlloc, Layout};
use core::cell::Cell;
use std::alloc::System;

struct Counting;

std::thread_local! {
    static ASKED: Cell<usize> = const { Cell::new(0) };
}

unsafe impl GlobalAlloc for Counting {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        ASKED.with(|a| a.set(a.get() + layout.size()));
        unsafe { System.alloc(layout) }
    }

    unsafe fn dealloc(&self, p: *mut u8, layout: Layout) {
        unsafe { System.dealloc(p, layout) }
    }

    unsafe fn realloc(&self, p: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        ASKED.with(|a| a.set(a.get() + new_size));
        unsafe { System.realloc(p, layout, new_size) }
    }
}

#[global_allocator]
static COUNTING: Counting = Counting;

/// The bytes this thread allocated while `f` ran.
pub fn allocated(f: impl FnOnce()) -> usize {
    let before = ASKED.with(|a| a.get());
    f();
    ASKED.with(|a| a.get()) - before
}

#[test]
fn an_allocation_is_counted() {
    let asked = allocated(|| {
        let v = alloc::vec![7u8; 4096];
        assert_eq!(v[4095], 7);
    });
    assert!(asked >= 4096, "the counter saw {} bytes", asked);
}

/// A tool's output goes through an `OutSink`, which knows whether it was
/// taken. The calls that drop a failed write are for programs whose output is
/// beside their work, and no tool here is one.
#[test]
fn no_tool_prints_past_the_sink() {
    use std::string::String;
    let src = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("src");
    let (mut read, mut found) = (0, std::vec::Vec::new());
    // These write to stdout themselves, for the bytes of a stream or for its cause,
    // and look at every answer.
    let by_hand = ["cat.rs", "head.rs", "tail.rs", "tee.rs", "netpump.rs", "usage.rs"];
    for dir in [src.clone(), src.join("bin")] {
        for file in std::fs::read_dir(dir).unwrap() {
            let path = file.unwrap().path();
            if path.extension().is_none_or(|x| x != "rs") || path.ends_with("counting.rs") {
                continue;
            }
            read += 1;
            for (n, line) in std::fs::read_to_string(&path).unwrap().lines().enumerate() {
                let code = line.split("//").next().unwrap_or("").replace("eprint", "");
                let mut words = code.split(|c: char| !(c.is_alphanumeric() || c == '_'));
                let import = code.trim_start().starts_with("use ") && words.any(|w| w == "out");
                let past = ["println!(", "print!(", "io::out(", "t_write(1"].iter().any(|w| code.contains(w));
                let own = by_hand.iter().any(|f| path.ends_with(f));
                if past || import || (code.contains("stdout()") && !own) {
                    found.push(std::format!("{}:{}", path.display(), n + 1));
                }
            }
        }
    }
    assert!(read > 60, "only {read} files read");
    assert_eq!(found, std::vec::Vec::<String>::new());
}

/// `rest` up to the bracket that closes the one before it. None stands alone in a text here.
fn operands_of(rest: &str) -> &str {
    let mut open = 1;
    let end = rest.find(|c| {
        open += i32::from(c == '(') - i32::from(c == ')');
        open == 0
    });
    &rest[..end.unwrap_or(rest.len())]
}

/// A name drives no terminal. An error line that says one is a `complain!`, or a coloured one whose
/// operands go through `shown`; a line on stdout has it from `ui::named` or `ui::listed`, which ask
/// whether a person sees it.
#[test]
fn no_line_draws_a_name_as_it_is() {
    use std::string::String;
    let src = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("src");
    let [httpd, nettest] = ["httpd", "nettest"].map(|p| src.join("../..").join(p).join("src"));
    // Colours, addresses and numbers, and what the kernel answered.
    let own = ["emb", "rst", "dim", "grn", "gold", "addr", "upaddr", "peer", "port", "seq", "sent", "e", "shown", "IPIFC_CTL"];
    // What an operand is called that is a name.
    let names = ["path", "name", "dir", "src", "dst", "from", "to", "target", "file", "host", "acc", "nm", "p", "p1", "p2", "disp", "title", "label", "op", "operand", "arg", "a", "s", "method", "dialstr"];
    let (mut read, mut coloured, mut complaints, mut written) = (0, 0, 0, 0);
    let mut found = std::vec::Vec::new();
    for dir in [src.clone(), src.join("bin"), httpd.clone(), nettest] {
        for file in std::fs::read_dir(dir).unwrap() {
            let path = file.unwrap().path();
            if path.extension().is_none_or(|x| x != "rs") || path.ends_with("counting.rs") {
                continue;
            }
            read += 1;
            let text = std::fs::read_to_string(&path).unwrap();
            complaints += text.matches("complain!(").count();
            // A name inside the braces is an operand that no list below would see.
            let inside = |line: &str| line.split('{').skip(1).any(|part| part.starts_with(|c: char| c.is_ascii_lowercase() || c == '_'));
            for call in text.split("eprintln!(").skip(1) {
                let call = call.split(");\n").next().unwrap();
                if call.trim_start().starts_with('"') && inside(call) {
                    found.push(std::format!("{}: {}", path.display(), call));
                }
                let Some((line, operands)) = call.trim_start().trim_start_matches('"').split_once("\",") else {
                    continue;
                };
                coloured += 1;
                let bare = operands.split(", ").map(str::trim).filter(|o| !o.is_empty()).any(|o| {
                    !(own.contains(&o) || o == "true)" || o.starts_with("boxd::shown(") || o.ends_with("as_secs()"))
                });
                if bare || !line.starts_with("{}") {
                    found.push(std::format!("{}: {}", path.display(), line));
                }
            }
            // `println!` is httpd's and nettest's: `no_tool_prints_past_the_sink` keeps it from the tools.
            // What httpd puts together with `format!` is its log.
            let mut words = std::vec!["write!(", "writeln!(", " println!("];
            words.extend(path.starts_with(&httpd).then_some(" format!("));
            for (at, word) in words.into_iter().flat_map(|w| text.match_indices(w)) {
                let call = operands_of(&text[at + word.len()..]);
                let Some((line, operands)) = call.split_once('"').and_then(|(_, rest)| rest.split_once("\",")) else {
                    continue;
                };
                written += 1;
                // What the function has made of the name before it writes it.
                let before = &text[..at];
                let before = &before[before.rfind("\nfn ").max(before.rfind("\npub fn ")).unwrap_or(0)..];
                for o in operands.split(", ").map(|o| o.trim().trim_start_matches('&').trim_end_matches(',')) {
                    let made = std::format!("let {o} = ");
                    let made = before.rfind(&made).map_or("", |i| &before[i + made.len()..]);
                    let said = ["&*ui::listed(", "&*ui::named(", "&*boxd::shown("].iter().any(|by| made.starts_with(by));
                    let of_its_own = o == "title" && (path.ends_with("ui.rs") || path.ends_with("ns.rs"));
                    if names.contains(&o) && !said && !of_its_own {
                        found.push(std::format!("{}: {o} in {line}", path.display()));
                    }
                }
                if inside(line) {
                    found.push(std::format!("{}: {line}", path.display()));
                }
            }
            // Whether somebody sees a name is not whether it is coloured.
            for call in text.split("boxd::shown(").skip(1).filter(|_| !path.ends_with("ui.rs")) {
                let end = call.split(['\n', ';']).next().unwrap();
                if !end.contains(", true)") {
                    found.push(std::format!("{}: shown({end}", path.display()));
                }
            }
        }
    }
    assert!(read > 60 && coloured > 25 && complaints > 145 && written > 70, "{read} files: {coloured} coloured lines, {complaints} complaints, {written} written");
    assert_eq!(found, std::vec::Vec::<String>::new());
}

/// halcyon, newns and viv do not have `complain!`: what guards a name stands in each of them once, and
/// a line that prints an operand is one of these, which somebody has looked at. A new one is not.
#[test]
fn what_other_programs_print_was_looked_at() {
    let usr = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("..");
    let guards = [
        ("halcyon", "eprintln!(\"{}\", shown(&format!($($what)*), true))"),
        ("halcyon", "shown(name, libthyla_rs::stdout_is_terminal())"),
        ("newns", "let name: String = String::from_utf8_lossy(args[1]).chars().map(|c| if c.is_control() { '?' } else { c })"),
        ("viv", "let msg: String = msg.chars().map(|c| if c.is_control() { '?' } else { c })"),
    ];
    // Numbers, words of their own, and names that `is_safe_name` or a guard above has seen.
    let looked_at = [
        ("halcyon", "shown(&format!($($what)*), true)"),
        ("halcyon", "id"),
        ("halcyon", "id, child.pid()"),
        ("halcyon", "tagged"),
        ("halcyon", "n_landed, spawned.len() + failed"),
        ("halcyon", "rc"),
        ("halcyon", "r.name, r.tier.as_str(), shadowed"),
        ("newns", "point, error(root)"),
        ("newns", "point, error(rc)"),
        ("newns", "name, err"),
        ("viv", "msg"),
    ];
    let (mut found, mut printed) = (std::vec::Vec::new(), 0);
    for program in ["halcyon", "newns", "viv"] {
        let text = std::fs::read_to_string(usr.join(program).join("src/main.rs")).unwrap();
        for (_, guard) in guards.iter().filter(|(p, _)| *p == program) {
            if text.matches(guard).count() != 1 {
                found.push(std::format!("{program}: not once: {guard}"));
            }
        }
        for (at, word) in ["println!(", "print!(", "writeln!(", " write!("].iter().flat_map(|w| text.match_indices(w)) {
            let call = operands_of(&text[at + word.len()..]);
            let Some((line, operands)) = call.split_once('"').and_then(|(_, rest)| rest.split_once("\",")) else {
                continue;
            };
            printed += 1;
            let bare: std::vec::Vec<&str> = operands.split(',').map(str::trim).filter(|o| !o.is_empty() && !o.starts_with("named(")).collect();
            let bare = bare.join(", ");
            let inside = line.split('{').skip(1).any(|part| part.starts_with(|c: char| c.is_ascii_lowercase() || c == '_'));
            if inside || !(bare.is_empty() || looked_at.contains(&(program, bare.as_str()))) {
                found.push(std::format!("{program}: {bare} in {line}"));
            }
        }
    }
    assert!(printed > 14, "only {printed} lines read");
    assert_eq!(found, std::vec::Vec::<std::string::String>::new());
}
