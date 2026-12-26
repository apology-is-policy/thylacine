// A machine that was put away when its window was closed (docs/MAC-RUNNER.md 4.8): its memory, sealed
// (seal.rs), in the directory of the system it ran, a page beside it that says what it belongs to, and
// the key, which is in the Mac's keychain and nowhere on this disk.
//
// The page is the last to come and the first to go. A state without a page is what a crash left of one
// that was being written or was loaded, and is thrown away: a memory belongs to its disks as they were
// at one moment, and goes on from there once.
use crate::flush;
use crate::seal::{self, Key};
use objc2::runtime::AnyObject;
use objc2_core_foundation::{CFBoolean, CFData, CFDictionary, CFRetained, CFString, CFType};
use objc2_foundation::{NSNumber, NSString, NSURLIsExcludedFromBackupKey, NSURL};
use std::fs::{self, File, OpenOptions};
use std::io::{self, BufReader, BufWriter, ErrorKind, Write};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::sync::mpsc::{channel, Receiver};
use std::thread::JoinHandle;

const FORMAT: &str = "thylacine saved machine 1";
const STATE: &str = "state";
const PAGE: &str = "state.about";
/// The page while it is written, and the one of a state that is being loaded or was.
const PART: &str = "state.about.new";
const USED: &str = "state.about.used";

/// A disk image as a state left it.
#[derive(Clone, Debug, PartialEq)]
pub struct Mark {
    bytes: u64,
    changed: (i64, i64),
}

impl Mark {
    pub fn of(file: &Path) -> io::Result<Mark> {
        let m = fs::metadata(file)?;
        Ok(Mark {
            bytes: m.len(),
            changed: (m.mtime(), m.mtime_nsec()),
        })
    }

    fn line(&self) -> String {
        format!("{} {}.{:09}", self.bytes, self.changed.0, self.changed.1)
    }
}

/// This Mac's processor, by the name that macOS has for it.
pub fn mac() -> Result<String, String> {
    let mut name = [0u8; 128];
    let mut len = name.len();
    // SAFETY: a name that ends in a zero, and `len` bytes of this function's own.
    let r = unsafe {
        libc::sysctlbyname(
            c"machdep.cpu.brand_string".as_ptr(),
            name.as_mut_ptr().cast(),
            &mut len,
            std::ptr::null_mut(),
            0,
        )
    };
    match r {
        0 => Ok(String::from_utf8_lossy(&name[..len.saturating_sub(1)]).into_owned()),
        _ => Err(format!(
            "this Mac's processor: {}",
            io::Error::last_os_error()
        )),
    }
}

/// What has to be the same for a state to be loaded.
#[derive(Clone, Debug, PartialEq)]
pub struct Belongs {
    /// The helper that wrote it: another QEMU may lay a machine out differently.
    pub helper: String,
    /// The Mac's processor, which the guest's is.
    pub mac: String,
    /// The machine, as far as its arguments may differ from one start to the next.
    pub machine: String,
    pub pool: Mark,
    pub disk: Mark,
}

impl Belongs {
    fn page(&self, key: &str, window: &str) -> String {
        format!(
            "{FORMAT}\nhelper {}\nmac {}\nmachine {}\npool {}\ndisk {}\nkey {key}\nwindow {window}\nend\n",
            self.helper,
            self.mac,
            self.machine,
            self.pool.line(),
            self.disk.line()
        )
    }

    // Why a state with this page is not one for `self`, in words for a person.
    fn differs(&self, page: &str) -> Option<&'static str> {
        let is = |name: &str, value: &str| line(page, name) == Some(value);
        if !page.starts_with(&format!("{FORMAT}\n")) || !page.ends_with("\nend\n") {
            Some("this version of Thylacine cannot read it")
        } else if !is("helper", &self.helper) {
            Some("another version of Thylacine saved it")
        } else if !is("mac", &self.mac) {
            Some("it was saved on another kind of Mac")
        } else if !is("machine", &self.machine) {
            Some("the machine was started with other settings")
        } else if !is("pool", &self.pool.line()) || !is("disk", &self.disk.line()) {
            Some("the machine's disk has changed since")
        } else {
            None
        }
    }
}

