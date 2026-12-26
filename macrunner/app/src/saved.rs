// A machine that was put away when its window was closed (docs/MAC-RUNNER.md 4.8): its memory, sealed
// (seal.rs), in the directory of the system it ran, a page beside it that says what it belongs to, and
// the key, which is in the Mac's keychain.
//
// The page is the last to come and the first to go. A state without a page is what a crash left of one
// that was being written or was loaded, and is thrown away: a memory belongs to its disks as they were
// at one moment, and goes on from there once. `Free` and `Ended` have the compiler hold the app to that.
//
// The person's home has a list with the names of its keys, each from before the key is kept until the
// keychain has deleted it. So there is no key that nobody knows of, and one that the keychain does not let
// go of now is in nobody's way.
use crate::flush;
use crate::helper::Ended;
use crate::install;
use crate::seal::{self, Key};
use objc2::runtime::AnyObject;
use objc2_core_foundation::{CFBoolean, CFData, CFDictionary, CFRetained, CFString, CFType};
use objc2_foundation::{NSNumber, NSString, NSURLIsExcludedFromBackupKey, NSURL};
use std::ffi::c_void;
use std::fs::{self, File, OpenOptions};
use std::io::{self, BufReader, BufWriter, ErrorKind, Write};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::sync::mpsc::{channel, Receiver};
use std::sync::Mutex;
use std::thread::JoinHandle;

const FORMAT: &str = "thylacine saved machine 1";
const STATE: &str = "state";
const PAGE: &str = "state.about";
/// The page until QEMU has ended.
const PART: &str = "state.about.new";
/// Why a state was thrown away, until the person has been told.
const LOST: &str = "state.lost";
// What is in it from the first byte of a state on, until all of it is there or somebody knows more.
const CUT_SHORT: &str = "the app ended before all of it was on the disk";
/// The list of the keys, in the home.
const NAMES: &str = "saved-keys";

/// A state leaves so much of the Mac's disk to everybody else, and looks after each so many bytes.
const ROOM: u64 = 1 << 30;
const LOOK: u64 = 1 << 26;

/// Nothing on the disk is the memory of the machine that is there, so it may run.
#[derive(Debug, PartialEq)]
pub struct Free(());

impl Free {
    /// For a machine that is never put away.
    pub fn without_a_place() -> Free {
        Free(())
    }

    /// For one that runs in a person's system and has no place there: a test's, which was not told where the
    /// keys are. It could neither take out what waits nor say that it is gone.
    pub fn where_none_waits(system: &Path) -> io::Result<Free> {
        match system.join(PAGE).try_exists()? {
            true => Err(io::Error::other(
                "a machine that was put away waits there, and this run was not told where its key is",
            )),
            false => Ok(Free(())),
        }
    }
}

/// Why a machine that waits is not taken out.
#[derive(Debug, PartialEq)]
pub enum No {
    /// It cannot go on, now or later.
    Never(String),
    /// The keychain or the disk refuses something now. What waits is as good as before.
    Now(String),
}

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

/// For the mark of a disk that the machine did not have.
const NONE: &str = "none";
const NOT_THERE: &str = "the disk with the system's files is not there";

/// What has to be the same for a state to be loaded.
#[derive(Clone, Debug, PartialEq)]
pub struct Belongs {
    /// The helper that wrote it: another QEMU may lay a machine out differently.
    pub helper: String,
    /// The Mac's processor, which the guest's is.
    pub mac: String,
    /// The machine, as far as its arguments may differ from one start to the next.
    pub machine: String,
    /// The system's disk, if the machine has one. The guest has read files of it.
    pub system: Option<Mark>,
    pub pool: Mark,
    /// The one for the guest's own tests, which a person's machine does not have.
    pub disk: Option<Mark>,
}

impl Belongs {
    /// The same, for a machine that runs and was given this disk with the system's files, or none. Its memory is of
    /// that one, so it is not put away as a machine with another, or with none.
    pub fn of_one_with(self, given: &Option<Mark>) -> Result<Belongs, String> {
        match &self.system {
            now if now == given => Ok(self),
            None => Err(NOT_THERE.into()),
            Some(_) => Err("the disk with the system's files is another one now".into()),
        }
    }

    // Whether the machine of this page had the system's disk, and now there is none.
    fn misses(&self, page: &str) -> bool {
        self.system.is_none() && line(page, "system").is_some_and(|l| l != NONE)
    }

    fn page(&self, key: &str, window: &str) -> String {
        format!(
            "{FORMAT}\nhelper {}\nmac {}\nmachine {}\nsystem {}\npool {}\ndisk {}\nkey {key}\nwindow {window}\nend\n",
            self.helper,
            self.mac,
            self.machine,
            line_of(&self.system),
            self.pool.line(),
            line_of(&self.disk)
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
        } else if !is("system", &line_of(&self.system))
            || !is("pool", &self.pool.line())
            || !is("disk", &line_of(&self.disk))
        {
            Some("the machine's disk has changed since")
        } else {
            None
        }
    }
}

fn line_of(mark: &Option<Mark>) -> String {
    mark.as_ref().map_or(NONE.into(), Mark::line)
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

/// What the name of a key in a directory begins with.
const TESTS: &str = "test-";
const SERVICE: &str = "org.thylacine.mac";
const LABEL: &str = "Thylacine: a machine that was put away";
const NOT_FOUND: i32 = -25300;
/// What macOS says to an app that would delete the item of another one, or of its own version before.
const ANOTHERS: i32 = -25244;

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
    fn SecCopyErrorMessageString(status: i32, reserved: *const c_void) -> *const CFString;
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
        n => {
            let kind = match n {
                ANOTHERS => ErrorKind::PermissionDenied,
                _ => ErrorKind::Other,
            };
            Err(io::Error::new(kind, format!("{what}: {}", in_words(n))))
        }
    }
}

