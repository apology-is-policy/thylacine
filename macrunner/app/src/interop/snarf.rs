// The pasteboard behind `snarf`: the Mac's general pasteboard, or one in memory for a test.
use std::sync::Mutex;

use ninep::{E_ACCES, E_FBIG, E_IO};
use objc2::runtime::NSObjectProtocol;
use objc2::sel;
use objc2_app_kit::{NSPasteboard, NSPasteboardAccessBehavior, NSPasteboardTypeString};
use objc2_foundation::{NSArray, NSString};

pub trait Pasteboard: Send + Sync {
    /// The pasteboard's plain text as UTF-8, empty when it holds no text, or the errno of one that
    /// is there and is not given. `Board` gives nobody one that is longer than `max`, so that need
    /// not be brought: E_FBIG. macOS may ask the person first, and then this stands until they have
    /// answered. `Board` calls it, for one question at a time, each with a higher number.
    fn text(&self, max: usize, question: u64) -> Result<Vec<u8>, u32>;
    /// Nobody waits for the answer to `question` any more, whose `text` stands or is about to be
    /// called: it need not find one.
    fn give_up(&self, _question: u64) {}
    /// Whether a text can be set, so far as that is known before there is one. Who writes hears of
    /// trouble here and not when the text is set, since a guest does not wait for the answer to a clunk.
    fn can_set(&self) -> bool {
        true
    }
    /// The pasteboard's change count, or 0 when it is not known. Every copy raises it, and a `set_text` by
    /// one. So whoever asks sees that there is another text without a look at it, which macOS may ask the
    /// person about. A `text` that is asked for afterwards is no older than what was counted. The count may be
    /// 0 also when a `text` brought none by that count, until the next copy: one that comes later does not
    /// raise it, and somebody else may have the count with none.
    fn count(&self) -> i64 {
        0
    }
    /// Replace what the pasteboard holds with `text`, whatever is no UTF-8 in it replaced. False when
    /// the pasteboard refused it or did not answer. It does not wait for a `text` that stands.
    fn set_text(&self, text: &[u8]) -> bool;
}

/// What is asked of `text_of`.
#[derive(Clone, Copy, Debug)]
pub struct Question {
    /// The longest text that is wanted.
    pub max: usize,
    /// A change count whose text is not asked for, and the errno that is said instead. One that was
    /// refused is asked for all the same when macOS would no longer ask or deny.
    pub skip: Option<(i64, u32)>,
    /// A change count that the pasteboard is known to have reached, or 0.
    pub since: i64,
}

/// What `text_of` tells its caller on the way.
#[derive(Debug, PartialEq)]
pub enum Step {
    /// This process sees the pasteboard as it was before `since`. The caller waits a little, and says
    /// whether to look again.
    Behind,
    /// The pasteboard is looked at. Its change count.
    Look(i64),
    /// It gave no text, though one may be `offered`. It may have been `changed` since the look, or the
    /// copy may not be finished, or macOS asks the person or denies the app (`refused`). The caller says
    /// whether to look again, and waits before that if it wants to.
    Nothing {
        changed: bool,
        offered: bool,
        refused: bool,
    },
}