fn line<'a>(page: &'a str, name: &str) -> Option<&'a str> {
    page.lines()
        .find_map(|l| l.strip_prefix(name)?.strip_prefix(' '))
}

/// Where the keys are.
#[derive(Clone, Debug)]
pub enum Keys {
    Keychain,
    /// A directory, for the tests: none of them touches a person's keychain.
    In(PathBuf),
}

const SERVICE: &str = "org.thylacine.mac";
const LABEL: &str = "Thylacine: a machine that was put away";
const NOT_FOUND: i32 = -25300;

#[link(name = "Security", kind = "framework")]
extern "C" {
    static kSecClass: &'static CFString;
    static kSecClassGenericPassword: &'static CFString;
    static kSecAttrService: &'static CFString;
    static kSecAttrAccount: &'static CFString;
    static kSecAttrLabel: &'static CFString;
    static kSecValueData: &'static CFString;
    static kSecReturnData: &'static CFString;
    fn SecItemAdd(item: &CFDictionary, result: *mut *const CFType) -> i32;
    fn SecItemCopyMatching(query: &CFDictionary, result: *mut *const CFType) -> i32;
    fn SecItemDelete(query: &CFDictionary) -> i32;
}

// One item: its class, its service and its account, and what else there is to say.
fn item(name: &str, more: &[(&CFString, &CFType)]) -> CFRetained<CFDictionary<CFString, CFType>> {
    let (service, account) = (CFString::from_str(SERVICE), CFString::from_str(name));
    // SAFETY: constants of the Security framework.
    let mut all: Vec<(&CFString, &CFType)> = unsafe {
        vec![
            (kSecClass, kSecClassGenericPassword.as_ref()),
            (kSecAttrService, (*service).as_ref()),
            (kSecAttrAccount, (*account).as_ref()),
        ]
    };
    all.extend_from_slice(more);
    let (keys, values): (Vec<&CFString>, Vec<&CFType>) = all.into_iter().unzip();
    CFDictionary::from_slices(&keys, &values)
}

fn answered(status: i32, what: &str) -> io::Result<()> {
    match status {
        0 => Ok(()),
        NOT_FOUND => Err(ErrorKind::NotFound.into()),
        n => Err(io::Error::other(format!(
            "{what}: the keychain's error {n}"
        ))),
    }
}

impl Keys {
    fn keep(&self, name: &str, key: &Key) -> io::Result<()> {
        match self {
            Keys::In(dir) => private(&dir.join(name), true)?.write_all(key.bytes()),
            Keys::Keychain => {
                let (data, label) = (CFData::from_bytes(key.bytes()), CFString::from_str(LABEL));
                // SAFETY: constants of the framework; an item of values that live as long as the call,
                // and no result asked for.
                let status = unsafe {
                    let more = [
                        (kSecAttrLabel, (*label).as_ref()),
                        (kSecValueData, (*data).as_ref()),
                    ];
                    SecItemAdd(item(name, &more).as_opaque(), std::ptr::null_mut())
                };
                answered(status, "a key could not be kept")
            }
        }
    }

    fn get(&self, name: &str) -> io::Result<Key> {
        let bytes = match self {
            Keys::In(dir) => fs::read(dir.join(name))?,
            Keys::Keychain => {
                let mut found: *const CFType = std::ptr::null();
                // SAFETY: as above. What is found is this function's to release.
                let data = unsafe {
                    let query = item(name, &[(kSecReturnData, CFBoolean::new(true).as_ref())]);
                    answered(
                        SecItemCopyMatching(query.as_opaque(), &mut found),
                        "a key could not be read",
                    )?;
                    let found = std::ptr::NonNull::new(found.cast_mut())
                        .ok_or(io::Error::from(ErrorKind::NotFound))?;
                    CFRetained::from_raw(found)
                };
                let data = data.downcast::<CFData>().map_err(|_| {
                    io::Error::other("the keychain has something else by that name")
                })?;
                data.to_vec()
            }
        };
        Key::from_bytes(&bytes).ok_or_else(|| io::Error::other("a key of another length"))
    }

