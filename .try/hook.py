"""hook.py MAIN.RS: THROWAWAY. The card's server loses the race at the close for certain: behind its first answer with data it waits, before the first Rclunk, until the client has hung up, and then writes as it always does. The same text for the old server and the mended one."""
import sys
OLD = """    fn write(&mut self, buf: &[u8]) -> Result<usize, ()> {
        // SAFETY: the pointer and the length are the buffer's.
        usize::try_from(unsafe { t_write(self.0, buf.as_ptr(), buf.len()) }).map_err(|_| ())
    }
"""
NEW = """    fn write(&mut self, buf: &[u8]) -> Result<usize, ()> {
        use core::sync::atomic::{AtomicU8, Ordering::Relaxed};
        static STEP: AtomicU8 = AtomicU8::new(0);
        let farewell = STEP.load(Relaxed) == 1 && buf.len() == 7 && buf[4] == 121;
        let mut line = libthyla_rs::TPollFd { fd: self.0 as i32, events: 0, revents: 0 };
        let polled = if farewell { unsafe { libthyla_rs::t_poll(&mut line, 1, 20_000) } } else { 0 };
        // SAFETY: the pointer and the length are the buffer's.
        let wrote = unsafe { t_write(self.0, buf.as_ptr(), buf.len()) };
        if farewell {
            STEP.store(2, Relaxed);
            let how = if polled != 1 { "NO HANGUP" } else if wrote >= 0 { "THE ANSWER WENT OUT" } else { "LOST" };
            say(format_args!("RACE FIXTURE: {how}: poll {polled}, revents {:#x}, write {wrote}", line.revents));
        } else if STEP.load(Relaxed) == 0 && wrote > 11 && buf[4] == 117 {
            STEP.store(1, Relaxed);
        }
        usize::try_from(wrote).map_err(|_| ())
    }
"""
p = sys.argv[1]; s = open(p).read()
assert s.count(OLD) == 1, f"{p}: the write stands there {s.count(OLD)} times"
open(p, "w").write(s.replace(OLD, NEW))