/// What a pasteboard has by way of text.
///
/// What one process has set another one sees up to some milliseconds later, the change count and the
/// text together (measured, macOS 27).
///
/// A copy is several steps: the pasteboard is cleared, which is what its change count counts, and then
/// gets one kind of data after the other. So what is there by one count may lack its text, or the text
/// its data, only for the moment. A pasteboard that is changed all the time may show no text in any look
/// though it is never without one for long: that is E_IO, and not an empty text.
pub fn text_of(
    pb: &NSPasteboard,
    q: Question,
    step: &mut dyn FnMut(Step) -> bool,
) -> Result<Vec<u8>, u32> {
    // SAFETY: NSPasteboardTypeString is an immutable framework constant.
    let kind = unsafe { NSPasteboardTypeString };
    let kinds = NSArray::from_slice(&[kind]);
    let access = || {
        let knows = pb.respondsToSelector(sel!(accessBehavior));
        knows.then(|| pb.accessBehavior())
    };
    loop {
        let mut count = pb.changeCount() as i64;
        while count < q.since && step(Step::Behind) {
            count = pb.changeCount() as i64;
        }
        if let Some(errno) = left_alone(q, count, access) {
            return Err(errno);
        }
        step(Step::Look(count));
        let mut said = Ok(Vec::new());
        if pb.availableTypeFromArray(&kinds).is_some() {
            if let Some(data) = pb.dataForType(kind) {
                if data.len() > q.max {
                    return Err(E_FBIG);
                }
                let text = String::from_utf8(data.to_vec()).map_err(|_| E_IO)?;
                // The mark of a byte order is not the text's.
                return Ok(match text.strip_prefix('\u{feff}') {
                    Some(rest) => rest.as_bytes().to_vec(),
                    None => text.into_bytes(),
                });
            }
            said = Err(kept_back(access()));
        }
        let changed = pb.changeCount() as i64 != count;
        let (offered, refused) = (said.is_err(), said == Err(E_ACCES));
        if !step(Step::Nothing {
            changed,
            offered,
            refused,
        }) {
            return if changed && !offered { Err(E_IO) } else { said };
        }
    }
}

/// The errno of a text that is not asked for. Who said no may have allowed the app since then, in the
/// settings of macOS.
fn left_alone(
    q: Question,
    count: i64,
    access: impl Fn() -> Option<NSPasteboardAccessBehavior>,
) -> Option<u32> {
    let (_, errno) = q.skip.filter(|&(at, _)| at == count)?;
    (errno != E_ACCES || kept_back(access()) == E_ACCES).then_some(errno)
}

/// The errno of a text that is offered and not given. macOS (15.4 and later) says whether it asks the
/// person or denies this app: EACCES. Otherwise the program that copied the text did not bring it:
/// EIO. A "no" itself has not been seen, only what AppKit's header says of one.
fn kept_back(access: Option<NSPasteboardAccessBehavior>) -> u32 {
    match access {
        Some(NSPasteboardAccessBehavior::Ask | NSPasteboardAccessBehavior::AlwaysDeny) => E_ACCES,
        _ => E_IO,
    }
}

/// The change count that `text` has on the pasteboard, or None when it refused it.
pub fn set_on(pb: &NSPasteboard, text: &str) -> Option<i64> {
    // SAFETY: NSPasteboardTypeString is an immutable framework constant.
    let kind = unsafe { NSPasteboardTypeString };
    let count = pb.clearContents();
    let taken = pb.setString_forType(&NSString::from_str(text), kind);
    taken.then_some(count as i64)
}

/// A pasteboard that is a string, for a test that must not touch the person's pasteboard.
pub struct MemoryPasteboard(Mutex<(String, i64)>);

impl MemoryPasteboard {
    pub fn new(text: &str) -> MemoryPasteboard {
        MemoryPasteboard(Mutex::new((text.to_string(), 1)))
    }
}

impl Pasteboard for MemoryPasteboard {
    fn text(&self, _: usize, _: u64) -> Result<Vec<u8>, u32> {
        let has = self.0.lock().unwrap_or_else(|e| e.into_inner());
        Ok(has.0.clone().into_bytes())
    }

    fn count(&self) -> i64 {
        self.0.lock().unwrap_or_else(|e| e.into_inner()).1
    }

    fn set_text(&self, text: &[u8]) -> bool {
        let text = String::from_utf8_lossy(text).into_owned();
        let mut has = self.0.lock().unwrap_or_else(|e| e.into_inner());
        *has = (text, has.1 + 1);
        true
    }
}

#[cfg(test)]
pub mod tests {
    use super::*;
    use objc2::rc::{autoreleasepool, Retained};
    use objc2::runtime::NSObject;
    use objc2::{define_class, msg_send, AnyThread};
    use objc2_app_kit::{NSPasteboardTypePNG, NSPasteboardTypeRTF};
    use objc2_foundation::NSData;
    use std::io::{self, Write};
    use std::sync::atomic::{AtomicU64, Ordering};
    use std::sync::mpsc;
    use std::thread;
    use std::time::Duration;

