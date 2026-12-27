// The one thread that waits for the pasteboard's text.
//
// A text may be long in coming, since macOS may ask the person before it gives one, and a Mac program
// may not bring what it promised. No session waits for that, and what several ask for is asked once.
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::{mem, thread};

use ninep::{E_FBIG, E_IO};

use super::snarf::Pasteboard;

/// What a question brings: one text for all who asked it, or an errno.
pub type Said = Result<Arc<Vec<u8>>, u32>;

/// `who` asked, as its question `ask`.
struct Asker {
    who: u64,
    ask: u64,
    hear: Box<dyn FnOnce(Said) + Send>,
}

#[derive(Default)]
struct Todo {
    begun: bool,
    closed: bool,
    /// How many times the pasteboard has been asked.
    asked: u64,
    /// Those who asked since then: the next time is for all of them.
    askers: Vec<Asker>,
    /// Those whom it is asked for now.
    standing: Vec<Asker>,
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

    /// `who` asks for the text as its question `ask`, and `hear` gets it on the thread that waits, so it
    /// must not wait itself. It may ask again. The text is one that the pasteboard had after this call.
    /// False when there is nobody to ask.
    pub fn ask(&self, who: u64, ask: u64, hear: impl FnOnce(Said) + Send + 'static) -> bool {
        let mut t = todo_of(&self.todo);
        if !t.begun {
            let (pasteboard, max, todo) = (self.pasteboard.clone(), self.max, self.todo.clone());
            let thread = thread::Builder::new()
                .name("mac line snarf".into())
                .spawn(move || serve(pasteboard, max, &todo));
            if thread.is_err() {
                return false;
            }
            t.begun = true;
        }
        let hear = Box::new(hear);
        t.askers.push(Asker { who, ask, hear });
        self.todo.1.notify_all();
        true
    }

    /// Nobody waits for the question `ask` of `who` any more. True when it was not answered yet, and it
    /// never will be.
    pub fn forget(&self, who: u64, ask: u64) -> bool {
        let mut t = todo_of(&self.todo);
        let is = |a: &Asker| a.who == who && a.ask == ask;
        if let Some(i) = t.askers.iter().position(is) {
            t.askers.remove(i);
            return true;
        }
        let Some(i) = t.standing.iter().position(is) else {
            return false;
        };
        t.standing.remove(i);
        if t.standing.is_empty() {
            self.pasteboard.give_up(t.asked);
        }
        true
    }

    #[cfg(test)]
    pub fn askers(&self) -> usize {
        todo_of(&self.todo).askers.len()
    }
}

fn serve(pasteboard: Arc<dyn Pasteboard>, max: usize, shared: &Shared) {
    let mut t = todo_of(shared);
    while !t.closed {
        if t.askers.is_empty() {
            t = shared.1.wait(t).unwrap_or_else(|e| e.into_inner());
            continue;
        }
        t.standing = mem::take(&mut t.askers);
        t.asked += 1;
        let asked = t.asked;
        drop(t);
        let text = catch_unwind(AssertUnwindSafe(|| pasteboard.text(max, asked)));
        let said = match text.unwrap_or(Err(E_IO)) {
            Ok(text) if text.len() > max => Err(E_FBIG),
            other => other.map(Arc::new),
        };
        let heard = mem::take(&mut todo_of(shared).standing);
        for a in heard {
            (a.hear)(said.clone());
        }
        drop(said);
        t = todo_of(shared);
    }
}

#[cfg(test)]
mod tests {
    use super::super::snarf::MemoryPasteboard;
    use super::*;
    use std::sync::mpsc::{channel, Receiver, Sender};
    use std::time::{Duration, Instant};

    #[test]
    fn the_thread_ends_with_its_board() {
        let pb = Arc::new(MemoryPasteboard::new("text"));
        let board = Board::new(pb.clone(), 9);
        let told = ask(&board, 1, 1);
        assert_eq!(told.recv().unwrap().unwrap()[..], b"text"[..]);
        let have = Arc::strong_count(&pb);
        assert_eq!(have, 3, "the test, the board and its thread");
        drop(board);
        until("the thread ends", || Arc::strong_count(&pb) == 1);
    }

    fn until(what: &str, is: impl Fn() -> bool) {
        let begun = Instant::now();
        while !is() {
            assert!(begun.elapsed().as_secs() < 10, "{what}");
            thread::yield_now();
        }
    }

    fn ask(board: &Board, who: u64, ask: u64) -> Receiver<Said> {
        let (tell, told) = channel();
        assert!(board.ask(who, ask, move |said| tell.send(said).unwrap()));
        told
    }

