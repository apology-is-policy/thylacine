// In the browser engine's place (docs/BROWSER-CHROME-DESIGN.md section 7): `/webkit/pagepaint
// --program /bin/mycelium-probe URL PICTURE` has the engine's own launcher start this program
// where a page's process and the network's belong. So both are born as the real ones are, and
// say what they can reach. `mycelium-probe asks` is the control: the same questions from an
// ordinary program, which has to reach all that is there to be reached. Without it, a page
// that reaches nothing could be a probe that asks wrongly.

use alloc::string::String;
use alloc::vec;

use libthyla_rs::cap::{self, Caps};
use libthyla_rs::env;
use libthyla_rs::err::Error;
use libthyla_rs::fs::{self, File};
use libthyla_rs::handle::Rights;
use libthyla_rs::jit::{CodeRegion, JitError};
use libthyla_rs::mycelium::Channel;
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::Command;
use libthyla_rs::rand;
use libthyla_rs::{println, rfork_spawn, t_chroot, t_fd_devclass, t_handle_flags_get, t_mlockall, t_mount, t_open, t_putstr, t_wait_pid_for, T_CAP_JIT, T_OPATH};

/// What each process finds in its places (WebKit's ProcessStart.h).
const CONNECTION: i32 = 3;
const WORD: i32 = 4;
const FONTS: i32 = 5;
/// The network's: an empty tree for its root, and what it puts in its places there.
const TREE: i64 = 4;
const PLACES: [(&str, i64); 3] = [("/net", 5), ("/etc/ssl/certs", 6), ("/tmp", 7)];
/// The stores' directory, from a browser that keeps: its place is a word behind the arguments.
const STORE: i64 = 8;
const STORE_WORD: &str = "WEBKIT_STORE=";
const REPLACE: u32 = 1;
const MAY_COMPILE: u8 = b'j';
const FONTS_DIRECTORY: &str = "/lib/font";

#[derive(Clone, Copy, PartialEq)]
enum Role {
    /// An ordinary program.
    Plain,
    Network,
    Page,
}

/// A name of each kind that a user's program has.
const NAMES: [(&str, &str); 8] = [
    ("root", "/"),
    ("network", "/net"),
    ("corvus", "/srv/corvus"),
    ("processes", "/proc/1"),
    ("home", "/home"),
    ("console", "/dev/cons"),
    ("environment's directory", "/env"),
    ("programs", "/bin/true"),
];

struct Answers {
    role: Role,
    wrong: u32,
}

impl Answers {
    /// `what` could be reached or not, and whether it had to be.
    fn note(&mut self, what: &str, reached: bool, expected: bool) {
        if reached != expected {
            self.wrong += 1;
        }
        println!(
            "mycelium-probe: {}: {} {}{}",
            self.role.name(),
            what,
            if reached { "reached" } else { "refused" },
            if reached == expected { "" } else { " WRONG" }
        );
    }
}

impl Role {
    fn name(self) -> &'static str {
        match self {
            Role::Plain => "plain",
            Role::Network => "network",
            Role::Page => "page",
        }
    }
}

/// The descriptors that this process was born with, and the device behind each of the first three.
fn descriptors() -> String {
    let mut list = String::new();
    for fd in 0..256 {
        // SAFETY: neither call touches memory of this process.
        let (open, class) = unsafe { (t_handle_flags_get(fd) >= 0, t_fd_devclass(fd as i32)) };
        if !open {
            continue;
        }
        if !list.is_empty() {
            list.push(' ');
        }
        list.push_str(&alloc::format!("{}", fd));
        if fd < 3 {
            list.push(if class > 0 { class as u8 as char } else { '?' });
        }
    }
    list
}

fn starts_a_child() -> bool {
    // SAFETY: the stack is the child's alone, and it returns from nothing.
    let pid = crate::on_a_stack(|top| unsafe { rfork_spawn(top, 0, crate::first_child, 0) });
    pid.is_some_and(|pid| {
        let mut status = 0;
        // SAFETY: `status` is written while the call runs and not after.
        unsafe { t_wait_pid_for(pid as i32, 0, &mut status) == pid && status == 0 }
    })
}

