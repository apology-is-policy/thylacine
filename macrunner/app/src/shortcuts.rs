//! The Mac's own shortcuts for the guest, if the person wants that (View > Send Mac Shortcuts to Thylacine):
//! Command-Tab, Command-Space and Shift-Command-3 to 5. macOS takes them before any app has them, and leaves them
//! alone by a call that is not in its headers; SDL makes the same one. What the call sets holds for the whole Mac
//! and not for the app in front, so it is in force only while the window has the keys. An app that is killed leaves
//! nothing behind: macOS then has its shortcuts back by itself (docs/MAC-RUNNER.md, M-9).
use std::cell::Cell;
use std::fs;
use std::io::{self, ErrorKind};
use std::path::{Path, PathBuf};

use crate::flush;

/// Has macOS leave its shortcuts alone, or take them again. Whether it did.
type Leave = Box<dyn Fn(bool) -> bool>;

pub struct Shortcuts {
    leave: Option<Leave>, // None: this macOS has no such call
    file: Option<PathBuf>, // there while the person wants them sent; None: this run alone knows
    wanted: Cell<bool>,
    keys: Cell<bool>, // the window has them
    left: Cell<bool>, // macOS leaves its shortcuts alone
}

impl Shortcuts {
    pub fn new(leave: Option<Leave>, file: Option<PathBuf>) -> Shortcuts {
        let wanted = file.as_ref().is_some_and(|f| f.exists());
        Shortcuts { leave, file, wanted: Cell::new(wanted), keys: Cell::new(false), left: Cell::new(false) }
    }

    /// Whether this macOS can do it at all.
    pub fn can(&self) -> bool {
        self.leave.is_some()
    }

    /// Whether the switch is on.
    pub fn wanted(&self) -> bool {
        self.wanted.get() && self.can()
    }

    /// The switch. It holds for this run whatever becomes of the file; the error is for the person.
    pub fn toggle(&self) -> Result<(), String> {
        let on = !self.wanted.get();
        self.wanted.set(on);
        self.settle();
        let Some(file) = &self.file else { return Ok(()) };
        keep(file, on).map_err(|e| {
            format!("This holds until Thylacine ends, and will not be remembered: {}: {e}", file.display())
        })
    }

    /// The window has the keys now, or has lost them.
    pub fn window_has_keys(&self, has: bool) {
        self.keys.set(has);
        self.settle();
    }

    fn settle(&self) {
        let want = self.wanted.get() && self.keys.get();
        let Some(leave) = self.leave.as_ref().filter(|_| want != self.left.get()) else { return };
        match leave(want) {
            true => self.left.set(want),
            false => eprintln!("thylacine-mac: macOS did not {} its shortcuts", if want { "leave" } else { "take back" }),
        }
    }
}

fn keep(file: &Path, on: bool) -> io::Result<()> {
    match on {
        true => flush::file(&fs::File::create(file)?)?,
        false => match fs::remove_file(file) {
            Err(e) if e.kind() != ErrorKind::NotFound => return Err(e),
            _ => {}
        },
    }
    flush::file(&fs::File::open(file.parent().unwrap_or(Path::new("/")))?)
}

