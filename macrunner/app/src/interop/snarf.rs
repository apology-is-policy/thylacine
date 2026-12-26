// The pasteboard behind `snarf`: the Mac's general pasteboard, or one in memory for a test.
use std::sync::Mutex;

use ninep::E_ACCES;
use objc2::rc::autoreleasepool;
use objc2_app_kit::{NSPasteboard, NSPasteboardTypeString};
use objc2_foundation::{NSArray, NSString};

pub trait Pasteboard: Send + Sync {
    /// The pasteboard's plain text as UTF-8, empty when it holds no text, or the errno of one that
    /// is there and is not given. macOS may ask the person first, and then this stands until they
    /// have answered.
    fn text(&self) -> Result<Vec<u8>, u32>;
    /// Replace what the pasteboard holds with `text`. False when the pasteboard refused it.
    fn set_text(&self, text: &str) -> bool;
}

/// The Mac's general pasteboard. NSPasteboard may be used from any thread.
pub struct SystemPasteboard;

/// What a pasteboard has by way of text. One that offers a text and does not give it is macOS's
/// "no", unless it was replaced between the two questions.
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
    Err(E_ACCES)
}

impl Pasteboard for SystemPasteboard {
    fn text(&self) -> Result<Vec<u8>, u32> {
        autoreleasepool(|_| text_of(&NSPasteboard::generalPasteboard()))
    }

    fn set_text(&self, text: &str) -> bool {
        autoreleasepool(|_| {
            let pb = NSPasteboard::generalPasteboard();
            // SAFETY: NSPasteboardTypeString is an immutable framework constant.
            let kind = unsafe { NSPasteboardTypeString };
            pb.clearContents();
            pb.setString_forType(&NSString::from_str(text), kind)
        })
    }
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
    use objc2_app_kit::NSPasteboardTypePNG;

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
            // Offered by an owner who never brings it: so a "no" of macOS looks.
            for (kind, want) in [(text, Err(E_ACCES)), (other, Ok(Vec::new()))] {
                // SAFETY: the kinds are the framework's, and nobody is the owner.
                unsafe { pb.declareTypes_owner(&NSArray::from_slice(&[kind]), None) };
                assert_eq!(text_of(&pb), want, "{kind}");
            }
            // Replaced while it was asked for: the new text is the answer.
            // SAFETY: NSObject's init, and an owner that has the method it is asked by.
            let owner: Retained<Replaces> = unsafe { msg_send![Replaces::alloc(), init] };
            unsafe { pb.declareTypes_owner(&NSArray::from_slice(&[text]), Some(&owner)) };
            assert_eq!(text_of(&pb), Ok(b"newer".to_vec()));
            pb.clearContents();
        })
    }
}