// What macOS calls an error of the keychain.
fn in_words(status: i32) -> String {
    // SAFETY: any number, and nothing for the argument that is kept for later. The string is this
    // function's to release.
    let words = unsafe {
        let words = SecCopyErrorMessageString(status, std::ptr::null());
        std::ptr::NonNull::new(words.cast_mut()).map(|w| CFRetained::from_raw(w))
    };
    match words {
        Some(words) => format!("{words} ({status})"),
        None => format!("the keychain's error {status}"),
    }
}

impl Keys {
    // How the names begin. A page and the list tell by it where a key is: one that is kept elsewhere is not
    // one that is gone.
    fn mark(&self) -> &'static str {
        match self {
            Keys::Keychain => "",
            Keys::In(_) => TESTS,
        }
    }

    fn has(&self, name: &str) -> bool {
        name.starts_with(TESTS) == !self.mark().is_empty()
    }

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
                    let what = "the keychain has something else by the name of its key";
                    io::Error::new(ErrorKind::InvalidData, what)
                })?;
                data.to_vec()
            }
        };
        let length = || io::Error::new(ErrorKind::InvalidData, "its key has another length");
        Key::from_bytes(&bytes).ok_or_else(length)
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

// The state's file, which stops while there is still room on the Mac's disk for everybody else.
struct Leaves<'a> {
    to: File,
    place: &'a Place,
    until: u64,
}

impl Write for Leaves<'_> {
    fn write(&mut self, bytes: &[u8]) -> io::Result<usize> {
        if self.until == 0 {
            self.place.room()?;
            self.until = LOOK;
        }
        let n = self
            .to
            .write(&bytes[..bytes.len().min(self.until as usize)])?;
        self.until -= n as u64;
        Ok(n)
    }

    fn flush(&mut self) -> io::Result<()> {
        self.to.flush()
    }
}

/// The place for one system's state.
#[derive(Clone, Debug)]
pub struct Place {
    dir: PathBuf,
    /// The directory that the person's systems are in. This process alone has it.
    home: PathBuf,
    keys: Keys,
    room: fn(&Path) -> io::Result<u64>,
}

impl Place {
    pub fn new(system: &Path, keys: Keys) -> Place {
        Place {
            dir: system.into(),
            home: system.parent().unwrap_or(system).into(),
            keys,
            room: install::room_on,
        }
    }

    // Where the disk does not say what room it has, the writing finds out.
    fn room(&self) -> io::Result<()> {
        match (self.room)(&self.dir) {
            Ok(room) if room < ROOM + LOOK => Err(io::Error::new(
                ErrorKind::StorageFull,
                "there is not enough room on this Mac's disk, of which 1 GB is left free",
            )),
            _ => Ok(()),
        }
    }

    /// Whether a machine waits here. What a crash left is thrown away.
    pub fn waits(&self) -> io::Result<bool> {
        let there = self.dir.join(PAGE).try_exists()?;
        // A reason beside a page: the power went before the page did.
        self.sweep([PART, if there { LOST } else { STATE }]);
        Ok(there)
    }

    // None of these is a machine, so one that stays is in nobody's way, and the next start tries again.
    fn sweep(&self, rest: [&str; 2]) {
        for rest in rest {
            if let Err(e) = gone(&self.dir.join(rest)) {
                eprintln!("thylacine-mac: {}: {e}", self.dir.join(rest).display());
            }
        }
    }

    /// Nothing waits here any more, whatever happens to the power from here on. `why` is kept until the
    /// person has been told.
    pub fn throw_away(&self, why: Option<&str>) -> io::Result<Free> {
        if let Some(why) = why {
            self.keep_why(why);
        }
        gone(&self.dir.join(PAGE))?;
        flush::file(&File::open(&self.dir)?)?;
        self.sweep([PART, STATE]);
        Ok(Free(()))
    }

    fn keep_why(&self, why: &str) {
        let lost = self.dir.join(LOST);
        let kept = private(&lost, false).and_then(|mut file| {
            file.write_all(why.as_bytes())?;
            flush::file(&file)
        });
        if let Err(e) = kept {
            eprintln!("thylacine-mac: {}: {e}", lost.display());
        }
    }

    /// Why the last one that waited here does not go on, if the person has not been told. Also of one that was
    /// to wait here, and never came to it.
    pub fn lost(&self) -> Option<String> {
        let why = fs::read(self.dir.join(LOST)).ok()?;
        Some(String::from_utf8_lossy(&why).into_owned())
    }

    /// The person has been told.
    pub fn told(&self) {
        if let Err(e) = gone(&self.dir.join(LOST)) {
            eprintln!("thylacine-mac: {}: {e}", self.dir.join(LOST).display());
        }
    }

    // The names in the list.
    fn names(&self) -> io::Result<Vec<String>> {
        match fs::read(self.home.join(NAMES)) {
            Ok(text) => Ok(String::from_utf8_lossy(&text)
                .lines()
                .filter(|n| is_name(n))
                .map(String::from)
                .collect()),
            Err(e) if e.kind() == ErrorKind::NotFound => Ok(Vec::new()),
            Err(e) => Err(e),
        }
    }

    // Change the list, which is the old one or the new one at any moment.
    fn list(&self, change: impl FnOnce(&mut Vec<String>)) -> io::Result<()> {
        // A key is deleted on a thread of its own while the next one may be made.
        static ONE: Mutex<()> = Mutex::new(());
        let _one = ONE.lock().unwrap_or_else(|e| e.into_inner());
        let mut names = self.names()?;
        change(&mut names);
        let (list, new) = (self.home.join(NAMES), self.home.join("saved-keys.new"));
        if names.is_empty() {
            return gone(&list);
        }
        let mut file = private(&new, false)?;
        file.write_all((names.join("\n") + "\n").as_bytes())?;
        flush::file(&file)?;
        fs::rename(&new, &list)?;
        flush::file(&File::open(&self.home)?)
    }

