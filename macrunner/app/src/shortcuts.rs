//! The Mac's own shortcuts for the guest, if the person wants that (View > Send Mac Shortcuts to Thylacine):
//! Command-Tab, Command-Space, Shift-Command-3 to 5 and whatever else macOS takes before any app has it, but the ones
//! for accessibility. macOS leaves them alone by a call that is not in its headers; SDL makes the same one. What the
//! call sets holds for the whole Mac and not for the app in front, so it is in force only while the window has the
//! keys, and only while the app's main thread answers: a watch beside it takes the call back when it hangs, for then
//! it does not hear that another app is in front. An app that is killed leaves nothing behind: macOS then has its
//! shortcuts back by itself (docs/MAC-RUNNER.md, M-9).
use std::cell::Cell;
use std::fs;
use std::io::{self, ErrorKind};
use std::path::{Path, PathBuf};
use std::sync::{Arc, Condvar, Mutex, OnceLock};
use std::time::{Duration, Instant};

use crate::flush;

/// How often the watch asks the main thread for a sign, and how long it waits for one.
const EVERY: Duration = Duration::from_secs(1);
const PATIENCE: Duration = Duration::from_secs(3);

/// Has macOS leave its shortcuts alone, or take them again. Whether it did.
type Leave = Box<dyn Fn(bool) -> bool + Send + Sync>;

/// What macOS was told, by the main thread or by the watch.
struct Told {
    leave: Leave,
    left: Mutex<Option<Instant>>, // macOS leaves its shortcuts alone; the main thread's last sign
    changed: Condvar,
}

impl Told {
    /// The watch's look: whether the main thread is to be asked for a sign. When it has given none for too long, macOS
    /// has its shortcuts back.
    fn look(&self, now: Instant) -> bool {
        let mut left = self.left.lock().unwrap();
        let Some(sign) = *left else { return false };
        if now.saturating_duration_since(sign) >= PATIENCE && (self.leave)(false) {
            *left = None;
        }
        left.is_some()
    }
}

pub struct Shortcuts {
    told: Option<Arc<Told>>, // None: this macOS has no such call
    file: Option<PathBuf>, // there while the person wants them sent; None: this run alone knows
    wanted: Cell<bool>,
    keys: Cell<bool>, // the window has them
    refused: Cell<bool>, // by macOS, and said
}

impl Shortcuts {
    pub fn new(leave: Option<Leave>, file: Option<PathBuf>) -> Shortcuts {
        let wanted = file.as_ref().is_some_and(|f| f.exists());
        let told = leave.map(|leave| Arc::new(Told { leave, left: Mutex::new(None), changed: Condvar::new() }));
        Shortcuts { told, file, wanted: Cell::new(wanted), keys: Cell::new(false), refused: Cell::new(false) }
    }

    /// Starts the watch. `ask` has the main thread call `settle`, from a thread of the watch's own.
    pub fn watch(&self, ask: impl Fn() + Send + 'static) {
        let Some(told) = self.told.clone() else { return };
        let watch = move || loop {
            drop(told.changed.wait_while(told.left.lock().unwrap(), |left| left.is_none()).unwrap());
            if told.look(Instant::now()) {
                ask();
            }
            std::thread::sleep(EVERY);
        };
        std::thread::Builder::new().name("shortcuts".into()).spawn(watch).expect("a thread for the shortcuts");
    }

