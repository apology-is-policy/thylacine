// The pasteboard behind `snarf`: the Mac's general pasteboard, or one in memory for a test.
use std::sync::Mutex;

use ninep::{E_ACCES, E_IO};
use objc2::rc::autoreleasepool;
use objc2::runtime::NSObjectProtocol;
use objc2::sel;
use objc2_app_kit::{NSPasteboard, NSPasteboardAccessBehavior, NSPasteboardTypeString};
use objc2_foundation::{NSArray, NSString};

/// `Board` calls these, one at a time and always on its one thread.
pub trait Pasteboard: Send + Sync {
    /// The pasteboard's plain text as UTF-8, empty when it holds no text, or the errno of one that
    /// is there and is not given. macOS may ask the person first, and then this stands until they
    /// have answered.
    fn text(&self) -> Result<Vec<u8>, u32>;
    /// Replace what the pasteboard holds with `text`. False when the pasteboard refused it.
    fn set_text(&self, text: &str) -> bool;
}

/// The Mac's general pasteboard.
pub struct SystemPasteboard;

/// What a pasteboard has by way of text. One that offers a text and does not give it has been
/// replaced between the two questions, or it is `kept_back`.
fn text_of(pb: &NSPasteboard) -> Result<Vec<u8>, u32> {
    // SAFETY: NSPasteboardTypeString is an immutable framework constant.
    let kind = unsafe { NSPasteboardTypeString };
    let kinds = NSArray::from_slice(&[kind]);
    for _ in 0..8 {
        let count = pb.changeCount();
        if let Some(s) = pb.stringForType(kind) {
            return Ok(s.to_string().into_bytes());
        }
        if pb.availableTypeFromArray(&kinds).is_none() {
            return Ok(Vec::new());
        }
        if pb.changeCount() == count {
            break;
        }
    }
    let knows = pb.respondsToSelector(sel!(accessBehavior));
    Err(kept_back(knows.then(|| pb.accessBehavior())))
}

/// The errno of a text that is offered and not given. macOS (15.4 and later) says whether it asks the
/// person or denies this app: EACCES. Otherwise the program that copied the text did not bring it, or
/// it is no text: EIO. A "no" itself has not been seen, only what AppKit's header says of one.
fn kept_back(access: Option<NSPasteboardAccessBehavior>) -> u32 {
    match access {
        Some(NSPasteboardAccessBehavior::Ask | NSPasteboardAccessBehavior::AlwaysDeny) => E_ACCES,
        _ => E_IO,
    }
}

impl Pasteboard for SystemPasteboard {
    fn text(&self) -> Result<Vec<u8>, u32> {
        autoreleasepool(|_| text_of(&NSPasteboard::generalPasteboard()))
    }

    fn set_text(&self, text: &str) -> bool {
        autoreleasepool(|_| set_on(&NSPasteboard::generalPasteboard(), text))
    }
}

fn set_on(pb: &NSPasteboard, text: &str) -> bool {
    // SAFETY: NSPasteboardTypeString is an immutable framework constant.
    let kind = unsafe { NSPasteboardTypeString };
    pb.clearContents();
    pb.setString_forType(&NSString::from_str(text), kind)
}

/// A pasteboard that is a string, for a test that must not touch the person's pasteboard.
pub struct MemoryPasteboard(Mutex<String>);

impl MemoryPasteboard {
    pub fn new(text: &str) -> MemoryPasteboard {
        MemoryPasteboard(Mutex::new(text.to_string()))
    }
}

impl Pasteboard for MemoryPasteboard {
    fn text(&self) -> Result<Vec<u8>, u32> {
        let text = self.0.lock().unwrap_or_else(|e| e.into_inner()).clone();
        Ok(text.into_bytes())
    }

