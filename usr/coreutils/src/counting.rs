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

/// A name in an error line drives no terminal: such a line is a `complain!`, or a coloured
/// one whose operands go through `shown`.
#[test]
fn no_error_line_draws_a_name_as_it_is() {
    let src = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("src");
    // Colours, addresses and numbers, and what the kernel answered.
    let own = ["emb", "rst", "dim", "grn", "gold", "addr", "upaddr", "peer", "port", "seq", "e", "shown", "IPIFC_CTL"];
    let (mut coloured, mut complaints, mut found) = (0, 0, std::vec::Vec::new());
    for dir in [src.clone(), src.join("bin")] {
        for file in std::fs::read_dir(dir).unwrap() {
            let path = file.unwrap().path();
            let said_by_the_library = ["ui.rs", "usage.rs", "counting.rs"].iter().any(|f| path.ends_with(f));
            if path.extension().is_none_or(|x| x != "rs") || said_by_the_library {
                continue;
            }
            let text = std::fs::read_to_string(&path).unwrap();
            complaints += text.matches("complain!(").count();
            for call in text.split("eprintln!(").skip(1) {
                let call = call.split(");\n").next().unwrap();
                // A name inside the braces is an operand that no list below would see.
                let inside = |part: &str| part.starts_with(|c: char| c.is_ascii_lowercase() || c == '_');
                if call.trim_start().starts_with('"') && call.split('{').skip(1).any(inside) {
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
        }
    }
    assert!(coloured > 20 && complaints > 140, "{coloured} coloured lines, {complaints} complaints");
    assert_eq!(found, std::vec::Vec::<std::string::String>::new());
}