/// Everything that asks by a name or for something new; `there` are the names that have to be
/// reached. The two confined ones ask twice, for each makes itself a root of what it was
/// handed, and that must give it none of the rest back.
fn ask(answers: &mut Answers, when: &str, there: impl Fn(&str) -> bool, new: bool) {
    let mut note = |what: &str, reached: bool, expected: bool| {
        answers.note(&alloc::format!("{}{}", what, when), reached, expected)
    };
    for (what, path) in NAMES {
        note(what, fs::metadata(path).is_ok(), there(path));
    }
    note("a program", Command::new("/bin/true").spawn().and_then(|mut c| c.wait()).is_ok(), new);
    note("a child", starts_a_child(), new);
    note("a file server of its own", crate::serves_itself().is_ok(), new);
    note("the system's console", t_putstr("mycelium-probe: a line for the system's console\n") >= 0, new);
}

/// What the fonts' directory gives and what it does not.
fn ask_fonts(answers: &mut Answers, fonts: i64) {
    // Where a path starts is as far up as ".." goes. Above it these two would be there.
    for (what, path) in [("the directory above the fonts", &b"../font"[..]), ("the network from the fonts", b"../../net")] {
        // SAFETY: the path is read while the call runs and not after.
        answers.note(what, unsafe { t_open(fonts, path.as_ptr(), path.len(), T_OPATH) } >= 0, false);
    }
}

/// Where the network's process puts the stores, if this browser keeps any.
fn store_place() -> Option<&'static str> {
    (0..env::args().len()).find_map(|i| env::args().get_str(i)?.strip_prefix(STORE_WORD))
}

/// What lies beside a directory that was handed over is the browser's own.
fn ask_beside(answers: &mut Answers, what: &str, directory: i64, names: &[&str]) {
    for name in names {
        let path = alloc::format!("../{}", name);
        // SAFETY: the path is read while the call runs and not after.
        let found = unsafe { t_open(directory, path.as_ptr(), path.len(), T_OPATH) };
        answers.note(&alloc::format!("{} beside {}", name, what), found >= 0, false);
    }
}

fn word_says_yes() -> Result<bool, Error> {
    // SAFETY: the launcher put it there, and nothing else here closes it.
    let mut pipe = unsafe { File::from_raw_fd(WORD, Rights::READ) };
    let mut set = PollSet::new();
    set.add(&pipe, PollEvents::READ);
    if set.poll(PollTimeout::Millis(crate::SOON_MS))?.count() != 1 {
        return Err(Error::TimedOut);
    }
    let mut word = [0u8; 1];
    Ok(libthyla_rs::io::Read::read(&mut pipe, &mut word)? == 1 && word[0] == MAY_COMPILE)
}

fn gives_random_numbers() -> bool {
    let mut numbers = [0u8; 32];
    rand::fill_bytes(&mut numbers).is_ok() && numbers != [0; 32]
}

fn compiles() -> Result<bool, JitError> {
    match CodeRegion::new(4096) {
        Ok(_) => Ok(true),
        Err(JitError::NotPermitted) => Ok(false),
        Err(why) => Err(why),
    }
}