    fn forget(&self, name: &str) -> io::Result<()> {
        let gone = match self {
            Keys::In(dir) => fs::remove_file(dir.join(name)),
            // SAFETY: as above.
            Keys::Keychain => answered(
                unsafe { SecItemDelete(item(name, &[]).as_opaque()) },
                "a key could not be deleted",
            ),
        };
        match gone {
            Err(e) if e.kind() != ErrorKind::NotFound => Err(e),
            _ => Ok(()),
        }
    }
}

// A file that only its owner reads.
fn private(path: &Path, new: bool) -> io::Result<File> {
    OpenOptions::new()
        .write(true)
        .create(true)
        .create_new(new)
        .truncate(!new)
        .mode(0o600)
        .open(path)
}

// A state is as large as the machine's memory and new at every Close, so each backup would copy one, and
// none that comes back from a backup can be loaded once its key is gone. One that a backup takes all the
// same does no harm.
fn no_backup_takes(path: &Path) {
    let file = NSURL::fileURLWithPath(&NSString::from_str(&path.to_string_lossy()));
    let yes = NSNumber::new_bool(true);
    let yes: &AnyObject = &yes;
    // SAFETY: this key's value is a number that says yes or no.
    let set =
        unsafe { file.setResourceValue_forKey_error(Some(yes), NSURLIsExcludedFromBackupKey) };
    if let Err(e) = set {
        eprintln!(
            "thylacine-mac: a backup will take {}: {}",
            path.display(),
            e.localizedDescription()
        );
    }
}

fn gone(path: &Path) -> io::Result<()> {
    match fs::remove_file(path) {
        Err(e) if e.kind() != ErrorKind::NotFound => Err(e),
        _ => Ok(()),
    }
}

/// The place for one system's state.
#[derive(Clone, Debug)]
pub struct Place {
    dir: PathBuf,
    keys: Keys,
}

impl Place {
    pub fn new(system: &Path, keys: Keys) -> Place {
        Place {
            dir: system.into(),
            keys,
        }
    }

    /// Whether a machine waits here. What a crash left is thrown away.
    pub fn waits(&self) -> io::Result<bool> {
        self.clear();
        let there = self.dir.join(PAGE).try_exists()?;
        if !there {
            gone(&self.dir.join(STATE))?;
        }
        Ok(there)
    }

    // The pages that nothing is loaded by. One whose key the keychain does not let go of now stays, and is
    // tried again the next time.
    fn clear(&self) {
        for page in [PART, USED] {
            if let Err(e) = self.drop_page(page) {
                eprintln!("thylacine-mac: {}: {e}", self.dir.join(page).display());
            }
        }
    }

    // The key goes before the page that names it: the other order would leave one that nobody
    // finds again.
    fn drop_page(&self, page: &str) -> io::Result<()> {
        let path = self.dir.join(page);
        match fs::read(&path) {
            Ok(text) => {
                // One that a crash left may be no text at all.
                let text = String::from_utf8_lossy(&text);
                if let Some(key) = line(&text, "key").filter(|k| is_name(k)) {
                    self.keys.forget(key)?;
                }
                gone(&path)
            }
            Err(e) if e.kind() == ErrorKind::NotFound => Ok(()),
            Err(e) => Err(e),
        }
    }

    /// Nothing waits here any more.
    pub fn throw_away(&self) -> io::Result<()> {
        self.clear();
        // First it waits no more, whatever the keychain says of its key.
        match fs::rename(self.dir.join(PAGE), self.dir.join(USED)) {
            Err(e) if e.kind() != ErrorKind::NotFound => return Err(e),
            _ => gone(&self.dir.join(STATE))?,
        }
        self.clear();
        Ok(())
    }

    /// Take a machine's memory from the other end of the socket that this returns.
    pub fn save(&self) -> io::Result<(Saving, UnixStream)> {
        self.throw_away()?;
        if self.dir.join(PART).try_exists()? {
            return Err(io::Error::other(
                "the keychain does not let go of the key of an earlier one",
            ));
        }
        self.begin().inspect_err(|_| {
            self.throw_away().ok();
        })
    }