    /// Whether this macOS can do it at all.
    pub fn can(&self) -> bool {
        self.told.is_some()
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

    /// Tells macOS what holds now, if it was told otherwise or refused; and is the main thread's sign.
    pub fn settle(&self) {
        let want = self.wanted.get() && self.keys.get();
        let Some(told) = &self.told else { return };
        let mut left = told.left.lock().unwrap();
        if want != left.is_some() {
            let did = (told.leave)(want);
            if did {
                *left = want.then(Instant::now);
            } else if !self.refused.get() {
                eprintln!("thylacine-mac: macOS did not {} its shortcuts", if want { "leave" } else { "take back" });
            }
            self.refused.set(!did);
        }
        if let Some(sign) = left.as_mut() {
            *sign = Instant::now();
            told.changed.notify_one();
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
    const AIDS: i32 = 2; // only the ones for accessibility
    // The main thread's connection, by its first call: the watch speaks for the same app.
    let ours = OnceLock::new();
    Some(Box::new(move |leave| set(*ours.get_or_init(|| connection()), if leave { AIDS } else { ALL }) == 0))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicBool, Ordering::SeqCst};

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
    fn mac(file: Option<PathBuf>) -> (Shortcuts, Arc<AtomicBool>, impl Fn() -> Vec<bool>) {
        let (told, able) = (Arc::new(Mutex::new(Vec::new())), Arc::new(AtomicBool::new(true)));
        let (t, a) = (told.clone(), able.clone());
        let leave: Leave = Box::new(move |leave| {
            t.lock().unwrap().push(leave);
            a.load(SeqCst)
        });
        (Shortcuts::new(Some(leave), file), able, move || std::mem::take(&mut *told.lock().unwrap()))
    }

    // As the watch does it, so long after the main thread's last sign.
    fn look_after(s: &Shortcuts, quiet: Duration) -> bool {
        let told = s.told.as_ref().unwrap();
        let sign = told.left.lock().unwrap().unwrap_or_else(Instant::now);
        told.look(sign + quiet)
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

    // A window hears once that it has lost the keys, so the watch's next question is the next try.
    #[test]
    fn what_macos_refuses_is_asked_again_until_it_is_done() {
        let (s, able, told) = mac(None);
        able.store(false, SeqCst);
        s.toggle().unwrap();
        s.window_has_keys(true);
        s.window_has_keys(false);
        assert_eq!(told(), [true], "macOS had not left them, so nothing is to be taken back");
        able.store(true, SeqCst);
        s.window_has_keys(true);
        able.store(false, SeqCst);
        s.window_has_keys(false);
        assert_eq!(told(), [true, false]);
        assert!(look_after(&s, EVERY), "the watch goes on asking");
        s.settle();
        able.store(true, SeqCst);
        s.settle();
        assert_eq!(told(), [false, false], "until macOS has them back");
        assert!(!look_after(&s, EVERY));
        s.settle();
        assert!(told().is_empty());
    }

    #[test]
    fn macos_has_them_back_while_the_main_thread_hangs() {
        let (s, able, told) = mac(None);
        s.toggle().unwrap();
        s.window_has_keys(true);
        assert!(look_after(&s, PATIENCE - Duration::from_millis(1)));
        assert_eq!(told(), [true], "it may still answer");
        able.store(false, SeqCst);
        assert!(look_after(&s, PATIENCE), "macOS did not take them: the watch tries again");
        able.store(true, SeqCst);
        assert!(!look_after(&s, PATIENCE));
        assert_eq!(told(), [false, false]);
        assert!(!look_after(&s, PATIENCE) && told().is_empty(), "once");
        // It answers again, and the window has the keys still.
        s.settle();
        assert_eq!(told(), [true]);
        assert!(look_after(&s, EVERY));
        // Or it has not, by the time that the main thread hears of it.
        assert!(!look_after(&s, PATIENCE));
        s.window_has_keys(false);
        assert_eq!(told(), [false]);
    }

    #[test]
    fn the_watch_asks_while_macos_leaves_them() {
        let (s, _, told) = mac(None);
        let (ask, asked) = std::sync::mpsc::channel();
        s.watch(move || drop(ask.send(())));
        assert!(asked.try_recv().is_err(), "there is nothing to watch");
        s.toggle().unwrap();
        s.window_has_keys(true);
        asked.recv_timeout(Duration::from_secs(60)).unwrap();
        // The main thread gives no sign from here on, and the watch takes them back by itself.
        let began = Instant::now();
        while s.told.as_ref().unwrap().left.lock().unwrap().is_some() {
            assert!(began.elapsed() < Duration::from_secs(60), "macOS has not got them back");
            std::thread::sleep(Duration::from_millis(50));
        }
        assert_eq!(told(), [true, false]);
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
