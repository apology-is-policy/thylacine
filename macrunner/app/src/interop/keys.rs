// The text behind `keymap`: what the Mac's keys type (docs/MAC-RUNNER.md 4.4).
//
// Who has read it hears of the next one: a question stands until the text is another than the one that
// was read, so nobody has to look again and again. A layout that is there and gone again before anybody
// heard of it is no change.
use std::mem;
use std::sync::{Arc, Mutex, MutexGuard};

use ninep::E_BADF;

use super::board::Said;

/// `who` asked, as its question `ask`, and has `had`.
struct Asker {
    who: u64,
    ask: u64,
    had: Option<Arc<Vec<u8>>>,
    hear: Box<dyn FnOnce(Said) + Send>,
}

#[derive(Default)]
struct Kept {
    /// None until the Mac's layout was read once.
    text: Option<Arc<Vec<u8>>>,
    /// Each has the text that is in force, or there is none.
    askers: Vec<Asker>,
}

#[derive(Default)]
pub struct Keymap(Mutex<Kept>);

impl Keymap {
    fn kept(&self) -> MutexGuard<'_, Kept> {
        self.0.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// The text from now on.
    pub fn put(&self, text: Vec<u8>) {
        let text = Arc::new(text);
        let heard = {
            let mut k = self.kept();
            k.text = Some(text.clone());
            let askers = mem::take(&mut k.askers).into_iter();
            let (stay, heard): (Vec<_>, Vec<_>) = askers.partition(|a| a.had.as_ref() == Some(&text));
            k.askers = stay;
            heard
        };
        for a in heard {
            (a.hear)(Ok(text.clone()));
        }
    }

    /// `who` asks as its question `ask` for a text that is not `had`, and `hear` gets it, at once if
    /// there is one. It must not wait.
    pub fn ask(
        &self,
        who: u64,
        ask: u64,
        had: Option<Arc<Vec<u8>>>,
        hear: impl FnOnce(Said) + Send + 'static,
    ) {
        let now = {
            let mut k = self.kept();
            match &k.text {
                Some(text) if had.as_ref() != Some(text) => text.clone(),
                _ => {
                    let hear = Box::new(hear);
                    k.askers.push(Asker { who, ask, had, hear });
                    return;
                }
            }
        };
        hear(Ok(now));
    }

    fn take(&self, who: u64, ask: u64) -> Option<Asker> {
        let mut k = self.kept();
        let i = k.askers.iter().position(|a| a.who == who && a.ask == ask)?;
        Some(k.askers.remove(i))
    }

    /// Nobody waits for the question `ask` of `who` any more. True when it was not answered yet, and it
    /// never will be.
    pub fn forget(&self, who: u64, ask: u64) -> bool {
        self.take(who, ask).is_some()
    }

    /// The file that the question was asked through is closed. The next text can be days away, so who
    /// waits is told now.
    pub fn close(&self, who: u64, ask: u64) {
        if let Some(a) = self.take(who, ask) {
            (a.hear)(Err(E_BADF));
        }
    }

    #[cfg(test)]
    pub fn askers(&self) -> usize {
        self.kept().askers.len()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::mpsc::{channel, Receiver, TryRecvError};

    fn ask(k: &Keymap, who: u64, ask: u64, had: Option<&str>) -> Receiver<Said> {
        let (tell, told) = channel();
        let had = had.map(|t| Arc::new(t.as_bytes().to_vec()));
        k.ask(who, ask, had, move |said| tell.send(said).unwrap());
        told
    }

    fn text(t: &str) -> Result<Said, TryRecvError> {
        Ok(Ok(Arc::new(t.as_bytes().to_vec())))
    }

    const WAITS: Result<Said, TryRecvError> = Err(TryRecvError::Empty);
    const NEVER: Result<Said, TryRecvError> = Err(TryRecvError::Disconnected);

    #[test]
    fn who_has_the_text_waits_for_another_and_who_has_none_gets_it() {
        let k = Keymap::default();
        let first = ask(&k, 1, 1, None);
        assert_eq!(first.try_recv(), WAITS, "there is no text, and an empty one is not said");
        k.put(b"cz".to_vec());
        assert_eq!(first.try_recv(), text("cz"));
        assert_eq!(ask(&k, 1, 2, None).try_recv(), text("cz"));
        assert_eq!(ask(&k, 1, 3, Some("us")).try_recv(), text("cz"), "it is another already");

        let (has, other) = (ask(&k, 1, 4, Some("cz")), ask(&k, 2, 4, Some("cz")));
        k.put(b"cz".to_vec());
        assert_eq!((has.try_recv(), other.try_recv()), (WAITS, WAITS), "the same again is no change");
        k.put(b"us".to_vec());
        assert_eq!((has.try_recv(), other.try_recv()), (text("us"), text("us")));
        assert_eq!(ask(&k, 1, 5, None).try_recv(), text("us"), "and who comes later");
        assert_eq!(k.askers(), 0);
        k.put(b"cz".to_vec());
        assert_eq!(has.try_recv(), NEVER, "one answer to a question");
    }

    #[test]
    fn a_question_is_forgotten_by_who_asked_it_and_a_closed_one_is_answered() {
        let k = Keymap::default();
        k.put(b"cz".to_vec());
        let [a, b, c] = [(1, 1), (1, 2), (2, 1)].map(|(who, n)| ask(&k, who, n, Some("cz")));
        assert!(!k.forget(2, 2) && !k.forget(3, 1), "nobody's");
        assert!(k.forget(1, 1));
        assert!(!k.forget(1, 1), "once");
        assert_eq!(a.try_recv(), NEVER);
        k.close(1, 2);
        assert_eq!(b.try_recv(), Ok(Err(E_BADF)));
        k.close(1, 2);
        k.put(b"us".to_vec());
        assert_eq!(c.try_recv(), text("us"));
        assert!(!k.forget(2, 1), "it was answered");
    }

    #[test]
    fn who_hears_a_text_may_ask_for_the_next() {
        let k = Arc::new(Keymap::default());
        let (tell, told) = channel();
        let same = k.clone();
        k.ask(1, 1, None, move |said| tell.send(ask(&same, 1, 2, said.ok().map(|_| "cz"))).unwrap());
        k.put(b"cz".to_vec());
        let next = told.try_recv().expect("it can ask");
        assert_eq!(next.try_recv(), WAITS);
        k.put(b"us".to_vec());
        assert_eq!(next.try_recv(), text("us"));

        let (tell, told) = channel();
        let same = k.clone();
        k.ask(1, 3, None, move |_| tell.send(ask(&same, 1, 4, Some("us"))).unwrap());
        assert_eq!(told.try_recv().expect("at once too").try_recv(), WAITS);
    }
}
