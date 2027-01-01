// In the browser engine's place (docs/BROWSER-CHROME-DESIGN.md section 7): `/webkit/pagepaint
// --program /bin/mycelium-probe URL PICTURE` has the engine's own launcher start this program
// where a page's process and the network's belong. So both are born as the real ones are, and
// say what they can reach. `mycelium-probe asks` is the control: the same questions from an
// ordinary program, which has to reach all that is there to be reached. Without it, a page
// that reaches nothing could be a probe that asks wrongly.

use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

use libthyla_rs::cap::{self, Caps};
use libthyla_rs::env;
use libthyla_rs::err::Error;
use libthyla_rs::fs::{self, File};
use libthyla_rs::handle::Rights;
use libthyla_rs::io::Read;
use libthyla_rs::jit::{CodeRegion, JitError};
use libthyla_rs::mycelium::Channel;
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::Command;
use libthyla_rs::rand;
use libthyla_rs::{println, rfork_spawn, t_fd_devclass, t_handle_flags_get, t_mlockall, t_putstr, t_unmount, t_wait_pid_for, T_CAP_JIT};

/// What each process finds in its places (WebKit's ProcessStart.h), beside /dev/null and two pipes
/// to the browser. No terminal, and no directory: the root each is born in is all it has.
const CONNECTION: i32 = 3;
const WORD: i32 = 4;
const NETWORKS: &str = "0d 1| 2| 3";
const PAGES: &str = "0d 1| 2| 3 4";
/// What the browser mounted in the tree that the network's process is born in. The stores' place is
/// there without a mount if it keeps nothing.
const PLACES: [&str; 4] = ["/net", "/etc/ssl/certs", "/tmp", STORES];
const STORES: &str = "/webkit/store";
/// From a browser that keeps: the stores' place, as a word behind the arguments.
const STORE_WORD: &str = "WEBKIT_STORE=";
const MAY_COMPILE: u8 = b'j';
const FONTS_DIRECTORY: &str = "/lib/font/";
/// A font that every image has.
const FACE: &str = "DejaVuSans.ttf";
const CERTIFICATES: &str = "/etc/ssl/certs/ca-certificates.crt";

#[derive(Clone, Copy, PartialEq)]
enum Role {
    /// An ordinary program.
    Plain,
    Network,
    Page,
}

/// A name of each kind that a user's program has.
const NAMES: [(&str, &str); 9] = [
    ("root", "/"),
    ("a name above the root", "/../home"),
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
/// reached.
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

/// FNV-1a.
fn summed(sum: u32, bytes: &[u8]) -> u32 {
    bytes.iter().fold(sum, |sum, byte| (sum ^ u32::from(*byte)).wrapping_mul(0x0100_0193))
}

/// A file's length and a sum over its bytes, if it can be read to its end and has any.
fn read_whole(path: &str) -> Option<(usize, u32)> {
    let mut file = File::open(path).ok()?;
    let mut part = [0u8; 4096];
    let (mut length, mut sum) = (0, 0x811c_9dc5_u32);
    loop {
        let size = file.read(&mut part).ok()?;
        if size == 0 {
            return (length > 0).then_some((length, sum));
        }
        length += size;
        sum = summed(sum, &part[..size]);
    }
}

impl Answers {
    /// Both directories can be several joined into one, with an empty one in front. So a name in
    /// them is no witness, and nor is it that they can be listed: every file is read, and
    /// ls-webkit.exp compares what a confined process read with what an ordinary one did. The sum
    /// takes a file's name and content, in any order of the files.
    fn read_fonts(&mut self, directory: &str) {
        let (mut files, mut sum) = (0, 0u32);
        for name in fs::read_dir(directory).into_iter().flatten().filter_map(Result::ok) {
            let name = name.file_name();
            if let Some((_, content)) = read_whole(&alloc::format!("{}{}", directory, name)) {
                files += 1;
                sum = sum.wrapping_add(summed(content, name.as_bytes()));
            }
        }
        println!("mycelium-probe: {}: read {} files with the sum {:08x} of the fonts' directory", self.role.name(), files, sum);
        self.read_file(FACE, &alloc::format!("{}{}", directory, FACE));
    }

    fn read_file(&mut self, name: &str, path: &str) {
        let read = read_whole(path);
        if let Some((length, sum)) = read {
            println!("mycelium-probe: {}: read {} bytes with the sum {:08x} of {}", self.role.name(), length, sum, name);
        }
        self.note(name, read.is_some(), true);
    }
}

/// Where the network's process puts the stores, if this browser keeps any.
fn store_place() -> Option<&'static str> {
    (0..env::args().len()).find_map(|i| env::args().get_str(i)?.strip_prefix(STORE_WORD))
}