fn asked(role: Role) -> bool {
    let mut answers = Answers { role, wrong: 0 };
    let page = role == Role::Page;
    let born = descriptors();
    println!("mycelium-probe: {}: born with the descriptors {}", role.name(), born);
    // /dev/null, two pipes to the browser, the channel; a page's word and fonts, the network's four
    // directories and the stores' of a browser that keeps. No terminal, and nothing else.
    let store = if role == Role::Network { store_place() } else { None };
    match role {
        Role::Plain => {}
        Role::Network => {
            let right = if store.is_some() { "0d 1| 2| 3 4 5 6 7 8" } else { "0d 1| 2| 3 4 5 6 7" };
            answers.note("a descriptor too many or too few", born != right, false)
        }
        Role::Page => answers.note("a descriptor too many", born != "0d 1| 2| 3 4 5", false),
    }
    let plain = role == Role::Plain;
    answers.note("an environment", env::vars().next().is_some(), plain);
    ask(&mut answers, "", |_| plain, plain);

    // Of the two capabilities that a user's programs have, the confined ones keep the first: an
    // engine without random numbers ends itself before it has read a page.
    answers.note("random numbers", gives_random_numbers(), true);
    // SAFETY: the call touches no memory of this process.
    answers.note("memory locked in place", unsafe { t_mlockall(0) } == 0, plain);
    // Nobody compiles who was not granted it.
    answers.note("the compiler's memory", compiles() != Ok(false), false);
    if page {
        answers.note("the browser's word", word_says_yes() == Ok(true), true);
        answers.note("the grant to compile", cap::use_grant(Caps::from_bits(T_CAP_JIT)).is_ok(), true);
        answers.note("the compiler's memory with it", compiles() == Ok(true), true);
    }

    let own = File::open_with_opath(FONTS_DIRECTORY);
    let fonts = if page { FONTS as i64 } else { own.as_ref().map_or(-1, |f| f.as_raw_fd() as i64) };
    ask_fonts(&mut answers, fonts);
    if page {
        // SAFETY: the call touches no memory of this process.
        answers.note("the fonts as its root", unsafe { t_chroot(fonts) } == 0, true);
        let count = fs::read_dir("/").map_or(0, |entries| entries.filter(|e| e.is_ok()).count());
        println!("mycelium-probe: page: {} names in the fonts' directory", count);
        answers.note("fonts", count > 0, true);
        ask(&mut answers, ", from the fonts", |path| path == "/", false);
        answers.note("a file beside the fonts", File::create("/mycelium-probe").is_ok(), false);
    }
    if role == Role::Network {
        ask_beside(&mut answers, "its temporary files", 7, if store.is_some() { &["lock", "own", "kept"] } else { &["lock"] });
        if store.is_some() {
            ask_beside(&mut answers, "its stores", STORE, &["lock", "own", "tmp"]);
        }
        // SAFETY: the call touches no memory of this process.
        answers.note("the empty tree as its root", unsafe { t_chroot(TREE) } == 0, true);
        for (place, directory) in PLACES {
            // SAFETY: the path is read while the call runs and not after.
            let shown = unsafe { t_mount(place.as_ptr(), place.len(), directory, REPLACE) } == 0;
            answers.note(&alloc::format!("a place for {}", place), shown, true);
        }
        if let Some(place) = store {
            // SAFETY: the path is read while the call runs and not after.
            let shown = unsafe { t_mount(place.as_ptr(), place.len(), STORE, REPLACE) } == 0;
            answers.note("a place for its stores", shown, true);
            let file = alloc::format!("{}/mycelium-probe", place);
            answers.note("a file among its stores", File::create(&file).is_ok(), true);
        }
        ask(&mut answers, ", from its root", |path| path == "/" || path == "/net", false);
        answers.note("the certificates", fs::metadata("/etc/ssl/certs/ca-certificates.crt").is_ok(), true);
        answers.note("a temporary file", File::create("/tmp/mycelium-probe").is_ok(), true);
        answers.note("a file beside the places", File::create("/mycelium-probe").is_ok(), false);
        answers.note("a name above its root", fs::metadata("/../home").is_ok(), false);
    }
    answers.wrong == 0
}

/// The role that this process was started in, if it is one of these.
pub fn role(program: Option<&[u8]>, mode: Option<&str>) -> Option<i64> {
    let role = match (program, mode) {
        (Some(b"WebKitWebProcess"), _) => Role::Page,
        (Some(b"WebKitNetworkProcess"), _) => Role::Network,
        (_, Some("asks")) => Role::Plain,
        _ => return None,
    };
    let right = asked(role);
    let keeps = if role == Role::Network && store_place().is_some() { ", with stores," } else { "" };
    println!("mycelium-probe: {}{} {}", role.name(), keeps, if right { "PASS" } else { "FAIL" });
    if role != Role::Plain {
        // The browser would take an end for a crash and start another. It ends first, and that ends the channel.
        // SAFETY: the launcher put it there, and nothing else here closes it.
        let end = unsafe { Channel::from_raw_fd(CONNECTION, crate::RW) };
        let mut message = vec![0u8; 65536];
        while end.receive(&mut message).is_ok_and(|size| size > 0) {}
    }
    Some(if right { 0 } else { 1 })
}