    fn begin(&self) -> io::Result<(Saving, UnixStream)> {
        let name = Key::new()?.bytes()[..16]
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect::<String>();
        let (ours, theirs) = UnixStream::pair()?;
        let file = private(&self.dir.join(STATE), true)?;
        no_backup_takes(&self.dir.join(STATE));
        let key = Key::new()?;
        // The page first, though it says nothing yet but the key: a crash from here on leaves a name
        // to delete it by.
        let mut page = private(&self.dir.join(PART), true)?;
        page.write_all(format!("{FORMAT}\nkey {name}\n").as_bytes())?;
        flush::file(&page)?;
        self.keys.keep(&name, &key)?;
        let (going, over) = channel();
        let copy = std::thread::Builder::new()
            .name("put away".into())
            .spawn(move || {
                let _going = going;
                let mut to = BufWriter::with_capacity(1 << 20, file);
                let n = seal::seal(&mut BufReader::new(ours), &mut to, &key)?;
                flush::file(&to.into_inner().map_err(|e| e.into_error())?)?;
                Ok(n)
            })?;
        let saving = Saving {
            place: self.clone(),
            name,
            copy: Some(copy),
            over: Some(over),
            bytes: 0,
        };
        Ok((saving, theirs))
    }

    /// The machine that waits, if it belongs to `now`. An error says why not, and it stays.
    pub fn load(&self, now: &Belongs) -> Result<(Loading, UnixStream), String> {
        let io = |e: io::Error| e.to_string();
        let page = fs::read_to_string(self.dir.join(PAGE)).map_err(io)?;
        if let Some(why) = now.differs(&page) {
            return Err(why.into());
        }
        let name = line(&page, "key")
            .filter(|k| is_name(k))
            .ok_or("its key has no name")?;
        let key = self.keys.get(name).map_err(|e| match e.kind() {
            ErrorKind::NotFound => "its key is not in the keychain".to_string(),
            _ => e.to_string(),
        })?;
        let window = line(&page, "window").unwrap_or_default().to_string();
        let file = File::open(self.dir.join(STATE)).map_err(io)?;
        let (ours, theirs) = UnixStream::pair().map_err(io)?;
        let copy = std::thread::Builder::new()
            .name("take out".into())
            .spawn(move || {
                let mut to = &ours;
                seal::open(&mut BufReader::with_capacity(1 << 20, file), &mut to, &key)
            })
            .map_err(io)?;
        let loading = Loading {
            place: self.clone(),
            copy: Some(copy),
            window,
        };
        Ok((loading, theirs))
    }
}

// The name of a key, as `save` makes it: it is put into a path and into a query.
fn is_name(name: &str) -> bool {
    name.len() == 32 && name.bytes().all(|b| b.is_ascii_hexdigit())
}

fn end(copy: &mut Option<JoinHandle<io::Result<u64>>>) -> io::Result<u64> {
    let copy = copy.take().ok_or(io::Error::other("it is over"))?;
    copy.join()
        .unwrap_or_else(|_| Err(io::Error::other("the copy ended in a fault")))
}

/// A machine that is being put away.
pub struct Saving {
    place: Place,
    name: String,
    copy: Option<JoinHandle<io::Result<u64>>>,
    over: Option<Receiver<()>>,
    bytes: u64,
}

impl Saving {
    /// Nothing ever comes from this, and it is cut off when the copy has ended and its file is on the
    /// disk: for a thread that may wait for a slow one, before the app's own asks `whole`.
    pub fn over(&mut self) -> Option<Receiver<()>> {
        self.over.take()
    }

    /// QEMU has said that its memory is out. From here on the disk has all of it, and it needs only its
    /// page's name: up to `keep` the machine may still go on instead. `window` is where the window was.
    pub fn whole(&mut self, belongs: &Belongs, window: &str) -> io::Result<()> {
        self.bytes = end(&mut self.copy)?;
        self.page(belongs, window)
    }