    /// A pasteboard that says what it is told to, or nothing when it is given up.
    struct Told {
        put: Mutex<Vec<u64>>,
        given_up: Mutex<Vec<u64>>,
        say: Mutex<Sender<&'static str>>,
        says: Mutex<Receiver<&'static str>>,
    }

    impl Pasteboard for Told {
        fn text(&self, max: usize, question: u64) -> Result<Vec<u8>, u32> {
            assert_eq!(max, 9);
            self.put.lock().unwrap().push(question);
            let says = self.says.lock().unwrap();
            match says.recv_timeout(Duration::from_secs(20)) {
                Ok("") | Err(_) => Err(E_IO),
                Ok(text) => Ok(text.into()),
            }
        }
        fn give_up(&self, question: u64) {
            self.given_up.lock().unwrap().push(question);
            self.say("");
        }
        fn set_text(&self, _: &[u8]) -> bool {
            true
        }
    }

    impl Told {
        fn say(&self, text: &'static str) {
            self.say.lock().unwrap().send(text).unwrap();
        }
        fn stands(&self, question: u64) {
            until("the question is put", || {
                self.put.lock().unwrap().last() == Some(&question)
            });
        }
    }

    fn told() -> (Arc<Told>, Board) {
        let (say, says) = channel();
        let pb = Arc::new(Told {
            put: Mutex::default(),
            given_up: Mutex::default(),
            say: Mutex::new(say),
            says: Mutex::new(says),
        });
        (pb.clone(), Board::new(pb, 9))
    }

    const NOBODY: Result<Said, std::sync::mpsc::RecvTimeoutError> =
        Err(std::sync::mpsc::RecvTimeoutError::Disconnected);

    fn heard(from: &Receiver<Said>) -> Result<Said, std::sync::mpsc::RecvTimeoutError> {
        from.recv_timeout(Duration::from_secs(10))
    }

    fn text(t: &str) -> Result<Said, std::sync::mpsc::RecvTimeoutError> {
        Ok(Ok(Arc::new(t.into())))
    }

    #[test]
    fn who_asks_while_a_question_stands_is_in_the_next_and_that_is_one() {
        let (pb, board) = told();
        let first = ask(&board, 1, 1);
        pb.stands(1);
        let later = [ask(&board, 1, 2), ask(&board, 2, 1), ask(&board, 3, 1)];
        pb.say("one");
        pb.say("two");
        assert_eq!(heard(&first), text("one"));
        for l in later {
            assert_eq!(heard(&l), text("two"));
        }
        assert_eq!(*pb.put.lock().unwrap(), [1, 2]);
        let long = ask(&board, 1, 3);
        pb.say("ten bytes!");
        assert_eq!(heard(&long), Ok(Err(E_FBIG)));
        assert!(pb.given_up.lock().unwrap().is_empty());
    }

    #[test]
    fn who_hears_a_text_may_ask_for_the_next() {
        let (pb, board) = told();
        let (board, (tell, asked)) = (Arc::new(board), channel());
        let same = board.clone();
        assert!(board.ask(1, 1, move |_| tell.send(ask(&same, 1, 2)).unwrap()));
        pb.say("one");
        pb.say("two");
        let next = asked.recv_timeout(Duration::from_secs(10));
        assert_eq!(heard(&next.expect("it can ask")), text("two"));
    }

    #[test]
    fn a_question_that_all_forget_is_given_up_and_the_next_is_put() {
        let (pb, board) = told();
        let first = [ask(&board, 1, 1)];
        pb.stands(1);
        let (a, b, c) = (ask(&board, 1, 2), ask(&board, 2, 2), ask(&board, 2, 3));
        assert!(!board.forget(1, 3) && !board.forget(3, 1), "nobody's");
        assert!(board.forget(1, 2), "it was not put yet");
        assert!(!board.forget(1, 2), "and is forgotten once");
        assert_eq!(heard(&a), NOBODY);
        assert!(pb.given_up.lock().unwrap().is_empty());
        assert!(board.forget(1, 1), "the only one that stands");
        assert_eq!(heard(&first[0]), NOBODY);
        pb.stands(2);
        assert_eq!(*pb.given_up.lock().unwrap(), [1]);
        // Of two that wait for one question the other still does.
        assert!(board.forget(2, 2));
        assert_eq!(heard(&b), NOBODY);
        pb.say("text");
        assert_eq!(heard(&c), text("text"));
        assert!(!board.forget(2, 3), "it was answered");
        assert_eq!(*pb.given_up.lock().unwrap(), [1]);
        assert_eq!(*pb.put.lock().unwrap(), [1, 2]);
    }
}
