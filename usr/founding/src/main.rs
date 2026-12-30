// /bin/founding -- gives a copied system its owner (docs/FIRST-START.md section 4).
//
//   founding [--consctl-fd N]
//
// joey runs it on the console, before the first login is offered, for as long as corvus's mark
// says that the system has no owner. 0: it has one now.

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use corvus::founding::VERB_FOUND;
use founding::page::{self, Size};
use founding::{read_line, run, Line, Machine, Secret, Terminal, FOUNDING_ASKS};
use libthyla_rs::fs::{File, OpenOptions};
use libthyla_rs::io::{Read, Write};
use libthyla_rs::time::{sleep, Duration};
use libthyla_rs::{env, io, t_putstr, t_set_dumpable, t_set_traceable, t_write, T_ORDWR};

const PROTOCOL: u8 = 1;
const CORVUS: &str = "/srv/corvus";
const RANDOM: &str = "/dev/random";

// The line discipline's words, as login's.
const SHOWN: &[u8] = b"+icanon +echo +isig +icrnl +onlcr";
const HIDDEN: &[u8] = b"+icanon -echo +isig +icrnl +onlcr";
const PLAIN: &[u8] = b"-icanon -echo +isig -icrnl +onlcr";

struct Console {
    /// The five seconds that a screen may take to come are over.
    waited: bool,
    consctl: Option<i64>,
    corvus: Option<File>,
}

impl Console {
    fn mode(&self, words: &[u8]) {
        if let Some(fd) = self.consctl {
            // SAFETY: SVC wrapper; `words` outlives the call. Without the line discipline the
            // console is read byte by byte, unseen, and that will do.
            let _ = unsafe { t_write(fd, words.as_ptr(), words.len()) };
        }
    }

    fn exchange(&mut self, request: &[u8], reply: &mut Secret) -> Option<u8> {
        if self.corvus.is_none() {
            self.corvus = connect();
        }
        let corvus = self.corvus.as_mut()?;
        let len = u16::try_from(request.len()).ok()?.to_le_bytes();
        corvus
            .write_all(&[VERB_FOUND, PROTOCOL, len[0], len[1]])
            .ok()?;
        corvus.write_all(request).ok()?;
        let mut head = [0u8; 3];
        corvus.read_exact(&mut head).ok()?;
        let body = reply.zeros(u16::from_le_bytes([head[1], head[2]]) as usize)?;
        corvus.read_exact(body).ok()?;
        Some(head[0])
    }
}

/// corvus is up before a login is offered; only its queue of callers may be full.
fn connect() -> Option<File> {
    for _ in 0..50 {
        let root = OpenOptions::new().read(true).open(CORVUS);
        if let Ok(ctl) = root.and_then(|root| root.open_at("ctl", T_ORDWR)) {
            return Some(ctl);
        }
        let _ = sleep(Duration::from_millis(100));
    }
    None
}

impl Terminal for Console {
    fn say(&mut self, text: &[u8]) {
        let _ = io::stdout().write_all(text);
    }

    fn screen(&mut self) -> Option<Size> {
        let read = |path: &str, into: &mut [u8]| File::open(path).and_then(|mut f| f.read(into)).unwrap_or(0);
        page::screen(&mut self.waited, read, |rest| {
            let _ = sleep(rest);
        })
    }

    fn ask(&mut self, prompt: &[u8], shown: bool, into: &mut Secret) -> Line {
        self.mode(if shown { SHOWN } else { HIDDEN });
        self.say(prompt);
        let next = || {
            let mut byte = [0u8; 1];
            matches!(io::stdin().read(&mut byte), Ok(1)).then_some(byte[0])
        };
        read_line(next, into)
    }

    fn random(&mut self, into: &mut [u8]) -> bool {
        File::open(RANDOM)
            .and_then(|mut f| f.read_exact(into))
            .is_ok()
    }
}

impl Machine for Console {
    fn found(&mut self, request: &[u8], reply: &mut Secret) -> Option<u8> {
        let status = self.exchange(request, reply);
        if status.is_none() {
            // What a broken exchange left on the connection is nobody's answer.
            self.corvus = None;
        }
        status
    }
}

/// The descriptor joey says the console's control file is at. It lies past the standard three.
fn consctl() -> Option<i64> {
    let mut args = env::args().operands();
    args.find(|a| *a == b"--consctl-fd")?;
    let fd = core::str::from_utf8(args.next()?)
        .ok()?
        .parse::<u16>()
        .ok()?;
    (fd >= 3).then_some(fd as i64)
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // SAFETY: SVC wrappers without pointers. Nothing may dump or trace what is typed here.
    unsafe {
        let _ = t_set_dumpable(0);
        let _ = t_set_traceable(0);
    }
    let mut console = Console {
        waited: false,
        consctl: consctl(),
        corvus: None,
    };
    // Nobody has set the console's mode yet, and without it a line does not begin at the left edge
    // of the screen. The serial line does not show that.
    console.mode(SHOWN);
    // Whoever reads that line may type at once: the wait for a screen is over by then.
    let _ = console.screen();
    t_putstr(FOUNDING_ASKS);
    let founded = run(&mut console);
    console.mode(PLAIN);
    if founded {
        0
    } else {
        1
    }
}
