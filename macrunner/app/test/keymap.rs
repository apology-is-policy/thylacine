// The guest's own reading of a layout (usr/lictor), for keymap.py: keymap <file> [<key>...] says the layout's name,
// title and pairs, and then what those keys type one after another. A key is Linux's number; s, o or so before it holds
// Shift, the right Option key, or both.
#![allow(dead_code)]
extern crate alloc;
#[path = "../../../usr/lictor/src/keymap.rs"]
pub mod keymap;
#[path = "../../../usr/lictor/src/layout.rs"]
pub mod layout;

const SHIFT: u16 = 42;
const RIGHT_OPTION: u16 = 100;

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let layout = match layout::Layout::parse(&std::fs::read(&args[1]).expect("a file")) {
        Ok(l) => l,
        Err(no) => {
            println!("refused: line {}: {}", no.line, no.why);
            std::process::exit(1);
        }
    };
    println!("{} {}", layout.name(), layout.title());
    let mut mods = keymap::Mods::default();
    mods.set_layout(layout);
    let mut typed = String::new();
    for key in &args[2..] {
        let code = key.trim_start_matches(['s', 'o']);
        let held = [('s', SHIFT), ('o', RIGHT_OPTION)].map(|(c, k)| (key.starts_with(c) || key.starts_with("so"), k));
        for (_, k) in held.iter().filter(|h| h.0) {
            mods.update(*k, true);
        }
        let rune = mods.press(code.parse().expect("a key's number"), false);
        typed.extend(char::from_u32(rune).filter(|&c| c != '\0'));
        for (_, k) in held {
            mods.update(k, false);
        }
    }
    println!("{typed}");
}