    define_class!(
        // SAFETY: NSObject may be subclassed freely, and this has no Drop.
        #[unsafe(super(NSObject))]
        struct Replaces;

        impl Replaces {
            /// Asked for the text it promised, it puts another one there.
            #[unsafe(method(pasteboard:provideDataForType:))]
            fn provide(&self, pb: &NSPasteboard, kind: &NSString) {
                pb.clearContents();
                pb.setString_forType(&NSString::from_str("newer"), kind);
            }
        }
    );

    /// While a test holds it: ends the run, with the test's name, when that takes two minutes. A
    /// question without an end would hold the run for good, and nobody would learn which it was.
    pub struct Ends(#[allow(dead_code)] mpsc::Sender<()>);

    impl Ends {
        pub fn soon() -> Ends {
            let (held, gone) = mpsc::channel();
            let test = thread::current().name().unwrap_or_default().to_owned();
            thread::spawn(move || {
                let late = gone.recv_timeout(Duration::from_secs(120));
                if late == Err(mpsc::RecvTimeoutError::Timeout) {
                    // Not eprintln, which the test harness would keep to itself.
                    let _ = writeln!(io::stderr(), "{test}: no end in two minutes");
                    std::process::exit(101);
                }
            });
            Ends(held)
        }
    }

    /// A pasteboard of a test's own, which goes with it: the person's is not looked at.
    pub struct Own(pub String, #[allow(dead_code)] Ends);

    impl Own {
        pub fn new() -> Own {
            static MADE: AtomicU64 = AtomicU64::new(0);
            let n = MADE.fetch_add(1, Ordering::Relaxed);
            let name = format!("org.thylacine.mac.test.{}.{n}", std::process::id());
            Own(name, Ends::soon())
        }

        /// One test at a time is in AppKit.
        pub fn with<T>(&self, f: impl FnOnce(&NSPasteboard) -> T) -> T {
            static ONE: Mutex<()> = Mutex::new(());
            let _one = ONE.lock().unwrap_or_else(|e| e.into_inner());
            autoreleasepool(|_| {
                f(&NSPasteboard::pasteboardWithName(&NSString::from_str(
                    &self.0,
                )))
            })
        }

        /// Its change count then, as from `promises` too.
        pub fn holds(&self, kind: &str, data: &[u8]) -> i64 {
            self.with(|pb| {
                let count = pb.clearContents();
                let data = NSData::with_bytes(data);
                assert!(pb.setData_forType(Some(&data), &NSString::from_str(kind)));
                count as i64
            })
        }

        /// A text that is promised. This process never listens for who asks for it, so it never comes.
        pub fn promises(&self) -> i64 {
            self.with(|pb| {
                // SAFETY: an immutable framework constant; NSObject's init; an owner that has the
                // method it is asked by, and is never freed.
                unsafe {
                    let owner: Retained<Replaces> = msg_send![Replaces::alloc(), init];
                    let kinds = NSArray::from_slice(&[NSPasteboardTypeString]);
                    let count = pb.declareTypes_owner(&kinds, Some(&owner));
                    std::mem::forget(owner);
                    count as i64
                }
            })
        }
    }

    impl Drop for Own {
        fn drop(&mut self) {
            // SAFETY: nobody has this pasteboard but the test that ends.
            self.with(|pb| -> () { unsafe { msg_send![pb, releaseGlobally] } });
        }
    }

    const ANY: Question = Question {
        max: 100,
        skip: None,
        since: 0,
    };

    /// What is there now, and nothing is waited for.
    fn text(pb: &NSPasteboard) -> Result<Vec<u8>, u32> {
        text_of(pb, ANY, &mut |_| false)
    }

    /// The answer and the way to it. Whether to look `again` is said to each look that finds nothing.
    fn steps(pb: &NSPasteboard, again: bool) -> (Result<Vec<u8>, u32>, Vec<Step>) {
        let mut steps = Vec::new();
        let said = text_of(pb, ANY, &mut |s| {
            steps.push(s);
            again
        });
        (said, steps)
    }

    #[test]
    fn a_text_no_text_and_one_that_is_kept_back_are_three_answers() {
        Own::new().with(|pb| {
            // SAFETY: immutable framework constants.
            let (string, other) = unsafe { (NSPasteboardTypeString, NSPasteboardTypePNG) };
            pb.clearContents();
            assert_eq!(text(pb), Ok(Vec::new()), "nothing on it");
            let nothing = |changed, offered| Step::Nothing {
                changed,
                offered,
                refused: false,
            };
            let look = Step::Look(pb.changeCount() as i64);
            let all = vec![look, nothing(false, false)];
            assert_eq!(steps(pb, false), (Ok(Vec::new()), all));
            assert!(pb.setString_forType(&NSString::from_str("h\u{e9}llo"), string));
            assert_eq!(text(pb), Ok("h\u{e9}llo".as_bytes().to_vec()));
            // Offered by an owner who never brings it. macOS asks nobody about a pasteboard of a name.
            for (kind, want) in [(string, Err(E_IO)), (other, Ok(Vec::new()))] {
                // SAFETY: the kinds are the framework's, and nobody is the owner.
                unsafe { pb.declareTypes_owner(&NSArray::from_slice(&[kind]), None) };
                assert_eq!(text(pb), want, "{kind}");
            }
            // Replaced while it was asked for: the new text is the answer, and each was announced.
            // SAFETY: NSObject's init, and an owner that has the method it is asked by.
            let owner: Retained<Replaces> = unsafe { msg_send![Replaces::alloc(), init] };
            unsafe { pb.declareTypes_owner(&NSArray::from_slice(&[string]), Some(&owner)) };
            let first = pb.changeCount() as i64;
            let (said, steps) = steps(pb, true);
            assert_eq!(said, Ok(b"newer".to_vec()));
            let last = pb.changeCount() as i64;
            assert_eq!(
                steps,
                [Step::Look(first), nothing(true, true), Step::Look(last)]
            );
            assert_ne!(first, last);
        });
        use NSPasteboardAccessBehavior as Is;
        let all = [Is::Default, Is::Ask, Is::AlwaysAllow, Is::AlwaysDeny];
        let errnos = all.map(|a| kept_back(Some(a)));
        assert_eq!(errnos, [E_IO, E_ACCES, E_IO, E_ACCES]);
        assert_eq!(kept_back(None), E_IO, "a macOS that does not say");
    }

    #[test]
    fn a_pasteboard_that_is_changed_at_each_look_is_not_an_empty_one() {
        Own::new().with(|pb| {
            for (others, want) in [(true, Err(E_IO)), (false, Ok(Vec::new()))] {
                pb.clearContents();
                let mut looks = 0;
                let said = text_of(pb, ANY, &mut |s| {
                    if let Step::Look(_) = s {
                        looks += 1;
                        if others {
                            pb.clearContents();
                        }
                    }
                    looks < 5
                });
                assert_eq!((said, looks), (want, 5));
            }
        });
    }

    /// The steps of a copy, each made while the reader waits. What it says at the end, and how often it
    /// looked.
    fn while_copied(pb: &NSPasteboard, copy: &[&dyn Fn()]) -> (Result<Vec<u8>, u32>, usize) {
        let (mut copy, mut looks) = (copy.iter(), 0);
        let said = text_of(pb, ANY, &mut |s| {
            if let Step::Look(_) = s {
                looks += 1;
                return true;
            }
            copy.next().map(|step| step()).is_some()
        });
        (said, looks)
    }

    #[test]
    fn a_copy_that_is_not_finished_is_looked_at_again() {
        Own::new().with(|pb| {
            // SAFETY: immutable framework constants.
            let (string, other) = unsafe { (NSPasteboardTypeString, NSPasteboardTypePNG) };
            let data = NSData::with_bytes(b"picture");
            let clear = || {
                pb.clearContents();
            };
            let picture = || assert!(pb.setData_forType(Some(&data), other));
            let words = || assert!(pb.setString_forType(&NSString::from_str("text"), string));
            // SAFETY: the kind is the framework's, and nobody is the owner.
            let declare = || unsafe {
                pb.declareTypes_owner(&NSArray::from_slice(&[string]), None);
            };
            let nothing = || ();
            let text = || Ok(b"text".to_vec());
            clear();
            assert_eq!(while_copied(pb, &[&words]), (text(), 2));
            clear();
            assert_eq!(while_copied(pb, &[&nothing, &picture, &words]), (text(), 4));
            declare();
            assert_eq!(while_copied(pb, &[&nothing, &words]), (text(), 3));
            // Another copy begins while the first is waited for.
            clear();
            assert_eq!(while_copied(pb, &[&declare, &clear, &words]), (text(), 4));
            // And what never has one.
            clear();
            assert_eq!(while_copied(pb, &[&nothing, &picture]), (Ok(Vec::new()), 3));
            declare();
            assert_eq!(while_copied(pb, &[&nothing]), (Err(E_IO), 2));
        });
    }

    #[test]
    fn what_was_there_before_the_last_set_is_not_the_answer() {
        Own::new().with(|pb| {
            let old = set_on(pb, "old").unwrap();
            assert_eq!(pb.changeCount() as i64, old);
            // `new` is set after so many looks, or never.
            for (after, text, looks) in [(1, "new", 1), (3, "new", 3), (9, "old", 5)] {
                let since = set_on(pb, "old").unwrap() + 1;
                let mut behind = 0;
                let said = text_of(pb, Question { since, ..ANY }, &mut |s| {
                    if s != Step::Behind {
                        return false;
                    }
                    behind += 1;
                    if behind == after {
                        assert_eq!(set_on(pb, "new"), Some(since));
                    }
                    behind < 5
                });
                assert_eq!((said, behind), (Ok(text.into()), looks));
            }
        });
    }

    #[test]
    fn a_text_of_another_kind_is_the_same_text_and_one_that_is_no_text_is_an_errno() {
        let own = Own::new();
        let utf16: Vec<u8> = "h\u{e9}llo"
            .encode_utf16()
            .flat_map(u16::to_le_bytes)
            .collect();
        // SAFETY: an immutable framework constant.
        let rtf = unsafe { NSPasteboardTypeRTF }.to_string();
        for (kind, data) in [
            ("public.utf8-plain-text", "\u{feff}h\u{e9}llo".as_bytes()),
            ("public.utf16-plain-text", &utf16),
            (&rtf, b"{\\rtf1\\ansi h\\'e9llo}"),
        ] {
            own.holds(kind, data);
            let said = own.with(text).map(|t| String::from_utf8(t).unwrap());
            assert_eq!(said.as_deref(), Ok("h\u{e9}llo"), "{kind}");
        }
        own.holds("public.utf8-plain-text", b"h\xe9llo");
        assert_eq!(own.with(text), Err(E_IO));
    }

    #[test]
    fn a_text_that_is_too_long_or_to_be_left_alone_is_an_errno() {
        let own = Own::new();
        own.holds("public.utf8-plain-text", b"hello");
        own.with(|pb| {
            let count = pb.changeCount() as i64;
            let ask = |max, skip, step: &mut dyn FnMut(Step) -> bool| {
                text_of(
                    pb,
                    Question {
                        max,
                        skip,
                        since: 0,
                    },
                    step,
                )
            };
            assert_eq!(ask(5, None, &mut |_| false), Ok(b"hello".to_vec()));
            assert_eq!(ask(4, None, &mut |_| false), Err(E_FBIG));
            let not = &mut |s| panic!("{s:?}");
            assert_eq!(ask(5, Some((count, E_IO)), not), Err(E_IO));
            assert!(ask(5, Some((count - 1, E_IO)), &mut |_| false).is_ok());
            assert!(ask(5, Some((count, E_ACCES)), &mut |_| false).is_ok());
        });
        // A no is one for as long as macOS asks or denies, and what has crashed is not asked about.
        use NSPasteboardAccessBehavior as Is;
        for (access, no) in [
            (None, false),
            (Some(Is::Default), false),
            (Some(Is::AlwaysAllow), false),
            (Some(Is::Ask), true),
            (Some(Is::AlwaysDeny), true),
        ] {
            let left = |errno, count| {
                let skip = Some((7, errno));
                left_alone(Question { skip, ..ANY }, count, || access)
            };
            assert_eq!(left(E_ACCES, 7), no.then_some(E_ACCES), "{access:?}");
            assert_eq!(left(E_IO, 7), Some(E_IO));
            assert_eq!([left(E_ACCES, 6), left(E_IO, 8)], [None, None]);
        }
    }
}