    fn page(&self, belongs: &Belongs, window: &str) -> io::Result<()> {
        // Over the page that has only the name, in one step: at no time is the name nowhere.
        let whole = self.place.dir.join("state.about.whole");
        let mut file = private(&whole, false)?;
        let window = window.lines().next().unwrap_or_default();
        file.write_all(belongs.page(&self.name, window).as_bytes())?;
        no_backup_takes(&whole);
        flush::file(&file)?;
        fs::rename(&whole, self.place.dir.join(PART))
    }

    /// QEMU has ended, and the state waits. The bytes it has. A disk that changed after `whole` is
    /// looked at again: `belongs` is how things are now.
    pub fn keep(self, belongs: &Belongs, window: &str) -> io::Result<u64> {
        let kept = self.name_it(belongs, window);
        if kept.is_err() {
            self.place.throw_away().ok();
        }
        kept.map(|()| self.bytes)
    }

    fn name_it(&self, belongs: &Belongs, window: &str) -> io::Result<()> {
        let (part, dir) = (self.place.dir.join(PART), &self.place.dir);
        if belongs.differs(&fs::read_to_string(&part)?).is_some() {
            self.page(belongs, window)?;
        }
        fs::rename(&part, dir.join(PAGE))?;
        flush::file(&File::open(dir)?)
    }

    /// The machine goes on, or is gone: nothing is kept. Why, if the file was the reason.
    pub fn give_up(mut self) -> Option<String> {
        // The copy ends when the last holder of the other end has let go of it.
        let why = self
            .copy
            .is_some()
            .then(|| end(&mut self.copy).err())
            .flatten();
        if let Err(e) = self.place.throw_away() {
            eprintln!("thylacine-mac: what was put away already stays: {e}");
        }
        why.map(|e| e.to_string())
    }
}

/// A machine that is being taken out.
pub struct Loading {
    place: Place,
    copy: Option<JoinHandle<io::Result<u64>>>,
    window: String,
}

impl Loading {
    /// Where the window was.
    pub fn window(&self) -> &str {
        &self.window
    }

    /// QEMU has the memory. The state cannot be loaded again from here on, so this comes before the
    /// machine runs, and the state and its key are gone. The bytes it had.
    pub fn used(mut self) -> io::Result<u64> {
        let n = end(&mut self.copy)?;
        let dir = &self.place.dir;
        fs::rename(dir.join(PAGE), dir.join(USED))?;
        flush::file(&File::open(dir)?)?;
        // What does not go now is tried again at the next start.
        self.place.clear();
        if let Err(e) = gone(&dir.join(STATE)) {
            eprintln!("thylacine-mac: {}: {e}", dir.join(STATE).display());
        }
        Ok(n)
    }

