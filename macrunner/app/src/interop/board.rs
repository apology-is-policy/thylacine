// The one thread that uses the pasteboard.
//
// NSPasteboard is one object for the whole process and has no lock: two threads in it at once end the
// app. So every session's reads and writes of `snarf` come here, and are done one after the other. A
// text may be long in coming, since macOS may ask the person before it gives one, and a Mac program may
// not bring what it promised. Nobody but this thread waits for that.
//
// AppKit itself uses the same object on the main thread for a Paste in a text field or a menu. The app
// has neither; one that gets them must have them ask here.
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::thread;

use ninep::{E_FBIG, E_IO};

use super::snarf::Pasteboard;

/// What a question brings: one text for all who asked it, or an errno.
pub type Said = Result<Arc<Vec<u8>>, u32>;

struct Asker {
    who: u64,
    hear: Box<dyn FnOnce(Said) + Send>,
}

struct Set {
    number: u64,
    text: String,
    done: Box<dyn FnOnce(bool) + Send>,
}

#[derive(Default)]
struct Todo {
    begun: bool,
    closed: bool,
    /// The pasteboard has been asked for its text and has not answered.
    asking: bool,
    /// Those who asked after that, or while a text was being set: the next question is for all of them.
    askers: Vec<Asker>,
    sets: Vec<Set>,
    /// The number of the last set that came, and of the last that was done.
    came: u64,
    done: u64,
}

type Shared = (Mutex<Todo>, Condvar);

pub struct Board {
    pasteboard: Arc<dyn Pasteboard>,
    /// The longest text that a question brings.
    max: usize,
    todo: Arc<Shared>,
}

fn todo_of(shared: &Shared) -> MutexGuard<'_, Todo> {
    shared.0.lock().unwrap_or_else(|e| e.into_inner())
}

impl Drop for Board {
    fn drop(&mut self) {
        todo_of(&self.todo).closed = true;
        self.todo.1.notify_all();
    }
}

impl Board {
    pub fn new(pasteboard: Arc<dyn Pasteboard>, max: usize) -> Board {
        Board {
            pasteboard,
            max,
            todo: Arc::default(),
        }
    }

    /// What is to do, with the thread there that does it; None when there can be none.
    fn begun(&self) -> Option<MutexGuard<'_, Todo>> {
        let mut t = todo_of(&self.todo);
        if !t.begun {
            let (pasteboard, max, todo) = (self.pasteboard.clone(), self.max, self.todo.clone());
            thread::Builder::new()
                .name("mac line snarf".into())
                .spawn(move || serve(pasteboard, max, &todo))
                .ok()?;
            t.begun = true;
        }
        Some(t)
    }

    /// `who` asks for the text, and `hear` gets it on the pasteboard's thread, so it must not wait. The
    /// text is one that the pasteboard had after this call. False when there is nobody to ask.
    pub fn ask(&self, who: u64, hear: impl FnOnce(Said) + Send + 'static) -> bool {
        let Some(mut t) = self.begun() else {
            return false;
        };
        let hear = Box::new(hear);
        t.askers.push(Asker { who, hear });
        self.todo.1.notify_all();
        true
    }

    /// `who` is gone: no question is put for it any more.
    pub fn forget(&self, who: u64) {
        todo_of(&self.todo).askers.retain(|a| a.who != who);
    }

    /// Sets the text, and `done` hears on the pasteboard's thread whether it was taken. True when that
    /// has happened; false when a question stands and the text waits for its answer. Of several that
    /// wait, the last is set and the others never are. Every question after this one sees the text.
    pub fn set(&self, text: String, done: impl FnOnce(bool) + Send + 'static) -> bool {
        let Some(mut t) = self.begun() else {
            done(false);
            return true;
        };
        if t.asking {
            t.sets.clear();
        }
        t.came += 1;
        let (number, done) = (t.came, Box::new(done));
        t.sets.push(Set { number, text, done });
        self.todo.1.notify_all();
        while t.done < number && !t.asking {
            t = self.todo.1.wait(t).unwrap_or_else(|e| e.into_inner());
        }
        t.done >= number
    }

    #[cfg(test)]
    pub fn askers(&self) -> usize {
        todo_of(&self.todo).askers.len()
    }
}

fn serve(pasteboard: Arc<dyn Pasteboard>, max: usize, shared: &Shared) {
    let mut t = todo_of(shared);
    loop {
        if !t.sets.is_empty() {
            let Set { number, text, done } = t.sets.remove(0);
            drop(t);
            done(catch_unwind(AssertUnwindSafe(|| pasteboard.set_text(&text))).unwrap_or(false));
            t = todo_of(shared);
            t.done = number;
            shared.1.notify_all();
        } else if t.closed {
            return;
        } else if t.askers.is_empty() {
            t = shared.1.wait(t).unwrap_or_else(|e| e.into_inner());
        } else {
            let askers = std::mem::take(&mut t.askers);
            t.asking = true;
            drop(t);
            let text = catch_unwind(AssertUnwindSafe(|| pasteboard.text())).unwrap_or(Err(E_IO));
            // From here on a set comes after this text, and waits for no more than the askers' ears.
            t = todo_of(shared);
            t.asking = false;
            drop(t);
            let said = match text {
                Ok(text) if text.len() > max => Err(E_FBIG),
                other => other.map(Arc::new),
            };
            for a in askers {
                (a.hear)(said.clone());
            }
            drop(said);
            t = todo_of(shared);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::super::snarf::MemoryPasteboard;
    use super::*;

    #[test]
    fn the_thread_ends_with_its_board_and_what_was_set_is_set() {
        let pb = Arc::new(MemoryPasteboard::new("old"));
        let board = Board::new(pb.clone(), 9);
        assert!(board.set("new".into(), |taken| assert!(taken)));
        assert_eq!(pb.text().unwrap(), b"new");
        assert_eq!(Arc::strong_count(&pb), 3, "the test, the board and its thread");
        drop(board);
        let begun = std::time::Instant::now();
        while Arc::strong_count(&pb) > 1 {
            assert!(begun.elapsed().as_secs() < 10, "the thread stays");
            thread::yield_now();
        }
    }
}