    // The keys of the machines that wait, in whichever of the person's systems.
    fn wanted(&self) -> io::Result<Vec<String>> {
        let mut all = Vec::new();
        for entry in fs::read_dir(&self.home)? {
            match fs::read(entry?.path().join(PAGE)) {
                Ok(text) => {
                    all.extend(line(&String::from_utf8_lossy(&text), "key").map(String::from))
                }
                Err(e) if matches!(e.kind(), ErrorKind::NotFound | ErrorKind::NotADirectory) => {}
                Err(e) => return Err(e),
            }
        }
        Ok(all)
    }

    fn old_keys(&self) -> io::Result<Vec<String>> {
        let mut names = self.names()?;
        names.retain(|n| self.keys.has(n));
        if !names.is_empty() {
            let wanted = self.wanted()?;
            names.retain(|n| !wanted.contains(n));
        }
        Ok(names)
    }

    // What the keychain does not let go of now stays in the list. What it never lets this app delete does not:
    // its state is gone, and each start would ask for the password of a locked keychain in vain.
    fn forget(&self, names: Vec<String>) {
        for name in names {
            let gone = match self.keys.forget(&name) {
                Err(e) if e.kind() == ErrorKind::PermissionDenied => {
                    eprintln!("thylacine-mac: an old key stays in the keychain for good: {e}");
                    Ok(())
                }
                gone => gone,
            };
            let gone = gone.and_then(|()| self.list(|all| all.retain(|n| *n != name)));
            if let Err(e) = gone {
                eprintln!("thylacine-mac: an old key stays in the keychain: {e}");
            }
        }
    }

    /// Have the keychain delete the keys that no machine waits for. It may take its time or ask the
    /// person, so nobody waits for it. Not while a machine is being put away: its key has no page yet.
    pub fn forget_old_keys(&self) {
        let begun = self.old_keys().and_then(|names| {
            let place = self.clone();
            if !names.is_empty() {
                std::thread::Builder::new()
                    .name("old keys".into())
                    .spawn(move || place.forget(names))?;
            }
            Ok(())
        });
        if let Err(e) = begun {
            eprintln!("thylacine-mac: old keys in the keychain: {e}");
        }
    }

    /// Take a machine's memory from the other end of the socket that this returns.
    pub fn save(&self) -> io::Result<(Saving, UnixStream)> {
        self.throw_away(None)?;
        self.room()?;
        self.begin().inspect_err(|_| {
            self.throw_away(None).ok();
            self.told();
        })
    }

