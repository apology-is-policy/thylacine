// Newer versions of the app (docs/MAC-RUNNER.md 4.7). Sparkle looks for them, asks the person, and
// replaces the app once it has ended. It ends the app by a Quit, so the guest shuts down first.
//
// An app that is given to people says in its Info.plist where newer ones are, and has the framework in
// it. Any other has neither, and never looks.
use objc2::rc::{Allocated, Retained};
use objc2::runtime::{AnyClass, AnyObject, NSObject};
use objc2::{define_class, msg_send, sel, DefinedClass, MainThreadMarker, MainThreadOnly};
use objc2_app_kit::{NSApplication, NSEventMask, NSMenuItem};
use objc2_foundation::{ns_string, NSBundle, NSDate, NSDefaultRunLoopMode, NSString};
use std::cell::Cell;
use std::ffi::CStr;

// With a zero before it as well: so macrunner/check-macho.py sees that the program opens it.
const FRAMEWORK: &[u8] = b"\0@rpath/Sparkle.framework/Versions/B/Sparkle\0";

define_class!(
    // SAFETY: NSObject allows subclassing; Watch has no Drop.
    #[unsafe(super = NSObject)]
    #[thread_kind = MainThreadOnly]
    #[name = "ThylacineUpdates"]
    #[ivars = Cell<bool>]
    struct Watch;

    // Of Sparkle's SPUUpdaterDelegate, whose methods it looks for by name.
    impl Watch {
        // Sparkle says that it is unpacked, and has only handed it to its installer. That one looks at the
        // signature now. If it is right it unpacks it, and waits for the app's end whatever the person answers.
        #[unsafe(method(updater:didExtractUpdate:))]
        fn did_extract(&self, _updater: &AnyObject, _update: &AnyObject) {
            eprintln!("thylacine-mac: a newer version is with its installer, for the end of this one");
            self.ivars().set(true);
        }

        // There was something wrong with it, or on the way to it. The installer has ended, or was told to.
        // Sparkle says so when the person has closed its window about it, which nothing can be done behind.
        #[unsafe(method(updater:didAbortWithError:))]
        fn did_abort(&self, _updater: &AnyObject, _why: &AnyObject) {
            self.none_comes();
        }

        // One that was ready before can be skipped still. That is no error.
        #[unsafe(method(updater:userDidMakeChoice:forUpdate:state:))]
        fn did_choose(&self, _updater: &AnyObject, choice: isize, _update: &AnyObject, _state: &AnyObject) {
            if choice == SKIP {
                self.none_comes();
            }
        }
    }
);

// SPUUserUpdateChoiceSkip.
const SKIP: isize = 0;

impl Watch {
    fn new(mtm: MainThreadMarker) -> Retained<Watch> {
        let watch = Watch::alloc(mtm).set_ivars(Cell::new(false));
        // SAFETY: NSObject's init.
        unsafe { msg_send![super(watch), init] }
    }

    fn none_comes(&self) {
        if self.ivars().replace(false) {
            eprintln!("thylacine-mac: the newer version does not take this one's place");
        }
    }
}

pub struct Updates {
    controller: Retained<AnyObject>,
    watch: Retained<Watch>,
}

impl Updates {
    /// Look for newer versions, if this app says where they are.
    pub fn start(mtm: MainThreadMarker) -> Option<Updates> {
        NSBundle::mainBundle().objectForInfoDictionaryKey(ns_string!("SUFeedURL"))?;
        match Updates::with_sparkle(mtm) {
            Ok(updates) => Some(updates),
            Err(why) => {
                eprintln!("thylacine-mac: newer versions are not looked for: {why}");
                None
            }
        }
    }

    fn with_sparkle(mtm: MainThreadMarker) -> Result<Updates, String> {
        let name = CStr::from_bytes_with_nul(&FRAMEWORK[1..]).map_err(|e| e.to_string())?;
        // SAFETY: a library of this app's own bundle, whose signature covers it. It stays loaded.
        if unsafe { libc::dlopen(name.as_ptr(), libc::RTLD_LAZY) }.is_null() {
            return Err(format!("{} does not load", name.to_string_lossy()));
        }
        let class = AnyClass::get(c"SPUStandardUpdaterController")
            .ok_or("Sparkle has no updater of the name it had")?;
        let watch = Watch::new(mtm);
        let none: Option<&AnyObject> = None;
        // SAFETY: SPUStandardUpdaterController.h: a BOOL and two delegates, which it does not hold. The
        // first is held beside it, and there is no second.
        let controller: Retained<AnyObject> = unsafe {
            let new: Allocated<AnyObject> = msg_send![class, alloc];
            msg_send![new, initWithStartingUpdater: true, updaterDelegate: &*watch, userDriverDelegate: none]
        };
        Ok(Updates { controller, watch })
    }