/// macOS's call, if it has it.
pub fn of_macos() -> Option<Leave> {
    // SAFETY: names that are looked up in what is loaded already.
    let (connection, set) = unsafe {
        (
            libc::dlsym(libc::RTLD_DEFAULT, c"_CGSDefaultConnection".as_ptr()),
            libc::dlsym(libc::RTLD_DEFAULT, c"CGSSetGlobalHotKeyOperatingMode".as_ptr()),
        )
    };
    if connection.is_null() || set.is_null() {
        return None;
    }
    // SAFETY: as SDL declares them (SDL_cocoakeyboard.m): the app's connection to the window server, and an error
    // for a connection and a mode.
    let (connection, set) = unsafe {
        (
            std::mem::transmute::<*mut libc::c_void, extern "C" fn() -> i32>(connection),
            std::mem::transmute::<*mut libc::c_void, extern "C" fn(i32, i32) -> i32>(set),
        )
    };
    const ALL: i32 = 0; // macOS has all of its shortcuts
    const NONE: i32 = 1;
    Some(Box::new(move |leave| set(connection(), if leave { NONE } else { ALL }) == 0))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::rc::Rc;

    struct Dir(PathBuf);
    impl Dir {
        fn new(name: &str) -> Dir {
            let d = std::env::temp_dir().join(format!("shortcuts-{name}-{}", std::process::id()));
            fs::create_dir_all(&d).unwrap();
            Dir(d)
        }
    }
    impl Drop for Dir {
        fn drop(&mut self) {
            fs::remove_dir_all(&self.0).ok();
        }
    }

    // A Mac that writes down what it is told, and does it while `able`.
    fn mac(file: Option<PathBuf>) -> (Shortcuts, Rc<Cell<bool>>, impl Fn() -> Vec<bool>) {
        let (told, able) = (Rc::new(Cell::new(Vec::new())), Rc::new(Cell::new(true)));
        let (t, a) = (told.clone(), able.clone());
        let leave: Leave = Box::new(move |leave| {
            let mut all = t.take();
            all.push(leave);
            t.set(all);
            a.get()
        });
        (Shortcuts::new(Some(leave), file), able, move || told.take())
    }

    #[test]
    fn macos_leaves_them_only_while_the_switch_is_on_and_the_window_has_the_keys() {
        let (s, _, told) = mac(None);
        s.window_has_keys(true);
        s.window_has_keys(false);
        assert!(!s.wanted() && told().is_empty(), "off at first, and macOS is not even asked");
        s.toggle().unwrap();
        assert!(s.wanted() && told().is_empty(), "the window has not the keys");
        s.window_has_keys(true);
        assert_eq!(told(), [true]);
        s.window_has_keys(true);
        assert!(told().is_empty(), "told once");
        s.window_has_keys(false);
        assert_eq!(told(), [false]);
        s.window_has_keys(true);
        s.toggle().unwrap();
        assert_eq!(told(), [true, false], "the switch takes them back at once");
        s.toggle().unwrap();
        assert_eq!(told(), [true]);
    }

    #[test]
    fn a_call_that_fails_is_made_again_at_the_next_change() {
        let (s, able, told) = mac(None);
        able.set(false);
        s.toggle().unwrap();
        s.window_has_keys(true);
        s.window_has_keys(false);
        assert_eq!(told(), [true], "macOS had not left them, so nothing is to be taken back");
        able.set(true);
        s.window_has_keys(true);
        able.set(false);
        s.window_has_keys(false);
        able.set(true);
        s.window_has_keys(false);
        assert_eq!(told(), [true, false, false], "until macOS has them back");
    }

    #[test]
    fn the_switch_is_remembered_beside_the_system() {
        let d = Dir::new("kept");
        let file = d.0.join("shortcuts");
        let (s, _, _) = mac(Some(file.clone()));
        assert!(!s.wanted());
        s.toggle().unwrap();
        let (again, _, told) = mac(Some(file.clone()));
        assert!(again.wanted());
        again.window_has_keys(true);
        assert_eq!(told(), [true]);
        again.toggle().unwrap();
        assert!(!mac(Some(file.clone())).0.wanted() && !file.exists());
        // Gone by another's hand meanwhile: off is what was asked for.
        s.toggle().unwrap();
        // And where it cannot be written the person hears of it, and it holds for now.
        let (lost, _, _) = mac(Some(d.0.join("nowhere/shortcuts")));
        let why = lost.toggle().unwrap_err();
        assert!(why.starts_with("This holds until Thylacine ends") && lost.wanted(), "{why}");
    }

    #[test]
    fn a_macos_without_the_call_has_no_switch() {
        let d = Dir::new("none");
        let file = d.0.join("shortcuts");
        fs::write(&file, "").unwrap();
        let s = Shortcuts::new(None, Some(file));
        s.window_has_keys(true);
        assert!(!s.can() && !s.wanted());
    }

    // The names are macOS's own to take away. Nothing is called: it would be for the whole of this Mac.
    #[test]
    fn this_macos_has_the_call() {
        assert!(of_macos().is_some());
    }
}
