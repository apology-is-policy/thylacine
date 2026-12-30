// The two threads that wait for the pasteboard: one for its text and one for its change count.
//
// A text may be long in coming, since macOS may ask the person before it gives one, and a Mac program
// may not bring what it promised. No session waits for that, and what several ask for is asked once.
// A count needs nobody and takes some microseconds, so a session waits for it, but not for long: when
// the process that says it stands, the folders of the session must not stand with it.
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::{Arc, Condvar, Mutex, MutexGuard};
use std::time::{Duration, Instant};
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

/// How long a session waits for a count.
const SOON: Duration = Duration::from_secs(1);

#[derive(Default)]
struct Counting {
    begun: bool,
    closed: bool,
    /// How many have asked, and how many of them the last count is for.
    asked: u64,
    answered: u64,
    count: i64,
    /// Since when the pasteboard is being asked.
    stands: Option<Instant>,
}

/// The pasteboard's change count, for the sessions.
pub struct Counts {
    pasteboard: Arc<dyn Pasteboard>,
    soon: Duration,
    counting: Arc<(Mutex<Counting>, Condvar)>,
}

impl Drop for Counts {
    fn drop(&mut self) {
        lock(&self.counting.0).closed = true;
        self.counting.1.notify_all();
    }
}

fn lock(counting: &Mutex<Counting>) -> MutexGuard<'_, Counting> {
    counting.lock().unwrap_or_else(|e| e.into_inner())
}

impl Counts {
    pub fn new(pasteboard: Arc<dyn Pasteboard>) -> Counts {
        Counts {
            pasteboard,
            soon: SOON,
            counting: Arc::default(),
        }
    }

    /// The pasteboard's change count as it is after this call. 0 when it is not known or does not come soon,
    /// and at once while a question has stood for so long.
    pub fn count(&self) -> i64 {
        let begun = Instant::now();
        let mut c = lock(&self.counting.0);
        if !c.begun {
            let (pasteboard, counting) = (self.pasteboard.clone(), self.counting.clone());
            let thread = thread::Builder::new()
                .name("mac line count".into())
                .spawn(move || count(&*pasteboard, &counting));
            if thread.is_err() {
                return 0;
            }
            c.begun = true;
        }
        c.asked += 1;
        let mine = c.asked;
        self.counting.1.notify_all();
        while c.answered < mine {
            let since = c.stands.map_or(begun, |stands| stands.min(begun));
            let left = self.soon.saturating_sub(since.elapsed());
            if left.is_zero() {
                return 0;
            }
            let wait = self.counting.1.wait_timeout(c, left);
            c = wait.unwrap_or_else(|e| e.into_inner()).0;
        }
        c.count
    }
}

fn count(pasteboard: &dyn Pasteboard, (counting, more): &(Mutex<Counting>, Condvar)) {
    let mut c = lock(counting);
    while !c.closed {
        if c.answered == c.asked {
            c = more.wait(c).unwrap_or_else(|e| e.into_inner());
            continue;
        }
        let asked = c.asked;
        c.stands = Some(Instant::now());
        drop(c);
        let count = catch_unwind(AssertUnwindSafe(|| pasteboard.count())).unwrap_or(0);
        c = lock(counting);
        (c.answered, c.count, c.stands) = (asked, count, None);
        more.notify_all();
    }
}

#[cfg(test)]
mod tests {
    use super::super::snarf::MemoryPasteboard;
    use super::*;
    use std::sync::mpsc::{channel, Receiver, Sender};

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

    /// A pasteboard whose count comes when a test says it, and how often it was asked for.
    struct Counted {
        asked: Mutex<u64>,
        says: Mutex<Receiver<i64>>,
    }

    impl Pasteboard for Counted {
        fn text(&self, _: usize, _: u64) -> Result<Vec<u8>, u32> {
            Err(E_IO)
        }
        fn count(&self) -> i64 {
            *self.asked.lock().unwrap() += 1;
            let says = self.says.lock().unwrap();
            says.recv_timeout(LONG).unwrap()
        }
        fn set_text(&self, _: &[u8]) -> bool {
            true
        }
    }

    const LONG: Duration = Duration::from_secs(60);

    fn counted(soon: Duration) -> (Arc<Counted>, Counts, Sender<i64>) {
        let (say, says) = channel();
        let (asked, says) = (Mutex::new(0), Mutex::new(says));
        let pb = Arc::new(Counted { asked, says });
        let mut counts = Counts::new(pb.clone());
        counts.soon = soon;
        (pb, counts, say)
    }

    #[test]
    fn a_count_is_from_after_the_question_and_those_who_wait_have_one() {
        let (pb, mut counts, say) = counted(LONG);
        let asked = |n| until("it is asked", || lock(&counts.counting.0).asked == n);
        thread::scope(|s| {
            let first = s.spawn(|| counts.count());
            until("the first is put", || *pb.asked.lock().unwrap() == 1);
            let later = [(); 5].map(|()| s.spawn(|| counts.count()));
            asked(6);
            say.send(5).unwrap();
            assert_eq!(first.join().unwrap(), 5);
            say.send(6).unwrap();
            assert_eq!(later.map(|t| t.join().unwrap()), [6; 5]);
        });
        assert_eq!(*pb.asked.lock().unwrap(), 2);
        // What a question ends in is nobody else's: it is 0, and the next one is put.
        drop(say);
        counts.soon = Duration::from_secs(5);
        assert_eq!([counts.count(), counts.count()], [0, 0]);
        assert_eq!(*pb.asked.lock().unwrap(), 4);
        let have = Arc::strong_count(&pb);
        assert_eq!(have, 3, "the test, the counts and their thread");
        drop(counts);
        until("the thread ends", || Arc::strong_count(&pb) == 1);
    }

    #[test]
    fn a_count_that_stands_is_waited_for_once() {
        let soon = Duration::from_secs(1);
        let (pb, counts, say) = counted(soon);
        let begun = Instant::now();
        assert_eq!(counts.count(), 0);
        assert!(begun.elapsed() >= soon);
        // Those who come while it stands do not wait, however many they are.
        let begun = Instant::now();
        assert_eq!([(); 50].map(|()| counts.count()), [0; 50]);
        assert!(begun.elapsed() < soon, "{:?}", begun.elapsed());
        assert_eq!(*pb.asked.lock().unwrap(), 1);
        // One that came late is nobody's, and one more is put for all of them.
        say.send(7).unwrap();
        until("the next is put", || *pb.asked.lock().unwrap() == 2);
        say.send(8).unwrap();
        until("all are answered", || {
            let c = lock(&counts.counting.0);
            c.answered == c.asked && c.stands.is_none()
        });
        say.send(9).unwrap();
        assert_eq!(counts.count(), 9);
        // Whoever comes when it has stood for a while waits for the rest of that time.
        let begun = Instant::now();
        thread::scope(|s| {
            let first = s.spawn(|| counts.count());
            until("it is put", || *pb.asked.lock().unwrap() == 4);
            thread::sleep(soon * 3 / 4);
            assert_eq!(counts.count(), 0);
            assert!(begun.elapsed() < soon * 7 / 4, "{:?}", begun.elapsed());
            assert_eq!(first.join().unwrap(), 0);
        });
        say.send(0).unwrap();
        say.send(0).unwrap();
    }
}