    /// QEMU did not take it: why, if the file was the reason.
    pub fn failed(mut self) -> Option<String> {
        match end(&mut self.copy) {
            // QEMU let go first.
            Err(e) if e.kind() == ErrorKind::BrokenPipe => None,
            Err(e) => Some(e.to_string()),
            Ok(_) => None,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Read;

    struct Here(PathBuf);
    impl Drop for Here {
        fn drop(&mut self) {
            fs::remove_dir_all(&self.0).ok();
        }
    }

    fn here(name: &str) -> (Here, Place) {
        let dir = std::env::temp_dir().join(format!("saved.{name}.{}", std::process::id()));
        fs::create_dir(&dir).unwrap();
        fs::create_dir(dir.join("keys")).unwrap();
        fs::create_dir(dir.join("system")).unwrap();
        for f in ["pool", "disk"] {
            fs::write(dir.join(f), f).unwrap();
        }
        let place = Place::new(&dir.join("system"), Keys::In(dir.join("keys")));
        (Here(dir), place)
    }

    fn belongs(at: &Here) -> Belongs {
        Belongs {
            helper: "11.1.4 abc".into(),
            mac: "Apple M2".into(),
            machine: "cpus 4 memory 2048 sound".into(),
            pool: Mark::of(&at.0.join("pool")).unwrap(),
            disk: Mark::of(&at.0.join("disk")).unwrap(),
        }
    }

    fn count(dir: &Path) -> usize {
        fs::read_dir(dir).unwrap().count()
    }

    #[test]
    fn the_end_of_the_copy_is_heard_before_anybody_asks_for_it() {
        let (at, place) = here("over");
        let (mut saving, mut way) = place.save().unwrap();
        let over = saving.over().unwrap();
        way.write_all(b"what it had in memory").unwrap();
        assert_eq!(over.try_recv(), Err(std::sync::mpsc::TryRecvError::Empty));
        drop(way);
        let limit = std::time::Duration::from_secs(10);
        let end = Err(std::sync::mpsc::RecvTimeoutError::Disconnected);
        assert_eq!(over.recv_timeout(limit), end);
        saving.whole(&belongs(&at), "").unwrap();
        assert_eq!(saving.keep(&belongs(&at), "").unwrap(), 21);
    }

    #[test]
    fn a_save_that_cannot_begin_leaves_nothing() {
        let (at, mut place) = here("begin");
        place.keys = Keys::In(at.0.join("nowhere"));
        assert!(place.save().is_err());
        assert_eq!(count(&at.0.join("system")), 0);
    }

    fn put_away(at: &Here, place: &Place, memory: &[u8]) {
        let (mut saving, mut to) = place.save().unwrap();
        to.write_all(memory).unwrap();
        drop(to);
        saving.whole(&belongs(at), "1 2 3 4").unwrap();
        assert!(
            place.load(&belongs(at)).is_err(),
            "not before QEMU has ended"
        );
        assert_eq!(
            saving.keep(&belongs(at), "1 2 3 4").unwrap(),
            memory.len() as u64
        );
    }

    #[test]
    fn a_machine_is_put_away_and_taken_out_once() {
        let (at, place) = here("once");
        assert!(!place.waits().unwrap(), "nothing waits yet");
        let memory: Vec<u8> = (0..3_000_000u32).map(|i| (i * 7 >> 3) as u8).collect();
        put_away(&at, &place, &memory);
        assert!(place.waits().unwrap());
        assert_eq!(count(&at.0.join("keys")), 1);

        let (loading, mut from) = place.load(&belongs(&at)).unwrap();
        let mut got = Vec::new();
        from.read_to_end(&mut got).unwrap();
        assert!(got == memory, "the memory is what it was");
        assert_eq!(loading.window(), "1 2 3 4");
        assert_eq!(loading.used().unwrap(), memory.len() as u64);
        // Now, and not when somebody looks whether a machine waits, which throws away what is left.
        assert_eq!(count(&at.0.join("keys")), 0, "its key is gone");
        assert_eq!(count(&at.0.join("system")), 0, "and all of it");
        assert!(place.load(&belongs(&at)).is_err(), "not a second time");
        assert!(!place.waits().unwrap());
    }

    #[test]
    fn a_state_for_another_machine_is_not_loaded_and_stays() {
        let (at, place) = here("other");
        put_away(&at, &place, b"memory");
        let right = belongs(&at);
        let other = |b: Belongs| place.load(&b).err().expect("refused");
        assert!(other(Belongs {
            helper: "11.1.5 abc".into(),
            ..right.clone()
        })
        .contains("version"));
        assert!(other(Belongs {
            mac: "Apple M4".into(),
            ..right.clone()
        })
        .contains("kind of Mac"));
        assert!(other(Belongs {
            machine: "cpus 8".into(),
            ..right.clone()
        })
        .contains("settings"));
        for f in ["pool", "disk"] {
            let was = fs::read(at.0.join(f)).unwrap();
            fs::write(at.0.join(f), "another").unwrap();
            assert!(other(belongs(&at)).contains("disk"), "{f}");
            fs::write(at.0.join(f), was).unwrap();
        }
        assert!(place.waits().unwrap(), "it is still there");
        assert!(
            place.load(&right).is_ok(),
            "for the machine that it belongs to"
        );
        place.throw_away().unwrap();
        assert!(!place.waits().unwrap());
        assert_eq!(count(&at.0.join("keys")), 0);
    }

    // The disk's time is the file's, to the nanosecond, and not only its length.
    #[test]
    fn a_disk_of_the_same_length_is_another_one() {
        let (at, place) = here("length");
        put_away(&at, &place, b"memory");
        std::thread::sleep(std::time::Duration::from_millis(5));
        fs::write(at.0.join("pool"), "POOL").unwrap();
        assert!(place.load(&belongs(&at)).err().unwrap().contains("disk"));
    }

    #[test]
    fn what_a_crash_left_is_no_machine_and_leaves_no_key() {
        let (at, place) = here("crash");
        let (saving, mut to) = place.save().unwrap();
        to.write_all(b"half of it").unwrap();
        assert_eq!(
            count(&at.0.join("keys")),
            1,
            "premise: the key is kept already"
        );
        // The app dies here: nobody calls keep or give_up.
        drop(to);
        std::mem::forget(saving);
        assert!(place.load(&belongs(&at)).is_err());
        assert!(!place.waits().unwrap());
        assert_eq!(count(&at.0.join("keys")), 0);
        assert_eq!(count(&at.0.join("system")), 0);
        // And in the middle of a load.
        put_away(&at, &place, b"memory");
        let (loading, from) = place.load(&belongs(&at)).unwrap();
        drop(from);
        std::mem::forget(loading);
        assert!(place.waits().unwrap(), "QEMU never had it: it waits still");
        let (loading, mut from) = place.load(&belongs(&at)).unwrap();
        from.read_to_end(&mut Vec::new()).unwrap();
        loading.used().unwrap();
        assert!(!place.waits().unwrap(), "QEMU had it");
        assert_eq!(count(&at.0.join("keys")), 0);
    }

    #[test]
    fn a_machine_that_goes_on_after_all_leaves_nothing() {
        let (at, place) = here("on");
        let (saving, mut to) = place.save().unwrap();
        to.write_all(b"some of it").unwrap();
        drop(to);
        assert_eq!(saving.give_up(), None, "the file was not the reason");
        assert!(!place.waits().unwrap());
        assert_eq!(count(&at.0.join("system")) + count(&at.0.join("keys")), 0);
        // And when the disk has all of it already.
        let (mut saving, to) = place.save().unwrap();
        drop(to);
        saving.whole(&belongs(&at), "").unwrap();
        assert_eq!(saving.give_up(), None);
        assert!(!place.waits().unwrap());
        assert_eq!(count(&at.0.join("system")) + count(&at.0.join("keys")), 0);
    }

    // What QEMU does as it ends is in the disk's time as well.
    #[test]
    fn a_disk_that_changed_while_qemu_ended_is_the_states_all_the_same() {
        let (at, place) = here("late");
        let (mut saving, to) = place.save().unwrap();
        drop(to);
        saving.whole(&belongs(&at), "a window").unwrap();
        std::thread::sleep(std::time::Duration::from_millis(5));
        fs::write(at.0.join("pool"), "POOL").unwrap();
        saving.keep(&belongs(&at), "a window").unwrap();
        let (loading, _from) = place.load(&belongs(&at)).unwrap();
        assert_eq!(loading.window(), "a window");
    }

    // A keychain that is locked must not leave a state that nobody can load or throw away.
    #[test]
    fn a_key_that_cannot_be_deleted_now_is_deleted_later() {
        let (at, place) = here("locked");
        put_away(&at, &place, b"memory");
        let (keys, away) = (at.0.join("keys"), at.0.join("away"));
        fs::rename(&keys, &away).unwrap();
        fs::write(&keys, "no directory: nothing in it can be looked for").unwrap();
        place.throw_away().unwrap();
        assert!(!place.waits().unwrap());
        assert!(!at.0.join("system").join(STATE).exists());
        assert!(
            at.0.join("system").join(USED).exists(),
            "it still says which key"
        );
        fs::remove_file(&keys).unwrap();
        fs::rename(&away, &keys).unwrap();
        assert!(!place.waits().unwrap());
        assert_eq!(count(&at.0.join("system")) + count(&keys), 0);
    }

    #[test]
    fn a_page_that_a_crash_left_is_in_nobodys_way() {
        let (at, place) = here("page");
        let part = at.0.join("system").join(PART);
        fs::write(&part, [0xFF, 0xFE, 0]).unwrap();
        put_away(&at, &place, b"memory");
        assert!(place.waits().unwrap(), "one that is no text");
        // And one whose key the keychain does not let go of: the reason is the keychain's.
        let (saving, to) = place.save().unwrap();
        drop(to);
        std::mem::forget(saving);
        let (keys, away) = (at.0.join("keys"), at.0.join("away"));
        fs::rename(&keys, &away).unwrap();
        fs::write(&keys, "no directory").unwrap();
        let why = place.save().err().expect("refused").to_string();
        assert!(why.contains("keychain"), "{why}");
        assert!(part.exists(), "it still says which key");
        fs::remove_file(&keys).unwrap();
        fs::rename(&away, &keys).unwrap();
        put_away(&at, &place, b"memory");
        assert_eq!(count(&keys), 1);
    }

    #[test]
    fn a_state_whose_key_is_lost_or_whose_bytes_are_not_its_own_says_so() {
        let (at, place) = here("key");
        put_away(&at, &place, &[5; 5000]);
        let state = at.0.join("system").join(STATE);
        let mut bytes = fs::read(&state).unwrap();
        bytes[2000] ^= 1;
        fs::write(&state, bytes).unwrap();
        let (loading, mut from) = place.load(&belongs(&at)).unwrap();
        let mut got = Vec::new();
        from.read_to_end(&mut got).unwrap();
        assert!(got.is_empty(), "nothing of it reaches QEMU");
        assert!(loading.failed().unwrap().contains("not as it was written"));
        let key = fs::read_dir(at.0.join("keys")).unwrap().next().unwrap();
        fs::remove_file(key.unwrap().path()).unwrap();
        assert!(place
            .load(&belongs(&at))
            .err()
            .unwrap()
            .contains("keychain"));
        assert!(place.waits().unwrap() && place.throw_away().is_ok());
    }

    #[test]
    fn the_macs_processor_has_a_name() {
        let name = mac().unwrap();
        assert!(
            name.starts_with("Apple") && !name.contains('\0'),
            "{name:?}"
        );
    }

    // Asked of the files and not of tmutil: it leaves out all of the directory that this test is in.
    #[test]
    fn no_backup_takes_any_of_it() {
        let marked = |file: &Path| {
            let file = std::ffi::CString::new(file.to_str().unwrap()).unwrap();
            let name = c"com.apple.metadata:com_apple_backup_excludeItem";
            // SAFETY: two names that end in a zero, and no room for an answer: only its length is asked.
            unsafe {
                libc::getxattr(file.as_ptr(), name.as_ptr(), std::ptr::null_mut(), 0, 0, 0) > 0
            }
        };
        let (at, place) = here("backup");
        assert!(!marked(&at.0.join("pool")));
        put_away(&at, &place, b"memory");
        for f in [STATE, PAGE] {
            assert!(marked(&at.0.join("system").join(f)), "{f}");
        }
    }

    #[test]
    fn only_the_owner_reads_any_of_it() {
        let (at, place) = here("mode");
        put_away(&at, &place, b"memory");
        for f in fs::read_dir(at.0.join("system")).unwrap() {
            let f = f.unwrap();
            assert_eq!(
                f.metadata().unwrap().mode() & 0o777,
                0o600,
                "{:?}",
                f.path()
            );
        }
    }

    // One step with the real keychain, which the word names. Two copies of this program that are signed apart
    // are to a keychain what an app is and the version after it.
    #[test]
    #[ignore = "it uses this Mac's keychain, and is for a Mac that is nobody's"]
    fn a_keychain_that_is_nobodys() {
        let step = std::env::var("THYLACINE_NOBODYS_KEYCHAIN")
            .expect("THYLACINE_NOBODYS_KEYCHAIN=<step>, on a Mac that is nobody's");
        let (keys, name) = (Keys::Keychain, "a test's");
        let key = Key::from_bytes(&[7; 64]).unwrap();
        let done = match step.as_str() {
            "keep" => keys.keep(name, &key),
            "get" => keys.get(name).map(|k| assert_eq!(k.bytes(), key.bytes())),
            "forget" => keys.forget(name),
            _ => panic!("no step {step}"),
        };
        println!("the keychain, {step}: {done:?}");
        done.unwrap();
    }
}