    fn begin(&self) -> io::Result<(Saving, UnixStream)> {
        let name = Key::new()?.bytes()[..16]
            .iter()
            .fold(String::from(self.keys.mark()), |name, b| {
                format!("{name}{b:02x}")
            });
        let (ours, theirs) = UnixStream::pair()?;
        // For the next start, if this app does not live to say how it went.
        self.keep_why(CUT_SHORT);
        let file = private(&self.dir.join(STATE), true)?;
        no_backup_takes(&self.dir.join(STATE));
        let key = Key::new()?;
        // The name first: a crash from here on leaves one to delete the key by.
        self.list(|names| names.push(name.clone()))?;
        self.keys.keep(&name, &key)?;
        let (going, over) = channel();
        let place = self.clone();
        let copy = std::thread::Builder::new()
            .name("put away".into())
            .spawn(move || {
                let _going = going;
                let to = Leaves {
                    to: file,
                    place: &place,
                    until: 0,
                };
                let mut to = BufWriter::with_capacity(1 << 20, to);
                let n = seal::seal(&mut BufReader::new(ours), &mut to, &key)?;
                flush::file(&to.into_inner().map_err(|e| e.into_error())?.to)?;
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

    /// Whether the system could start from the beginning in the place of the machine that waits: that takes its
    /// disks too.
    pub fn could_start(&self, now: &Belongs) -> bool {
        fs::read(self.dir.join(PAGE))
            .map_or(true, |page| !now.misses(&String::from_utf8_lossy(&page)))
    }

    /// The machine that waits, if it belongs to `now`. An error says why not, and it stays.
    pub fn load(&self, now: &Belongs) -> Result<(Loading, UnixStream), No> {
        let refused = |e: io::Error| No::Now(e.to_string());
        let page = fs::read(self.dir.join(PAGE)).map_err(refused)?;
        let page = String::from_utf8_lossy(&page);
        // A disk that is not there can be put back, and the machine goes on.
        if now.misses(&page) {
            return Err(No::Now(NOT_THERE.into()));
        }
        if let Some(why) = now.differs(&page) {
            return Err(No::Never(why.into()));
        }
        let name = line(&page, "key")
            .filter(|k| is_name(k))
            .ok_or_else(|| No::Never("its key has no name".into()))?;
        if !self.keys.has(name) {
            let why = "its key is not where this run of the app keeps them";
            return Err(No::Now(why.into()));
        }
        let key = self.keys.get(name).map_err(|e| match e.kind() {
            ErrorKind::NotFound => No::Never("its key is not in the keychain".into()),
            ErrorKind::InvalidData => No::Never(e.to_string()),
            _ => refused(e),
        })?;
        let window = line(&page, "window").unwrap_or_default().to_string();
        let file = File::open(self.dir.join(STATE)).map_err(|e| match e.kind() {
            ErrorKind::NotFound => No::Never("its memory is not there".into()),
            _ => refused(e),
        })?;
        let (ours, theirs) = UnixStream::pair().map_err(refused)?;
        let copy = std::thread::Builder::new()
            .name("take out".into())
            .spawn(move || {
                let mut to = &ours;
                seal::open(&mut BufReader::with_capacity(1 << 20, file), &mut to, &key)
            })
            .map_err(refused)?;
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
    let name = name.strip_prefix(TESTS).unwrap_or(name);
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
        let part = self.place.dir.join(PART);
        let mut file = private(&part, true)?;
        let window = window.lines().next().unwrap_or_default();
        file.write_all(belongs.page(&self.name, window).as_bytes())?;
        no_backup_takes(&part);
        flush::file(&file)
    }

    /// QEMU has ended, and the state waits. The bytes it has. QEMU had let go of the disks by the time of
    /// `whole`, so one that is another now, by `belongs`, went on without this memory. If it cannot be kept
    /// it is gone, with what was open: the next start tells why unless this one does (`Place::told`).
    pub fn keep(self, _: Ended, belongs: Result<Belongs, String>) -> Result<u64, String> {
        let (part, dir) = (self.place.dir.join(PART), &self.place.dir);
        let kept = belongs.and_then(|now| {
            let page = fs::read_to_string(&part).map_err(|e| e.to_string())?;
            if let Some(why) = now.differs(&page) {
                return Err(why.into());
            }
            fs::rename(&part, dir.join(PAGE))
                .and_then(|()| flush::file(&File::open(dir)?))
                .map_err(|e| e.to_string())
        });
        match &kept {
            Ok(()) => self.place.told(),
            Err(why) => {
                self.place.throw_away(Some(why)).ok();
            }
        }
        kept.map(|()| self.bytes)
    }

    /// The machine goes on, or its guest has shut down: nothing is kept. Why, if the file was the reason.
    pub fn give_up(mut self) -> (Option<String>, Free) {
        let why = self.ends(None);
        self.place.told();
        // Whatever stays has no page: only `keep` gives it one, and takes this away.
        (why.map(|e| e.to_string()), Free(()))
    }

    /// The machine ended before all of it was out, and what it had in memory is gone with it. The next start
    /// tells `why`, unless this one does (`Place::told`).
    pub fn gone(mut self, why: &str) {
        self.ends(Some(why));
    }

    fn ends(&mut self, why: Option<&str>) -> Option<io::Error> {
        // The copy ends when the last holder of the other end has let go of it.
        let copy = self.copy.is_some().then(|| end(&mut self.copy).err());
        if let Err(e) = self.place.throw_away(why) {
            eprintln!("thylacine-mac: what was put away already stays: {e}");
        }
        copy.flatten()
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

    /// QEMU has the memory. The state cannot be loaded again from here on, and the machine may run. The
    /// bytes it had. Its key goes later (`forget_old_keys`): the keychain could hold the machine up.
    pub fn used(mut self) -> Result<(u64, Free), No> {
        let n = end(&mut self.copy).map_err(spoiled)?;
        match self.place.throw_away(None) {
            Ok(free) => Ok((n, free)),
            // It cannot be asked about any more: no start finds one without its page. Nor can this one go on,
            // for the page may be there again after a power cut.
            Err(e) if matches!(self.place.dir.join(PAGE).try_exists(), Ok(false)) => {
                Err(No::Never(e.to_string()))
            }
            Err(e) => Err(No::Now(e.to_string())),
        }
    }

    /// QEMU did not take it, and `refused` is what it said to it. One that has ended without a word says
    /// nothing against the state: somebody ended it, or the Mac did.
    pub fn failed(mut self, refused: Option<String>) -> No {
        match (end(&mut self.copy), refused) {
            // QEMU had not let go first, so the file was the reason.
            (Err(e), _) if e.kind() != ErrorKind::BrokenPipe => spoiled(e),
            (_, Some(why)) => No::Never(why),
            (_, None) => No::Now("the program that runs it ended".into()),
        }
    }
}

// Bytes that are not the state's own never will be. A disk that does not read now may read later.
fn spoiled(e: io::Error) -> No {
    match e.kind() {
        ErrorKind::InvalidData => No::Never(e.to_string()),
        _ => No::Now(e.to_string()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Read;
    use std::os::unix::fs::PermissionsExt;
    use std::sync::atomic::{AtomicU64, Ordering};

    struct Here(PathBuf);
    impl Drop for Here {
        fn drop(&mut self) {
            fs::remove_dir_all(&self.0).ok();
        }
    }

    fn here(name: &str) -> (Here, Place) {
        static MADE: AtomicU64 = AtomicU64::new(0);
        let n = MADE.fetch_add(1, Ordering::Relaxed);
        let dir = std::env::temp_dir().join(format!("saved.{name}.{}.{n}", std::process::id()));
        fs::create_dir(&dir).unwrap();
        fs::create_dir(dir.join("keys")).unwrap();
        fs::create_dir(dir.join("system")).unwrap();
        for f in ["system.img", "pool", "disk"] {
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
            system: Some(Mark::of(&at.0.join("system.img")).unwrap()),
            pool: Mark::of(&at.0.join("pool")).unwrap(),
            disk: Some(Mark::of(&at.0.join("disk")).unwrap()),
        }
    }

    fn count(dir: &Path) -> usize {
        fs::read_dir(dir).unwrap().count()
    }

    fn ended() -> Ended {
        Ended::of_a_test()
    }

    // What the app does on a thread of its own.
    fn forget(place: &Place) {
        place.forget(place.old_keys().unwrap());
    }

    // Of two systems and the keychain, whether there is nothing and the list says so.
    fn nothing_of(at: &Here) -> bool {
        count(&at.0.join("system")) == 0
            && count(&at.0.join("keys")) == 0
            && !at.0.join(NAMES).exists()
    }

    // A keychain that is locked, in the end: nothing in it can be looked for.
    fn lock(at: &Here) {
        fs::rename(at.0.join("keys"), at.0.join("away")).unwrap();
        fs::write(at.0.join("keys"), "no directory").unwrap();
    }

    fn unlock(at: &Here) {
        fs::remove_file(at.0.join("keys")).unwrap();
        fs::rename(at.0.join("away"), at.0.join("keys")).unwrap();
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
        assert_eq!(saving.keep(ended(), Ok(belongs(&at))).unwrap(), 21);
    }

    #[test]
    fn a_save_that_cannot_begin_leaves_nothing() {
        let (at, mut place) = here("begin");
        place.keys = Keys::In(at.0.join("nowhere"));
        assert!(place.save().is_err());
        assert_eq!(count(&at.0.join("system")), 0);
        place.keys = Keys::In(at.0.join("keys"));
        forget(&place);
        assert!(nothing_of(&at), "the name of the key that was never kept");
    }

    #[test]
    fn a_state_leaves_room_on_the_macs_disk() {
        let (at, mut place) = here("room");
        place.room = |_| Ok(ROOM + LOOK - 1);
        let why = place.save().err().expect("refused").to_string();
        assert!(why.contains("not enough room"), "{why}");
        assert!(nothing_of(&at), "and before anything was begun");
        // There is enough for the first piece, and after that no more.
        static LOOKS: AtomicU64 = AtomicU64::new(0);
        place.room = |_| match LOOKS.fetch_add(1, Ordering::Relaxed) {
            0 | 1 => Ok(ROOM + LOOK),
            _ => Ok(ROOM),
        };
        let (saving, mut to) = place.save().unwrap();
        let some = vec![1u8; 1 << 20];
        let written = (0..80).take_while(|_| to.write_all(&some).is_ok()).count() as u64;
        assert!((LOOK >> 20..80).contains(&written), "{written} MB");
        drop(to);
        let why = saving.give_up().0.expect("the file is the reason");
        assert!(why.contains("not enough room"), "{why}");
        forget(&place);
        assert!(nothing_of(&at));
        assert_eq!(LOOKS.load(Ordering::Relaxed), 3, "each LOOK bytes");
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
            saving.keep(ended(), Ok(belongs(at))).unwrap(),
            memory.len() as u64
        );
    }

    #[test]
    fn a_machine_is_put_away_and_taken_out_once() {
        let (at, place) = here("once");
        assert!(!place.waits().unwrap(), "nothing waits yet");
        let memory: Vec<u8> = (0..3_000_000u32).map(|i| ((i * 7) >> 3) as u8).collect();
        put_away(&at, &place, &memory);
        assert!(place.waits().unwrap());
        assert_eq!(count(&at.0.join("keys")), 1);

        let (loading, mut from) = place.load(&belongs(&at)).unwrap();
        let mut got = Vec::new();
        from.read_to_end(&mut got).unwrap();
        assert!(got == memory, "the memory is what it was");
        assert_eq!(loading.window(), "1 2 3 4");
        assert_eq!(loading.used().unwrap(), (memory.len() as u64, Free(())));
        // Now, and not when somebody looks whether a machine waits, which throws away what is left.
        assert_eq!(count(&at.0.join("system")), 0, "all of it is gone");
        forget(&place);
        assert!(nothing_of(&at), "and its key");
        assert!(place.load(&belongs(&at)).is_err(), "not a second time");
        assert!(!place.waits().unwrap());
    }

    #[test]
    fn a_state_for_another_machine_is_not_loaded_and_stays() {
        let (at, place) = here("other");
        put_away(&at, &place, b"memory");
        let right = belongs(&at);
        let other = |b: Belongs| match place.load(&b) {
            Err(No::Never(why)) => why,
            Err(No::Now(why)) => panic!("that it is another's does not pass: {why}"),
            Ok(_) => panic!("not refused"),
        };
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
        let another = || Mark::of(&at.0.join("keys")).unwrap();
        let changes: [fn(&mut Belongs, Mark); 4] = [
            |b, m| b.pool = m,
            |b, m| b.disk = Some(m),
            |b, _| b.disk = None,
            |b, m| b.system = Some(m),
        ];
        for (n, change) in changes.iter().enumerate() {
            let mut b = right.clone();
            change(&mut b, another());
            assert!(other(b).contains("disk"), "{n}");
        }
        // The disk with the system's files is not there now. It can come back, also where the machine is
        // another one without it.
        let gone = Belongs {
            machine: "without that disk".into(),
            system: None,
            ..right.clone()
        };
        match place.load(&gone) {
            Err(No::Now(why)) => assert!(why.contains("is not there"), "{why}"),
            Err(No::Never(why)) => panic!("thrown away for a disk that can come back: {why}"),
            Ok(_) => panic!("not refused"),
        }
        // Nor does it start from the beginning then, and with its disk it does.
        assert!(!place.could_start(&gone) && place.could_start(&right));
        // A machine that runs is put away with the disk that it was given, and not without it or with another.
        let refused = |now: &Belongs, given| now.clone().of_one_with(&given).unwrap_err();
        assert!(refused(&gone, right.system.clone()).contains("is not there"));
        assert!(refused(&right, Some(another())).contains("another one"));
        assert!(refused(&right, None).contains("another one"));
        assert_eq!(gone.clone().of_one_with(&None), Ok(gone));
        assert_eq!(right.clone().of_one_with(&right.system), Ok(right.clone()));
        // As the app finds it: by the file, and not by what is in it.
        fs::write(at.0.join("pool"), "another").unwrap();
        assert!(other(belongs(&at)).contains("disk"));
        assert!(place.waits().unwrap(), "it is still there");
        assert!(
            place.load(&right).is_ok(),
            "for the machine that it belongs to"
        );
        place.throw_away(None).unwrap();
        assert!(!place.waits().unwrap());
        forget(&place);
        assert!(nothing_of(&at));
    }

    // It is told at the next start if this one ends before the person was.
    #[test]
    fn why_a_state_was_thrown_away_is_kept_until_it_is_told() {
        let (at, place) = here("why");
        put_away(&at, &place, b"memory");
        place.throw_away(Some("another version saved it")).unwrap();
        assert!(!place.waits().unwrap());
        assert_eq!(place.lost().unwrap(), "another version saved it");
        place.throw_away(None).unwrap();
        assert!(place.lost().is_some(), "that nothing waits is no news");
        place.told();
        assert_eq!(place.lost(), None);
        // The power went after the reason was written and before the page was gone.
        put_away(&at, &place, b"memory");
        fs::write(at.0.join("system").join(LOST), "too early").unwrap();
        assert!(place.waits().unwrap());
        assert_eq!(place.lost(), None);
        assert!(place.load(&belongs(&at)).is_ok());
    }

    // The disk's time is the file's, to the nanosecond, and not only its length.
    #[test]
    fn a_disk_of_the_same_length_is_another_one() {
        let (at, place) = here("length");
        put_away(&at, &place, b"memory");
        std::thread::sleep(std::time::Duration::from_millis(5));
        fs::write(at.0.join("pool"), "POOL").unwrap();
        assert_eq!(
            place.load(&belongs(&at)).err(),
            Some(No::Never("the machine's disk has changed since".into()))
        );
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
        assert_eq!(place.lost().as_deref(), Some(CUT_SHORT));
        place.told();
        assert_eq!(count(&at.0.join("system")), 0);
        forget(&place);
        assert!(nothing_of(&at), "the list knew of it");
        // When all of it was there and QEMU had not ended.
        let (mut saving, to) = place.save().unwrap();
        drop(to);
        saving.whole(&belongs(&at), "").unwrap();
        std::mem::forget(saving);
        assert!(!place.waits().unwrap());
        assert_eq!(place.lost().as_deref(), Some(CUT_SHORT));
        place.told();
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
        forget(&place);
        assert!(nothing_of(&at));
    }

    #[test]
    fn a_machine_that_goes_on_after_all_leaves_nothing() {
        let (at, place) = here("on");
        let (saving, mut to) = place.save().unwrap();
        to.write_all(b"some of it").unwrap();
        drop(to);
        assert_eq!(saving.give_up().0, None, "the file was not the reason");
        assert!(!place.waits().unwrap());
        forget(&place);
        assert!(nothing_of(&at));
        // And when the disk has all of it already.
        let (mut saving, to) = place.save().unwrap();
        drop(to);
        saving.whole(&belongs(&at), "").unwrap();
        assert_eq!(saving.give_up().0, None);
        assert!(!place.waits().unwrap());
        forget(&place);
        assert!(nothing_of(&at));
    }

    // The app is there still, and the machine is not. What it had open is lost, and somebody has to say so.
    #[test]
    fn a_machine_that_ends_while_it_is_put_away_is_told_of() {
        let (at, place) = here("ended");
        let (saving, mut to) = place.save().unwrap();
        to.write_all(b"some of it").unwrap();
        drop(to);
        saving.gone("the Mac ended it");
        assert!(!place.waits().unwrap());
        assert_eq!(place.lost().as_deref(), Some("the Mac ended it"));
        // The next one that is put away has nothing to do with it.
        put_away(&at, &place, b"memory");
        assert_eq!(place.lost(), None);
        assert_eq!(count(&at.0.join("system")), 2);
        assert!(place.waits().unwrap());
    }

    // Its page goes first, and the disk may not take that down. Whoever asked the person now would find nothing
    // at the next look, and start from the beginning without a word.
    #[test]
    fn a_state_whose_page_is_gone_is_not_asked_about() {
        use std::os::unix::fs::PermissionsExt;
        let (at, place) = here("half gone");
        put_away(&at, &place, b"memory");
        let (loading, mut from) = place.load(&belongs(&at)).unwrap();
        from.read_to_end(&mut Vec::new()).unwrap();
        let system = at.0.join("system");
        let may = |mode| fs::set_permissions(&system, fs::Permissions::from_mode(mode)).unwrap();
        // A name can be taken out of it, and it cannot be opened.
        may(0o300);
        let used = loading.used();
        may(0o700);
        assert!(matches!(used, Err(No::Never(_))), "{:?}", used.err());
        assert!(!place.waits().unwrap());
        // One whose page stays is as good as before.
        put_away(&at, &place, b"memory");
        let (loading, mut from) = place.load(&belongs(&at)).unwrap();
        from.read_to_end(&mut Vec::new()).unwrap();
        may(0o500);
        let used = loading.used();
        may(0o700);
        assert!(matches!(used, Err(No::Now(_))), "{:?}", used.err());
        assert!(place.waits().unwrap());
    }

    // QEMU has let go of its images when it says that the memory is out. A machine that wrote after that
    // went on, and the memory is not beside the disk that it knows.
    #[test]
    fn a_disk_that_changed_since_the_memory_was_out_has_no_state() {
        let (at, place) = here("late");
        let (mut saving, to) = place.save().unwrap();
        drop(to);
        saving.whole(&belongs(&at), "a window").unwrap();
        std::thread::sleep(std::time::Duration::from_millis(5));
        fs::write(at.0.join("pool"), "POOL").unwrap();
        let why = saving.keep(ended(), Ok(belongs(&at))).unwrap_err();
        assert!(why.contains("disk has changed"), "{why}");
        assert!(!place.waits().unwrap());
        // With a Quit that waits nobody is told now.
        assert_eq!(place.lost(), Some(why));
        place.told();
        assert_eq!(count(&at.0.join("system")), 0);
        // The same where the disk cannot be looked at.
        let (mut saving, to) = place.save().unwrap();
        drop(to);
        saving.whole(&belongs(&at), "").unwrap();
        let why = saving
            .keep(ended(), Err("no such disk".into()))
            .unwrap_err();
        assert_eq!(
            (why.as_str(), place.lost()),
            ("no such disk", Some(why.clone()))
        );
        assert!(!place.waits().unwrap());
    }

    // The Mac's disk refuses to delete what a crash left. No question ends that, and it is no machine.
    #[test]
    fn a_leftover_that_cannot_be_deleted_is_no_machine_and_in_nobodys_way() {
        let (at, place) = here("stuck");
        for left in [PART, STATE] {
            // Nor can a directory by that name.
            fs::create_dir(at.0.join("system").join(left)).unwrap();
        }
        assert!(!place.waits().unwrap());
        assert_eq!(place.throw_away(None).unwrap(), Free(()));
        assert!(place.save().is_err(), "nothing can be put away over it");
        fs::remove_dir(at.0.join("system").join(PART)).unwrap();
        fs::remove_dir(at.0.join("system").join(STATE)).unwrap();
        put_away(&at, &place, b"memory");
        fs::create_dir(at.0.join("system").join(LOST)).unwrap();
        assert!(place.waits().unwrap(), "and beside one that waits");
        assert!(place.load(&belongs(&at)).is_ok());
    }

    // A test's run on a person's home, and the other way about.
    #[test]
    fn a_key_that_is_kept_elsewhere_is_not_one_that_is_gone() {
        let (at, place) = here("elsewhere");
        put_away(&at, &place, b"memory");
        let mut persons = place.clone();
        persons.keys = Keys::Keychain;
        // Its load would ask the keychain if this were not so.
        assert!(!persons.keys.has(&place.names().unwrap()[0]));
        persons.throw_away(None).unwrap();
        assert!(
            persons.old_keys().unwrap().is_empty(),
            "nor does it delete it"
        );
        assert_eq!(place.old_keys().unwrap(), place.names().unwrap());
        // As the keychain's are named.
        let name = "0123456789abcdef".repeat(2);
        place.list(|names| names.push(name.clone())).unwrap();
        assert_eq!(persons.old_keys().unwrap().concat(), name);
        forget(&place);
        assert_eq!(place.names().unwrap().concat(), name, "only its own go");
        let page = belongs(&at).page(&name, "");
        fs::write(at.0.join("system").join(PAGE), page).unwrap();
        assert!(matches!(place.load(&belongs(&at)), Err(No::Now(_))));
        assert!(!is_name("test-") && !is_name(&format!("other-{name}")));
    }

    #[test]
    fn a_run_without_a_place_does_not_run_beside_a_machine_that_waits() {
        let (at, place) = here("beside");
        let system = at.0.join("system");
        assert_eq!(Free::where_none_waits(&system).unwrap(), Free(()));
        put_away(&at, &place, b"memory");
        let why = Free::where_none_waits(&system).unwrap_err().to_string();
        assert!(why.contains("waits there"), "{why}");
        assert!(place.load(&belongs(&at)).is_ok(), "it is as good as before");
        assert!(
            Free::where_none_waits(&at.0.join("pool")).is_err(),
            "nor where nobody can look"
        );
    }

    // A person who says no to the keychain's question, or whose keychain is locked, has the machine still.
    #[test]
    fn what_refuses_now_takes_nothing_away() {
        let (at, place) = here("now");
        put_away(&at, &place, b"memory");
        lock(&at);
        for _ in 0..2 {
            assert!(matches!(place.load(&belongs(&at)), Err(No::Now(_))));
            assert!(place.waits().unwrap());
        }
        unlock(&at);
        // The same of its file.
        let state = at.0.join("system").join(STATE);
        let mode = |m| fs::set_permissions(&state, fs::Permissions::from_mode(m)).unwrap();
        mode(0);
        assert!(matches!(place.load(&belongs(&at)), Err(No::Now(_))));
        mode(0o600);
        let (loading, mut from) = place.load(&belongs(&at)).unwrap();
        let mut got = Vec::new();
        from.read_to_end(&mut got).unwrap();
        assert_eq!(
            (got.as_slice(), loading.used().is_ok()),
            (&b"memory"[..], true)
        );
        // And of a disk that does not read in the middle of it, or takes no change.
        assert!(matches!(
            spoiled(io::Error::other("Input/output error")),
            No::Now(_)
        ));
        put_away(&at, &place, b"memory");
        let system =
            |m| fs::set_permissions(at.0.join("system"), fs::Permissions::from_mode(m)).unwrap();
        let (loading, mut from) = place.load(&belongs(&at)).unwrap();
        from.read_to_end(&mut Vec::new()).unwrap();
        system(0o500);
        assert!(matches!(loading.used(), Err(No::Now(_))));
        system(0o700);
        assert!(place.waits().unwrap());
        // A page or a file that is gone for good is another matter.
        put_away(&at, &place, b"memory");
        fs::remove_file(&state).unwrap();
        assert!(matches!(place.load(&belongs(&at)), Err(No::Never(_))));
    }

    // A state that QEMU reads and refuses is no state. A QEMU that somebody ended while it read has said
    // nothing of the kind, and neither has one that ended after it had all of it.
    #[test]
    fn a_program_that_ends_while_it_reads_takes_nothing_away() {
        let (at, place) = here("ended");
        put_away(&at, &place, &vec![7; 1 << 22]);
        let ended = || No::Now("the program that runs it ended".into());
        let (loading, from) = place.load(&belongs(&at)).unwrap();
        drop(from);
        assert_eq!(loading.failed(None), ended());
        let (loading, mut from) = place.load(&belongs(&at)).unwrap();
        from.read_to_end(&mut Vec::new()).unwrap();
        assert_eq!(loading.failed(None), ended());
        assert!(place.waits().unwrap());
        let (loading, from) = place.load(&belongs(&at)).unwrap();
        drop(from);
        let why = "load of migration failed".to_string();
        assert_eq!(loading.failed(Some(why.clone())), No::Never(why));
    }

    #[test]
    fn a_key_that_cannot_be_deleted_now_is_in_nobodys_way_and_is_deleted_later() {
        let (at, place) = here("locked");
        put_away(&at, &place, b"memory");
        lock(&at);
        place.throw_away(None).unwrap();
        forget(&place);
        assert!(!place.waits().unwrap());
        assert_eq!(count(&at.0.join("system")), 0);
        assert_eq!(place.names().unwrap().len(), 1, "it still says which key");
        unlock(&at);
        // Another one comes and goes before the keychain lets go of the first.
        put_away(&at, &place, b"memory");
        assert_eq!(count(&at.0.join("keys")), 2);
        let (loading, mut from) = place.load(&belongs(&at)).unwrap();
        from.read_to_end(&mut Vec::new()).unwrap();
        lock(&at);
        loading.used().unwrap();
        forget(&place);
        assert_eq!(place.names().unwrap().len(), 2);
        unlock(&at);
        forget(&place);
        assert!(nothing_of(&at));
    }

    // The key that another version of the app kept. A directory that takes no change says the same of a file.
    #[test]
    fn a_key_that_is_never_deleted_is_not_asked_for_again() {
        let (at, place) = here("anothers");
        let refused = answered(ANOTHERS, "a key could not be deleted").unwrap_err();
        assert_eq!(refused.kind(), ErrorKind::PermissionDenied);
        put_away(&at, &place, b"memory");
        let mode =
            |m| fs::set_permissions(at.0.join("keys"), fs::Permissions::from_mode(m)).unwrap();
        mode(0o500);
        assert_eq!(
            place
                .keys
                .forget(&place.names().unwrap()[0])
                .unwrap_err()
                .kind(),
            refused.kind(),
            "premise"
        );
        forget(&place);
        assert_eq!(place.names().unwrap().len(), 1, "a machine waits for it");
        place.throw_away(None).unwrap();
        forget(&place);
        mode(0o700);
        assert_eq!(count(&at.0.join("keys")), 1, "it stays");
        assert!(!at.0.join(NAMES).exists(), "and nobody asks again");
    }

    #[test]
    fn a_key_stays_for_as_long_as_a_machine_of_any_system_waits_for_it() {
        let (at, place) = here("systems");
        fs::create_dir(at.0.join("system.1")).unwrap();
        let other = Place::new(&at.0.join("system.1"), place.keys.clone());
        put_away(&at, &other, b"the other one");
        put_away(&at, &place, b"memory");
        forget(&place);
        assert_eq!(count(&at.0.join("keys")), 2);
        place.throw_away(None).unwrap();
        forget(&place);
        assert_eq!(count(&at.0.join("keys")), 1);
        assert!(other.load(&belongs(&at)).is_ok(), "it is the other one's");
        // A page that cannot be read may name any of them.
        let page = at.0.join("system.1").join(PAGE);
        let mode = |m| fs::set_permissions(&page, fs::Permissions::from_mode(m)).unwrap();
        mode(0);
        assert!(place.old_keys().is_err());
        mode(0o600);
        // A person who begins anew deletes the system's directory, and all that says of it is the list.
        fs::remove_dir_all(at.0.join("system.1")).unwrap();
        forget(&place);
        assert!(nothing_of(&at));
    }

    #[test]
    fn a_page_or_a_list_that_a_crash_left_is_in_nobodys_way() {
        let (at, place) = here("page");
        fs::write(at.0.join("system").join(PART), [0xFF, 0xFE, 0]).unwrap();
        fs::write(at.0.join(NAMES), [0xFF, 0xFE, b'\n', b'x', b'\n']).unwrap();
        put_away(&at, &place, b"memory");
        assert!(place.waits().unwrap());
        assert_eq!(place.names().unwrap().len(), 1);
        fs::write(at.0.join("system").join(PAGE), [0xFF, 0xFE, 0]).unwrap();
        let why = place.load(&belongs(&at)).err();
        assert_eq!(
            why,
            Some(No::Never("this version of Thylacine cannot read it".into()))
        );
    }

    #[test]
    fn the_keychains_errors_have_words() {
        let said = answered(-25293, "a key could not be read").unwrap_err();
        let said = said.to_string();
        assert!(said.starts_with("a key could not be read: "), "{said}");
        assert!(said.ends_with("(-25293)") && said.len() > 45, "{said}");
        assert_eq!(
            answered(NOT_FOUND, "").unwrap_err().kind(),
            ErrorKind::NotFound
        );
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
        match loading.failed(None) {
            No::Never(why) => assert!(why.contains("not as it was written"), "{why}"),
            other => panic!("its bytes never will be: {other:?}"),
        }
        // QEMU may have had enough of it before the bad byte, and says that all is well.
        let (loading, from) = place.load(&belongs(&at)).unwrap();
        drop(from);
        assert!(matches!(loading.used(), Err(No::Never(_))));
        assert!(place.waits().unwrap(), "it is for the app to throw it away");
        let key = fs::read_dir(at.0.join("keys")).unwrap().next().unwrap();
        fs::remove_file(key.unwrap().path()).unwrap();
        assert_eq!(
            place.load(&belongs(&at)).err(),
            Some(No::Never("its key is not in the keychain".into()))
        );
        assert!(place.waits().unwrap() && place.throw_away(None).is_ok());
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
