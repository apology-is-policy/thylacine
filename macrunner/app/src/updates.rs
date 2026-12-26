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
        // From here on Sparkle's installer waits for the app's end, whatever the person answers next.
        #[unsafe(method(updater:didExtractUpdate:))]
        fn did_extract(&self, _updater: &AnyObject, _update: &AnyObject) {
            eprintln!("thylacine-mac: a newer version waits for the end of this one");
            self.ivars().set(true);
        }
    }
);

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
        let watch = Watch::alloc(mtm).set_ivars(Cell::new(false));
        // SAFETY: NSObject's init.
        let watch: Retained<Watch> = unsafe { msg_send![super(watch), init] };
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

    /// Whether another version takes this one's place as soon as it ends. That one could not go on with
    /// a machine that this one had saved.
    pub fn wait(&self) -> bool {
        self.watch.ivars().get()
    }
}