    fn set_text(&self, text: &str) -> bool {
        *self.0.lock().unwrap_or_else(|e| e.into_inner()) = text.to_string();
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use objc2::rc::Retained;
    use objc2::runtime::NSObject;
    use objc2::{define_class, msg_send, AnyThread};
    use crate::interop::board::Board;
    use objc2_app_kit::NSPasteboardTypePNG;
    use std::sync::{mpsc, Arc};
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

    /// A pasteboard of this test's own: the person's is not looked at.
    #[test]
    fn a_text_no_text_and_one_that_is_kept_back_are_three_answers() {
        autoreleasepool(|_| {
            let name = format!("org.thylacine.mac.test.{}", std::process::id());
            let pb = NSPasteboard::pasteboardWithName(&NSString::from_str(&name));
            // SAFETY: immutable framework constants.
            let (text, other) = unsafe { (NSPasteboardTypeString, NSPasteboardTypePNG) };
            pb.clearContents();
            assert_eq!(text_of(&pb), Ok(Vec::new()), "nothing on it");
            assert!(pb.setString_forType(&NSString::from_str("h\u{e9}llo"), text));
            assert_eq!(text_of(&pb), Ok("h\u{e9}llo".as_bytes().to_vec()));
            // Offered by an owner who never brings it. macOS asks nobody about a pasteboard of a name.
            for (kind, want) in [(text, Err(E_IO)), (other, Ok(Vec::new()))] {
                // SAFETY: the kinds are the framework's, and nobody is the owner.
                unsafe { pb.declareTypes_owner(&NSArray::from_slice(&[kind]), None) };
                assert_eq!(text_of(&pb), want, "{kind}");
            }
            // Replaced while it was asked for: the new text is the answer.
            // SAFETY: NSObject's init, and an owner that has the method it is asked by.
            let owner: Retained<Replaces> = unsafe { msg_send![Replaces::alloc(), init] };
            unsafe { pb.declareTypes_owner(&NSArray::from_slice(&[text]), Some(&owner)) };
            assert_eq!(text_of(&pb), Ok(b"newer".to_vec()));
            use NSPasteboardAccessBehavior as Is;
            let all = [Is::Default, Is::Ask, Is::AlwaysAllow, Is::AlwaysDeny];
            let errnos = all.map(|a| kept_back(Some(a)));
            assert_eq!(errnos, [E_IO, E_ACCES, E_IO, E_ACCES]);
            assert_eq!(kept_back(None), E_IO, "a macOS that does not say");
            pb.clearContents();
        })
    }

    /// The pasteboard of a name, used as the general one is.
    struct Named(String);

    impl Named {
        fn of<T>(&self, f: impl FnOnce(&NSPasteboard) -> T) -> T {
            autoreleasepool(|_| f(&NSPasteboard::pasteboardWithName(&NSString::from_str(&self.0))))
        }
    }

    impl Pasteboard for Named {
        fn text(&self) -> Result<Vec<u8>, u32> {
            self.of(text_of)
        }
        fn set_text(&self, text: &str) -> bool {
            self.of(|pb| set_on(pb, text))
        }
    }

    /// AppKit ends the process when two threads are in one pasteboard.
    #[test]
    fn many_threads_read_and_set_one_pasteboard() {
        let name = format!("org.thylacine.mac.many.{}", std::process::id());
        let board = Board::new(Arc::new(Named(name)), 1 << 20);
        assert!(board.set("0 0".into(), |taken| assert!(taken)));
        thread::scope(|s| {
            for who in 0..8 {
                let board = &board;
                s.spawn(move || {
                    for n in 0..100 {
                        if who < 2 {
                            board.set(format!("{who} {n}"), |taken| assert!(taken));
                            continue;
                        }
                        let (tell, told) = mpsc::channel();
                        assert!(board.ask(who, move |said| tell.send(said).unwrap()));
                        let text = told.recv_timeout(Duration::from_secs(20)).unwrap().unwrap();
                        assert!(text.len() >= 3, "{text:?}");
                    }
                });
            }
        });
        Named(format!("org.thylacine.mac.many.{}", std::process::id())).of(|pb| pb.clearContents());
    }
}