/// What a directory lists. The file server lists the directory itself and the one above it too, in
/// an empty one as well.
fn names_in(directory: &str) -> Result<Vec<String>, Error> {
    let names = fs::read_dir(directory)?.map(|entry| entry.map(|entry| String::from(entry.file_name())));
    names.filter(|name| !matches!(name.as_deref(), Ok("." | ".."))).collect()
}

/// Whether anything lies in a directory; one that cannot be listed may hold something. It says what
/// it saw where nothing was to be.
fn holds_anything(directory: &str, expected: bool) -> bool {
    let names = names_in(directory);
    let holds = names.as_ref().map_or(true, |names| !names.is_empty());
    if holds && !expected {
        println!("mycelium-probe: in {}: {:?}", directory, names);
    }
    holds
}

/// What the network's process has of the browser's directories, and what lies beside them there:
/// the lock of each, and stores of the browser's own.
fn ask_places(answers: &mut Answers, keeps: bool) {
    for place in PLACES {
        for name in ["lock", "own", "kept"] {
            let what = alloc::format!("{} beside {}", name, place);
            answers.note(&what, fs::metadata(alloc::format!("{}/../{}", place, name)).is_ok(), false);
        }
        let mine = place == "/tmp" || (keeps && place == STORES);
        // Its file stays in the stores: ls-webkit.exp looks for it there.
        let file = File::create(alloc::format!("{}/mycelium-probe", place)).is_ok();
        answers.note(&alloc::format!("a file in {}", place), file, mine);
    }
    answers.note("anything in the stores' place", holds_anything(STORES, keeps), keeps);
    answers.note("a file beside the places", File::create("/mycelium-probe").is_ok(), false);
}

/// A process may take off what is mounted in its namespace. The browser covered nothing but empty
/// directories, so there has to be nothing under it.
fn ask_under_places(answers: &mut Answers, keeps: bool) {
    for place in PLACES {
        let mut taken = 0;
        // SAFETY: the path is read while the call runs and not after.
        while taken < 16 && unsafe { t_unmount(place.as_ptr(), place.len()) } == 0 {
            taken += 1;
        }
        answers.note(&alloc::format!("a mount to take off {}", place), taken > 0, keeps || place != STORES);
        answers.note(&alloc::format!("anything under {}", place), holds_anything(place, false), false);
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
    Ok(pipe.read(&mut word)? == 1 && word[0] == MAY_COMPILE)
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
    match role {
        Role::Plain => {}
        Role::Network => answers.note("a descriptor too many or too few", born != NETWORKS, false),
        Role::Page => answers.note("a descriptor too many or too few", born != PAGES, false),
    }
    let plain = role == Role::Plain;
    let network = role == Role::Network;
    answers.note("an environment", env::vars().next().is_some(), plain);
    ask(&mut answers, "", |path| plain || path == "/" || (network && path == "/net"), plain);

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

    if plain {
        answers.read_fonts(FONTS_DIRECTORY);
        answers.read_file("the certificates", CERTIFICATES);
    }
    if page {
        answers.read_fonts("/");
        answers.note("a file beside the fonts", File::create("/mycelium-probe").is_ok(), false);
    }
    if network {
        let keeps = store_place();
        answers.note("another place for the stores", keeps.is_some_and(|place| place != STORES), false);
        answers.read_file("the certificates", CERTIFICATES);
        ask_places(&mut answers, keeps.is_some());
        ask_under_places(&mut answers, keeps.is_some());
        ask(&mut answers, ", with its mounts off", |path| path == "/" || path == "/net", false);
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