    /// The menu's item. Sparkle says itself when it can be chosen.
    pub fn item(&self, mtm: MainThreadMarker) -> Retained<NSMenuItem> {
        // SAFETY: the controller has the method, takes any sender, and lives as long as the app.
        unsafe {
            let item = NSMenuItem::initWithTitle_action_keyEquivalent(
                NSMenuItem::alloc(mtm),
                &NSString::from_str("Check for Updates\u{2026}"),
                Some(sel!(checkForUpdates:)),
                ns_string!(""),
            );
            item.setTarget(Some(&self.controller));
            item
        }
    }

    /// Look for a newer version as the menu's item does, and come back once there is nothing more to say of it.
    /// For an app that has nothing else to do, whose events are run in here: a Quit ends it here as well.
    pub fn look(&self, mtm: MainThreadMarker) {
        // SAFETY: as for the item, and the controller's updater, which it holds.
        let updater: Retained<AnyObject> = unsafe {
            let sender: Option<&AnyObject> = None;
            let () = msg_send![&*self.controller, checkForUpdates: sender];
            msg_send![&*self.controller, updater]
        };
        let app = NSApplication::sharedApplication(mtm);
        // SAFETY: SPUUpdater.h: a BOOL, which is yes from the call above until the last window is closed.
        while unsafe { msg_send![&*updater, sessionInProgress] } {
            let soon = NSDate::dateWithTimeIntervalSinceNow(0.2);
            let event = app.nextEventMatchingMask_untilDate_inMode_dequeue(
                NSEventMask::Any,
                Some(&soon),
                // SAFETY: a constant of the framework.
                unsafe { NSDefaultRunLoopMode },
                true,
            );
            if let Some(event) = event {
                app.sendEvent(&event);
            }
        }
    }

    /// Whether another version takes this one's place as soon as it ends, if its installer finds nothing wrong
    /// with it. That one could not go on with a machine that this one had saved.
    pub fn wait(&self) -> bool {
        self.watch.ivars().get()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // What Sparkle says, by the names that it looks for. It says of an archive that is refused what it says of
    // a good one first, and only then the error.
    #[test]
    fn a_version_that_does_not_come_is_not_waited_for() {
        // SAFETY: nothing of AppKit is asked, and the object stays on this thread.
        let watch = Watch::new(unsafe { MainThreadMarker::new_unchecked() });
        let any = NSObject::new();
        let any: &AnyObject = &any;
        for name in [
            sel!(updater:didExtractUpdate:),
            sel!(updater:didAbortWithError:),
            sel!(updater:userDidMakeChoice:forUpdate:state:),
        ] {
            // SAFETY: NSObject's method, which takes a selector and answers with a BOOL.
            assert!(unsafe { msg_send![&*watch, respondsToSelector: name] });
        }
        // SAFETY: the methods above, with the types of SPUUpdaterDelegate.h. None of them looks at an object.
        let extract = || unsafe {
            let () = msg_send![&*watch, updater: any, didExtractUpdate: any];
        };
        let abort = || unsafe {
            let () = msg_send![&*watch, updater: any, didAbortWithError: any];
        };
        let choose = |choice: isize| unsafe {
            let () = msg_send![&*watch, updater: any, userDidMakeChoice: choice, forUpdate: any, state: any];
        };
        let waits = || watch.ivars().get();
        assert!(!waits());
        // "Install", which begins only the download.
        choose(1);
        assert!(!waits());
        extract();
        assert!(waits());
        abort();
        assert!(!waits());
        // One that is good, and put off to the app's end. Asked again, the person skips it.
        extract();
        choose(2);
        assert!(waits());
        choose(1);
        assert!(waits());
        choose(0);
        assert!(!waits());
    }
}
