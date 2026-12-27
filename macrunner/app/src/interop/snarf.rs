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
    /// Replace what the pasteboard holds with `text`, whatever is no UTF-8 in it replaced. False when
    /// the pasteboard refused it. It does not wait for a `text` that stands.
    fn set_text(&self, text: &[u8]) -> bool;
}

/// What is asked of `text_of`.
#[derive(Clone, Copy, Debug)]
pub struct Question {
    /// The longest text that is wanted.
    pub max: usize,
    /// A change count whose text is not asked for.
    pub skip: Option<i64>,
    /// The change count of the last text that is known to have been set, or 0.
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
    /// It gave no text. It may have been `changed` since the look, or the copy may not be finished, or
    /// macOS asks the person or denies the app (`refused`). The caller says whether to look again, and
    /// waits before that if it wants to.
    Nothing { changed: bool, refused: bool },
}

/// What a pasteboard has by way of text.
///
/// What one process has set another one sees up to some milliseconds later, the change count and the
/// text together (measured, macOS 27).
///
/// A copy is several steps: the pasteboard is cleared, which is what its change count counts, and then
/// gets one kind of data after the other. So what is there by one count may lack its text, or the text
/// its data, only for the moment.
pub fn text_of(
    pb: &NSPasteboard,
    q: Question,
    step: &mut dyn FnMut(Step) -> bool,
) -> Result<Vec<u8>, u32> {
    // SAFETY: NSPasteboardTypeString is an immutable framework constant.
    let kind = unsafe { NSPasteboardTypeString };
    let kinds = NSArray::from_slice(&[kind]);
    loop {
        let mut count = pb.changeCount() as i64;
        while count < q.since && step(Step::Behind) {
            count = pb.changeCount() as i64;
        }
        if q.skip == Some(count) {
            return Err(E_IO);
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
            let knows = pb.respondsToSelector(sel!(accessBehavior));
            said = Err(kept_back(knows.then(|| pb.accessBehavior())));
        }
        let changed = pb.changeCount() as i64 != count;
        let refused = said == Err(E_ACCES);
        if !step(Step::Nothing { changed, refused }) {
            return said;
        }
    }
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
pub struct MemoryPasteboard(Mutex<String>);

impl MemoryPasteboard {
    pub fn new(text: &str) -> MemoryPasteboard {
        MemoryPasteboard(Mutex::new(text.to_string()))
    }
}

impl Pasteboard for MemoryPasteboard {
    fn text(&self, _: usize, _: u64) -> Result<Vec<u8>, u32> {
        let text = self.0.lock().unwrap_or_else(|e| e.into_inner());
        Ok(text.clone().into_bytes())
    }

    fn set_text(&self, text: &[u8]) -> bool {
        let text = String::from_utf8_lossy(text).into_owned();
        *self.0.lock().unwrap_or_else(|e| e.into_inner()) = text;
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
    use std::sync::atomic::{AtomicU64, Ordering};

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

    /// A pasteboard of a test's own, which goes with it: the person's is not looked at.
    pub struct Own(pub String);

    impl Own {
        pub fn new() -> Own {
            static MADE: AtomicU64 = AtomicU64::new(0);
            let n = MADE.fetch_add(1, Ordering::Relaxed);
            Own(format!("org.thylacine.mac.test.{}.{n}", std::process::id()))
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
            let (refused, look) = (false, Step::Look(pb.changeCount() as i64));
            let changed = false;
            let nothing = Step::Nothing { changed, refused };
            assert_eq!(steps(pb, false), (Ok(Vec::new()), vec![look, nothing]));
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
            let changed = true;
            let nothing = Step::Nothing { changed, refused };
            assert_eq!(steps, [Step::Look(first), nothing, Step::Look(last)]);
            assert_ne!(first, last);
        });
        use NSPasteboardAccessBehavior as Is;
        let all = [Is::Default, Is::Ask, Is::AlwaysAllow, Is::AlwaysDeny];
        let errnos = all.map(|a| kept_back(Some(a)));
        assert_eq!(errnos, [E_IO, E_ACCES, E_IO, E_ACCES]);
        assert_eq!(kept_back(None), E_IO, "a macOS that does not say");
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
            assert_eq!(ask(5, Some(count), &mut |s| panic!("{s:?}")), Err(E_IO));
            assert!(ask(5, Some(count - 1), &mut |_| false).is_ok());
        });
    }
}
