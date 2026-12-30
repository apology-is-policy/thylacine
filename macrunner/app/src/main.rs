// Thylacine for Mac: a window on a guest. With no arguments it is a person's own system, made at the
// first run (systems), on a machine in the app's hidden helper (vm, helper). --boot starts the guest of
// a build directory in the same way; --attach shows one somebody else started with
// `-display dbus,p2p=on`, by its monitor's socket. The line to the Mac (interop) is served beside the
// window, or alone when only --mac-line is given. The remaining arguments are a test's (view::Options).
mod archive;
mod asks;
mod caps;
mod clone;
mod display;
mod flush;
mod folders;
mod helper;
mod install;
mod interop;
mod keymap;
mod layout;
mod private;
mod record;
mod saved;
mod script;
mod seal;
mod shortcuts;
mod stuck;
mod surfaces;
mod systems;
mod updates;
mod view;
mod vm;
// The guest's own rule for a scale, compiled into the tests from its source, so that what the
// tests say a guest makes of a size is what a guest makes of it.
#[cfg(test)]
#[rustfmt::skip]
#[allow(dead_code, clippy::all)]
#[path = "../../../usr/lib/libhalcyon/src/scale.rs"]
mod guest_scale;

use std::cell::{Cell, OnceCell, RefCell};
use std::collections::VecDeque;
use std::ffi::c_void;
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::ptr::NonNull;
use std::sync::{mpsc, Arc};
use std::time::{Duration, Instant};

use block2::RcBlock;
use dispatch2::{DispatchQueue, MainThreadBound};
use objc2::rc::Retained;
use objc2::runtime::{AnyObject, ProtocolObject, Sel};
use objc2::{define_class, msg_send, sel, ClassType, DefinedClass, MainThreadOnly, Message};
use objc2_app_kit::{
    NSAlert, NSAlertFirstButtonReturn, NSAlertStyle, NSApplication, NSApplicationActivationPolicy,
    NSApplicationDelegate, NSApplicationTerminateReply, NSBackingStoreType, NSControlStateValueOff,
    NSControlStateValueOn, NSEvent, NSEventModifierFlags, NSEventType, NSMenu, NSMenuDelegate,
    NSMenuDidBeginTrackingNotification, NSMenuItem, NSModalResponse, NSModalResponseAbort,
    NSModalResponseOK, NSOpenPanel, NSProgressIndicator, NSResponder, NSTextField, NSWindow,
    NSWindowCollectionBehavior, NSWindowDelegate, NSWindowStyleMask,
};
use objc2_foundation::{
    ns_string, MainThreadMarker, NSActivityOptions, NSArray, NSDate, NSDateFormatter,
    NSDateFormatterStyle, NSDistributedNotificationCenter, NSNotification, NSNotificationCenter,
    NSNotificationSuspensionBehavior, NSObject, NSObjectProtocol, NSPoint, NSProcessInfo, NSRect, NSRunLoop, NSRunLoopCommonModes, NSSize, NSString, NSTimer,
};

use display::{Display, Memory, Qemu, QmpError, Told};
use folders::Folders;
use helper::{Ended, Helper};
use install::{Sum, Template};
use interop::Share;
use private::{Private, LINE};
use record::{Logs, Record};
use saved::{Belongs, Free, Keys, Loading, Mark, No, Place, Saving};
use shortcuts::Shortcuts;
use stuck::Stuck;
use surfaces::Surfaces;
use systems::{About, Home, Offered};
use updates::Updates;
use view::{GuestView, Options};
use vm::{Guest, Machine};

define_class!(
    // SAFETY: NSApplication allows subclassing; Application has no ivars and no Drop.
    #[unsafe(super(NSApplication, NSResponder, NSObject))]
    #[thread_kind = MainThreadOnly]
    #[name = "ThylacineApplication"]
    struct Application;

    impl Application {
        // AppKit does not deliver a key-up while Command is held. The guest saw the key go down, so it
        // must see it come up, or the key stays held there.
        #[unsafe(method(sendEvent:))]
        fn send_event(&self, ev: &NSEvent) {
            if ev.r#type() == NSEventType::KeyUp && ev.modifierFlags().contains(NSEventModifierFlags::Command) {
                if let Some(window) = ev.window(self.mtm()) {
                    window.sendEvent(ev);
                    return;
                }
            }
            // A key with Command is the guest's Super and a key, from here on: Log Out, Shift-Command-Q, is macOS's
            // from this event, and AppKit asks no view about it. Only while the guest has the keys.
            if ev.r#type() == NSEventType::KeyDown {
                if view::with_the_keys(ev, self.mtm()).is_some_and(|view| view.command_key(ev)) {
                    return;
                }
                // The chord closes a tile of the guest's. Where a question has come up over the window meanwhile it
                // closes nothing, and does not log a person out either.
                if keymap::is_log_out(ev.modifierFlags().0, &view::signs(ev)) && view::shows_a_guest(self) {
                    return;
                }
            }
            let _: () = unsafe { msg_send![super(self), sendEvent: ev] };
        }

        // While a Quit waits for its answer, AppKit takes another one from the menu for a yes and
        // asks nobody. The guest may be saving then.
        #[unsafe(method(terminate:))]
        fn terminate(&self, sender: Option<&AnyObject>) {
            // SAFETY: the delegate is this app's own, and has the method.
            let waits = self.delegate().is_some_and(|d| unsafe { msg_send![&*d, quitAgain] });
            if !waits {
                let _: () = unsafe { msg_send![super(self), terminate: sender] };
            }
        }
    }
);

// Whose machine the window shows.
enum Source {
    // Somebody else's, by its monitor's socket.
    Attach(String),
    Boot(Box<Boot>),
    // Nobody's: why there is none.
    Refused(String),
}

// The machine this app starts, and starts again after it has stopped.
struct Boot {
    machine: Machine,
    // Where the guest's console and QEMU's own words are kept, this app's from its first start on.
    log_dir: PathBuf,
    logs: OnceCell<Logs>,
    // The directory made for the line's socket, if it is this app's.
    line_dir: Option<Private>,
    // A person's own system, which no other app has while this one runs.
    home: Option<Arc<Home>>,
    // Where the key of a machine that is put away is kept. None: a timed run that was not told.
    keys: Option<Keys>,
}

impl Boot {
    // As its files are now. Between two starts a person can go to another of their systems, and an update gives
    // the one they have another version.
    fn machine(&self) -> Result<Machine, String> {
        let mut machine = self.machine.clone();
        if let Some(home) = &self.home {
            machine.guest = home.guest(None)?;
        }
        Ok(machine)
    }

    // The version that goes into the person's system before it starts.
    fn due(&self) -> Option<Template> {
        let home = self.home.as_ref()?;
        Template::in_bundle().ok().filter(|new| home.is_due(new))
    }

    // Whether all is there that a machine of the person's own starts from. One that goes on needs it too, also what
    // its memory is not marked with.
    fn is_there(&self) -> Result<(), String> {
        self.home.as_ref().map_or(Ok(()), |home| home.is_there())
    }

    // Whether a start from the beginning would bring back what the system lacks.
    fn mends(&self) -> bool {
        let home = self.home.as_ref();
        home.is_some_and(|home| Template::in_bundle().is_ok_and(|new| home.mends(&new)))
    }

    // Where the machine is put away when its window is closed, if it is a person's own.
    fn place(&self) -> Option<Place> {
        let (home, keys) = (self.home.as_ref()?, self.keys.clone()?);
        Some(Place::new(&home.system(), keys))
    }

    // That nothing waits, for a machine that starts from the beginning. What does is gone then; a run that has
    // no place for one leaves it alone.
    fn free(&self) -> Result<Free, String> {
        match (self.place(), &self.home) {
            (Some(place), _) => place.throw_away(None).map_err(|e| cannot_throw_away(&e)),
            (None, Some(home)) => {
                let system = home.system();
                Free::where_none_waits(&system).map_err(|e| format!("{}: {e}", system.display()))
            }
            (None, None) => Ok(Free::without_a_place()),
        }
    }

    // What its memory belongs to: the helper that runs it, and its disks as they are now.
    fn belongs(&self, helper: &str) -> Result<Belongs, String> {
        let mark = |file: &Path| Mark::of(file).map_err(|e| format!("{}: {e}", file.display()));
        let machine = self.machine()?;
        let system = machine.guest.system.clone();
        let system = system.ok_or("there is no disk with the system's files")?;
        Ok(Belongs {
            helper: helper.into(),
            mac: saved::mac()?,
            machine: Sum::of(machine.kind().as_bytes()),
            system: mark(&system)?,
            pool: mark(&machine.guest.pool)?,
        })
    }
}

// What is known before a machine of this app's starts.
struct Ready {
    waiting: Option<(Loading, UnixStream)>, // the one that was put away, if it can go on
    build: Option<Result<String, String>>, // which helper will run it, for one that can be put away
}

// A machine of this app's that is running. Dropped, it ends.
struct Running {
    number: u64,
    helper: Helper,
    build: Option<Result<String, String>>, // which helper that is, for a machine that has a place to be put away in
    system: Option<Mark>,                  // the disk with the system's files that it was given
    said: Record,
    console: Record,
    _awake: Awake,
}

// macOS slows down an app whose windows are all out of sight, and the helper with it. Not while this
// is held: the guest goes on with what it does. The Mac may still go to sleep.
struct Awake(Retained<ProtocolObject<dyn NSObjectProtocol>>);
impl Awake {
    fn new() -> Awake {
        Awake(
            NSProcessInfo::processInfo().beginActivityWithOptions_reason(
                NSActivityOptions::UserInitiatedAllowingIdleSystemSleep,
                ns_string!("A machine is running"),
            ),
        )
    }
}
impl Drop for Awake {
    fn drop(&mut self) {
        // SAFETY: what beginActivity gave, once.
        unsafe { NSProcessInfo::processInfo().endActivity(&self.0) }
    }
}

// How far a Quit has come, or the closing of the window, or a change to another system.
#[derive(Clone, Copy, PartialEq)]
enum Leaving {
    No,
    // The window is closed, and the machine is being put away. A Quit may wait for that.
    Saving { quit: bool },
    // The guest has been asked to shut down, and AppKit is told once it has.
    Asked,
    // The same, and once it has the machine starts from another system.
    Changing(To),
    Over,
}
impl Leaving {
    fn waits(self) -> bool {
        matches!(self, Leaving::Asked | Leaving::Changing(_))
    }

    // What comes next when the machine is gone that it was about.
    fn then(self) -> Then {
        match self {
            Leaving::Asked | Leaving::Saving { quit: true } | Leaving::Over => Then::Ends,
            Leaving::Changing(to) => Then::Changes(to),
            Leaving::No | Leaving::Saving { quit: false } => Then::Asks,
        }
    }
}
#[derive(Debug, PartialEq)]
enum Then {
    Ends,        // the app does, and what there is to tell the next start tells
    Changes(To), // another system's machine starts
    Asks,        // the person says what is to be done
}

// What the closing of the window finds.
struct Now {
    leaving: bool, // a Quit or another system waits already, or another Close
    update: bool, // another version takes this one's place then, and could not go on with what this one saves
    reads: bool,  // the machine that was put away has not gone on yet
    runs: bool,   // the machine does, and has a place to be put away in
    asked: bool,  // a question is up
    gl: bool,     // it draws by OpenGL, and QEMU has no way to write that down
}
// And what becomes of the machine.
#[derive(Clone, Copy, Debug, PartialEq)]
enum Closing {
    Quit, // the guest is asked to shut down
    Ask,  // the same, once the person knows that nothing is saved
    StaysSaved,
    InMemory,
    ToDisk,
}
impl Now {
    fn closing(&self) -> Closing {
        if self.leaving {
            Closing::Quit
        } else if self.reads && !self.update {
            Closing::StaysSaved
        } else if !self.runs || self.asked {
            Closing::Quit
        } else if self.gl {
            // The app does not end.
            Closing::InMemory
        } else if self.update {
            Closing::Ask
        } else {
            Closing::ToDisk
        }
    }
}

// What the machine starts from next.
#[derive(Clone, Copy, Debug, PartialEq)]
enum To {
    // A system that is still to be made, from the guest this app carries.
    New,
    // Another one of the person's.
    Kept(u32),
    // The copy from before the last update.
    Back,
    // The one that it is, with this app's version in it.
    Updated,
}

struct Ivars {
    window: OnceCell<Retained<NSWindow>>,
    view: OnceCell<Retained<GuestView>>,
    source: Source,
    first_run: Cell<Option<Template>>, // what the person's system is still to be made from
    running: RefCell<Option<Running>>,
    folders: Option<Folders>, // what the line to the Mac shares, if there is one
    shortcuts: Shortcuts,     // whether the Mac's own go to the guest
    line: RefCell<Option<mpsc::Sender<()>>>, // let go of, it lets the line connect to the machine
    folder_menu: Retained<NSMenu>, // made anew at every change of them
    system_menu: Retained<NSMenu>, // made anew when it is opened
    bar: OnceCell<Retained<NSMenu>>,
    // What looks for newer versions of the app, in one that is given to people.
    updates: OnceCell<Updates>,
    starts: Cell<u64>, // how many machines have been started; a machine's number
    sheet: RefCell<Option<Retained<NSAlert>>>, // the question that is asked now
    paused: Cell<bool>, // the machine is there and does not run: the Mac's disk is full
    pause: RefCell<String>, // why, in QEMU's words
    went_on: Cell<Option<(u64, Instant)>>, // the machine that was last told to go on, and when
    leaving: Cell<Leaving>,
    closed: Cell<bool>,              // the window is, and the app is still there
    saving: RefCell<Option<Saving>>, // the machine's memory on its way to the disk
    waiting: RefCell<Option<(Loading, UnixStream)>>, // and on its way back: for a machine that is not told yet
    loading: RefCell<Option<Loading>>,               // for one that is reading it
    anew: RefCell<Option<String>>, // why a machine that was put away does not go on, until the person is told
    failed: RefCell<Option<String>>, // why the last try to have it go on ended, for the question about the next
    not_updated: RefCell<Option<String>>, // why the system has its old version still, until the person is told
    pressed: Cell<u64>, // where the guest's console was when its power button was pressed last
    looks: RefCell<Option<Retained<NSTimer>>>, // looks after a guest that was asked to shut down
    no_machine: RefCell<(&'static str, String)>, // why there is none, as the person was told it
    answers: RefCell<VecDeque<String>>, // a test's: the buttons it presses, in order
    choices: RefCell<VecDeque<String>>, // a test's: the menu items it chooses, one at each SIGUSR1
    opts: Options,
    activate: bool,
}

// What follows a button.
type Follows = Box<dyn Fn(&Delegate)>;
// What follows the start of a machine: its display, or why there is none.
type Shows = fn(&Delegate, Result<Display, String>);

// How long what a machine said last may take to arrive once it has ended.
const LAST_LINE: Duration = Duration::from_secs(1);
// A machine that is paused again this soon after it was told to go on had no room, or cannot.
const AT_ONCE: Duration = Duration::from_secs(10);
// How long a guest that was asked to shut down is waited for before the person is asked. It takes a second
// or two; what it gives a program and its file server to end is longer than this, and seldom needed.
const GUEST_LEAVES: Duration = Duration::from_secs(20);
// The question about a machine that was put away and takes long to come back.
const STILL_READ: &str = "Thylacine is still being read from the disk";
// The question of a Close while a newer version waits for the app's end.
const NOT_SAVED: &str = "Thylacine cannot be saved for its newer version";
// A test's run ends with this when its machine ended first.
const MACHINE_STOPPED: i32 = 3;
// A test presses its button this many seconds after the question came up.
const THINKING: f64 = 2.0;

define_class!(
    // SAFETY: NSObject allows subclassing; Delegate has no Drop.
    #[unsafe(super = NSObject)]
    #[thread_kind = MainThreadOnly]
    #[name = "ThylacineDelegate"]
    #[ivars = Ivars]
    struct Delegate;

    unsafe impl NSObjectProtocol for Delegate {}

    unsafe impl NSApplicationDelegate for Delegate {
        #[unsafe(method(applicationDidFinishLaunching:))]
        fn did_finish_launching(&self, _n: &NSNotification) {
            match self.ivars().first_run.take() {
                Some(template) => self.install(template),
                None => self.open(),
            }
        }

        #[unsafe(method(applicationDidResignActive:))]
        fn did_resign_active(&self, _n: &NSNotification) {
            self.let_go();
        }

        // Quit, a closed window, a signal and the end of the Mac's session come here. A guest that
        // runs shuts down first.
        #[unsafe(method(applicationShouldTerminate:))]
        fn should_terminate(&self, _app: &NSApplication) -> NSApplicationTerminateReply {
            match self.ask_guest() {
                true => NSApplicationTerminateReply::TerminateLater,
                false => NSApplicationTerminateReply::TerminateNow,
            }
        }

        // A click on the app in the Dock. A machine that waits in memory goes on.
        #[unsafe(method(applicationShouldHandleReopen:hasVisibleWindows:))]
        fn should_handle_reopen(&self, _app: &NSApplication, _visible: bool) -> bool {
            let closed = self.ivars().closed.get();
            self.wake();
            !closed
        }

        #[unsafe(method(applicationWillTerminate:))]
        fn will_terminate(&self, _n: &NSNotification) {
            if let Some(v) = self.ivars().view.get() {
                v.part();
                // No machine of this app's outlives it.
                self.end_machine();
            }
            if let Some(all) = &self.ivars().folders {
                all.end();
            }
            self.tidy();
        }
    }

    impl Delegate {
        // Another Quit. Whether one is waiting for the guest already: the person is asked now what is
        // to become of it, and need not wait until it is late.
        #[unsafe(method(quitAgain))]
        fn quit_again(&self) -> bool {
            let saves = self.ivars().leaving.get() == Leaving::Saving { quit: true };
            let waits = saves || self.ivars().leaving.get() == Leaving::Asked;
            match self.has_a_person() {
                true if saves => self.state_is_late(),
                true if waits => {
                    self.guest_stays();
                }
                _ => {}
            }
            waits
        }
    }

    // The menus' items. They have no target, so they come here at the end of the responders.
    impl Delegate {
        #[unsafe(method(closeWindow:))]
        fn close_window(&self, _sender: Option<&AnyObject>) {
            if let Some(window) = self.ivars().window.get() {
                window.performClose(None);
            }
        }

        #[unsafe(method(shareFolder:))]
        fn share_folder(&self, _sender: Option<&AnyObject>) {
            self.choose_folder();
        }

        #[unsafe(method(toggleShortcuts:))]
        fn toggle_shortcuts(&self, _sender: Option<&AnyObject>) {
            if let Err(why) = self.ivars().shortcuts.toggle() {
                self.not_kept("The Mac’s shortcuts", &why);
            }
        }

        #[unsafe(method(validateMenuItem:))]
        fn validate_menu_item(&self, item: &NSMenuItem) -> bool {
            match item.action() {
                Some(a) if a == sel!(toggleShortcuts:) => {
                    let ours = &self.ivars().shortcuts;
                    item.setState(if ours.wanted() { NSControlStateValueOn } else { NSControlStateValueOff });
                    ours.can()
                }
                // A folder is chosen in a sheet of the window, and the first run has none yet.
                Some(a) if a == sel!(shareFolder:) => self.open_window().is_some(),
                Some(a) if a == sel!(closeWindow:) => {
                    self.open_window().is_some_and(|w| w.attachedSheet().is_none())
                }
                Some(a)
                    if [
                        sel!(newSystem:),
                        sel!(otherSystem:),
                        sel!(backToCopy:),
                        sel!(updateSystem:),
                        sel!(removeSystem:),
                    ]
                    .contains(&a) =>
                {
                    self.may_change()
                }
                _ => true,
            }
        }

        #[unsafe(method(toggleReadOnly:))]
        fn toggle_read_only(&self, item: &NSMenuItem) {
            self.with_folder(item, |all, s| all.set_read_only(&s.name, !s.read_only));
        }

        #[unsafe(method(stopSharing:))]
        fn stop_sharing(&self, item: &NSMenuItem) {
            self.with_folder(item, |all, s| all.stop(&s.name));
        }

        #[unsafe(method(newSystem:))]
        fn new_system(&self, _sender: Option<&AnyObject>) {
            self.offer(To::New);
        }

        #[unsafe(method(otherSystem:))]
        fn other_system(&self, item: &NSMenuItem) {
            if let Ok(n) = u32::try_from(item.tag()) {
                self.offer(To::Kept(n));
            }
        }

        #[unsafe(method(backToCopy:))]
        fn back_to_copy(&self, _sender: Option<&AnyObject>) {
            self.offer(To::Back);
        }

        #[unsafe(method(updateSystem:))]
        fn update_system(&self, _sender: Option<&AnyObject>) {
            self.offer(To::Updated);
        }

        #[unsafe(method(removeSystem:))]
        fn remove_system(&self, item: &NSMenuItem) {
            if let Ok(n) = u32::try_from(item.tag()) {
                self.offer_to_remove(n);
            }
        }

        // The System menu's, of its delegate. Without this one AppKit has the menu made anew at each key that is
        // pressed with Command, to look for it there.
        #[unsafe(method(menuHasKeyEquivalent:forEvent:target:action:))]
        fn menu_has_key(
            &self,
            _menu: &NSMenu,
            _ev: &NSEvent,
            _target: *mut *mut AnyObject,
            _action: *mut c_void, // a selector
        ) -> bool {
            false
        }

        // A menu that is open takes the key events, releases included, and the window stays key
        // throughout: what the guest holds is let go of as the menu opens.
        #[unsafe(method(menuDidBeginTracking:))]
        fn menu_did_begin_tracking(&self, _n: &NSNotification) {
            self.let_go();
        }

        #[unsafe(method(layoutChanged:))]
        fn layout_changed(&self, _n: &NSNotification) {
            layout::look();
        }
    }

    // The System menu's: what it offers changes with the systems, and the room they take with every start.
    unsafe impl NSMenuDelegate for Delegate {
        #[unsafe(method(menuNeedsUpdate:))]
        fn menu_needs_update(&self, _menu: &NSMenu) {
            self.fill_system_menu();
        }
    }

    unsafe impl NSWindowDelegate for Delegate {
        #[unsafe(method(windowDidBecomeKey:))]
        fn did_become_key(&self, _n: &NSNotification) {
            self.ivars().shortcuts.window_has_keys(true);
            layout::look();
        }

        #[unsafe(method(windowDidResignKey:))]
        fn did_resign_key(&self, _n: &NSNotification) {
            self.ivars().shortcuts.window_has_keys(false);
            self.let_go();
        }

        // A captured pointer is held at a point of the screen, over the picture. A window that
        // moves, changes its size or its screen, or goes to or from full screen is not under
        // that point for certain any more, and a click of a hidden pointer would be whatever
        // window's is: the capture ends. What the guest holds is not let go of: the window is
        // still where its input goes.
        #[unsafe(method(windowDidMove:))]
        fn did_move(&self, _n: &NSNotification) {
            self.give_pointer_back();
        }

        #[unsafe(method(windowDidResize:))]
        fn did_resize(&self, _n: &NSNotification) {
            self.give_pointer_back();
        }

        #[unsafe(method(windowDidChangeScreen:))]
        fn did_change_screen(&self, _n: &NSNotification) {
            self.give_pointer_back();
        }

        #[unsafe(method(windowWillEnterFullScreen:))]
        fn will_enter_full_screen(&self, _n: &NSNotification) {
            self.give_pointer_back();
        }

        #[unsafe(method(windowWillExitFullScreen:))]
        fn will_exit_full_screen(&self, _n: &NSNotification) {
            self.give_pointer_back();
        }

        // The machine is put away. Where it cannot be, closing the window is a Quit, and the window stays
        // until the machine has ended: the guest's last words are in it, and a question needs it.
        #[unsafe(method(windowShouldClose:))]
        fn should_close(&self, _window: &NSWindow) -> bool {
            if !self.put_away() {
                NSApplication::sharedApplication(self.mtm()).terminate(None);
            }
            false
        }
    }
);

impl Delegate {
    // The window on the machine, which is started if it is this app's.
    fn open(&self) {
        self.go(|this, started| match started {
            Ok(display) => this.open_on(display),
            Err(e) => this.could_not_start(&e),
        });
    }

    fn open_on(&self, display: Display) {
        let mtm = self.mtm();
        let frame = NSRect::new(NSPoint::new(0.0, 0.0), NSSize::new(1280.0, 800.0));
        let view = GuestView::new(mtm, frame, display, self.ivars().opts.clone())
            .unwrap_or_else(|e| self.could_not_start(&e));
        // SAFETY: released-when-closed is turned off below, as a window outside a controller needs.
        let window = unsafe {
            NSWindow::initWithContentRect_styleMask_backing_defer(
                NSWindow::alloc(mtm),
                frame,
                NSWindowStyleMask::Titled
                    | NSWindowStyleMask::Closable
                    | NSWindowStyleMask::Miniaturizable
                    | NSWindowStyleMask::Resizable,
                NSBackingStoreType::Buffered,
                false,
            )
        };
        unsafe { window.setReleasedWhenClosed(false) };
        window.setTitle(&NSString::from_str(view::TITLE));
        window.setCollectionBehavior(NSWindowCollectionBehavior::FullScreenPrimary);
        window.setAcceptsMouseMovedEvents(true);
        window.setContentView(Some(&view));
        window.makeFirstResponder(Some(&view));
        window.setDelegate(Some(ProtocolObject::from_ref(self)));
        // The least the window can be dragged to. The guest takes a mode for any size told
        // (its modes go down to 320x200). Its trusted screen needs 800x720 pixels and is
        // sized once, when the guest starts: at the size told by then, or at the first
        // that fits of that size over 2, times 2, over 3, times 3, over 4, times 4. The
        // size told is in pixels, so this least size is 1280x800 on a display of scale 2
        // and fits as it is; at scale 1 it is 640x400 and the trusted screen is twice that.
        window.setContentMinSize(NSSize::new(640.0, 400.0));
        window.center();
        // A machine that was put away is shown where it was, if the Mac's screen still has that place.
        if let Some((loading, _)) = self.ivars().waiting.borrow().as_ref() {
            if !loading.window().is_empty() {
                window.setFrameFromString(&NSString::from_str(loading.window()));
            }
        }
        window.makeKeyAndOrderFront(None);
        // Before anything else is sent: a guest that has not started yet starts at this size,
        // and one of this app's own waits for it.
        view.tell_size();
        self.appear();
        self.ivars().window.set(window).ok();
        self.ivars().view.set(view.clone()).ok();
        self.begin();
        if let Some(path) = &self.ivars().opts.script {
            let view = Arc::new(MainThreadBound::new(view, mtm));
            script::follow(path.into(), move |step| {
                let view = view.clone();
                DispatchQueue::main().exec_async(move || {
                    let play = RcBlock::new(move || {
                        let mtm = MainThreadMarker::new().expect("the main queue's thread");
                        view.get(mtm).play(&step);
                    });
                    // By the run loop, for the reason that `quit_on` has.
                    // SAFETY: this is the main thread already.
                    unsafe {
                        NSRunLoop::currentRunLoop().performInModes_block(&common_modes(), &play)
                    };
                });
            });
        }
        if let Some(all) = &self.ivars().folders {
            self.folders_changed(all.all_taken());
        }
        // SAFETY: the delegate lives as long as the application, and the selector is its own.
        unsafe {
            NSNotificationCenter::defaultCenter().addObserver_selector_name_object(
                self,
                sel!(menuDidBeginTracking:),
                Some(NSMenuDidBeginTrackingNotification),
                None,
            );
        }
    }

    // The first run: the person's system is made.
    fn install(&self, template: Template) {
        self.make(
            "Setting up Thylacine on this Mac. This happens once.",
            move |home, told| home.install(&template, told),
            |this, made| match made {
                Ok(()) => this.open(),
                Err(e) => this.could_not_start(&e),
            },
        );
    }

    // The directory of a person's own systems, if the machine starts from one of them.
    fn home(&self) -> Option<Arc<Home>> {
        match &self.ivars().source {
            Source::Boot(boot) => boot.home.clone(),
            _ => None,
        }
    }

    // Make a system, or a version for one. A small window says how far it is, and `then` hears what became of it.
    fn make(
        &self,
        what: &str,
        how: impl FnOnce(&Home, &dyn Fn(u64, u64)) -> Result<(), String> + Send + 'static,
        then: impl FnOnce(&Delegate, Result<(), String>) + Send + 'static,
    ) {
        let mtm = self.mtm();
        let home = self.home().expect("only a person's own system is made");
        let (window, bar) = progress_window(mtm, what);
        window.makeKeyAndOrderFront(None);
        self.appear();
        let this = Arc::new(MainThreadBound::new((self.retain(), window, bar), mtm));
        let make = move || {
            let last = Cell::new(0);
            let made = how(&home, &|done, of| {
                let part = done * 100 / of.max(1);
                if last.replace(part) != part {
                    let this = this.clone();
                    DispatchQueue::main().exec_async(move || {
                        let mtm = MainThreadMarker::new().expect("the main queue's thread");
                        this.get(mtm).2.setDoubleValue(part as f64);
                    });
                }
            });
            DispatchQueue::main().exec_async(move || {
                let once = Cell::new(Some((then, made)));
                let done = RcBlock::new(move || {
                    let mtm = MainThreadMarker::new().expect("the main queue's thread");
                    let (this, window, _) = this.get(mtm);
                    window.close();
                    if let Some((then, made)) = once.take() {
                        then(this, made);
                    }
                });
                // By the run loop and not in the queue: an alert waits for a person, and the queue
                // brings nothing, a signal neither, while a block of its own runs.
                // SAFETY: this is the main thread already.
                unsafe { NSRunLoop::currentRunLoop().performBlock(&done) };
            });
        };
        std::thread::Builder::new()
            .name("make a system".into())
            .spawn(make)
            .expect("a thread for the making of a system");
    }

    // The system that runs, what it can be changed for, and what can be removed.
    fn fill_system_menu(&self) {
        let Some(home) = self.home() else { return };
        let mtm = self.mtm();
        let menu = &self.ivars().system_menu;
        menu.removeAllItems();
        let Ok(runs) = home.about() else { return };
        let add = |title: &str, action: Sel, n: u32| {
            let title = format!("{title}\u{2026}");
            let it = item(mtm, &title, action, "", NSEventModifierFlags::empty());
            it.setTag(n as isize);
            menu.addItem(&it);
        };
        // It cannot be chosen, only read: it has no action.
        let this = NSMenuItem::new(mtm);
        this.setTitle(&NSString::from_str(&format!("System of {}", told(&runs))));
        menu.addItem(&this);
        menu.addItem(&NSMenuItem::separatorItem(mtm));
        let (copy, mut others) = (home.before().map(|(n, _)| n), home.beside());
        others.retain(|(n, _)| Some(*n) != copy);
        if let (Some(_), Some(when)) = (copy, runs.updated) {
            let title = format!("Go Back to Before the Update of {}", date(when));
            add(&title, sel!(backToCopy:), 0);
        }
        let new = Template::in_bundle();
        if new.as_ref().is_ok_and(|new| home.is_older_than(new)) {
            add("Update to This Version's System", sel!(updateSystem:), 0);
        }
        for (n, about) in &others {
            let title = format!("Change to the System of {}", told(about));
            add(&title, sel!(otherSystem:), *n);
        }
        if new.is_ok() {
            add("Start With an Empty System", sel!(newSystem:), 0);
        }
        if copy.is_some() || !others.is_empty() {
            menu.addItem(&NSMenuItem::separatorItem(mtm));
        }
        if let Some(n) = copy {
            let title = format!(
                "Remove the Copy From Before the Update ({})",
                size(home.frees(n))
            );
            add(&title, sel!(removeSystem:), n);
        }
        for (n, about) in &others {
            let title = format!(
                "Remove the System of {} ({})",
                told(about),
                size(home.frees(*n))
            );
            add(&title, sel!(removeSystem:), *n);
        }
    }

    // Whether the person may be asked about their systems now: the machine runs or has stopped, and no other
    // question is up but the one about that.
    fn may_change(&self) -> bool {
        let iv = self.ivars();
        let Some(window) = self.open_window().filter(|_| iv.loading.borrow().is_none()) else {
            return false;
        };
        let runs = iv.running.borrow().is_some();
        iv.leaving.get() == Leaving::No
            && match runs {
                true => !iv.paused.get() && window.attachedSheet().is_none(),
                false => iv.sheet.borrow().is_some(),
            }
    }

    fn offer(&self, to: To) {
        let Some(home) = self.home().filter(|_| self.may_change()) else {
            return;
        };
        let first = match self.ivars().running.borrow().is_some() {
            true => "Thylacine shuts down first, as it does when you quit. ",
            false => "",
        };
        let stays =
            "The system you have now stays on this Mac as it is, with everything in it. You can \
             change back to it in the System menu.";
        // What would refuse the change is found out before a guest is shut down for it.
        let cannot = "Thylacine cannot change the system";
        let (what, why, yes) = match to {
            To::New => {
                let template = Template::in_bundle();
                let takes = match template.and_then(|t| home.room(&t).map(|()| home.takes(&t))) {
                    Ok(0) => String::new(),
                    Ok(bytes) => format!(" It takes {} of this Mac's disk.", size(bytes)),
                    Err(why) => return self.tell(cannot, &why),
                };
                (
                    "Start with an empty system?".to_string(),
                    format!(
                        "{first}{stays}\n\nThe new system asks for a name and a passphrase.{takes} A folder that \
                         you share is in both, so files can go across through one."
                    ),
                    "Start New System",
                )
            }
            To::Kept(n) => {
                let kept = home.beside().into_iter().find(|(k, _)| *k == n);
                let Some((_, about)) = kept else { return };
                if let Err(why) = home.whole(n) {
                    return self.tell(cannot, &why);
                }
                (
                    format!("Change to the system of {}?", told(&about)),
                    format!("{first}{stays}"),
                    "Change",
                )
            }
            To::Back => {
                let (Some((n, _)), Ok(runs)) = (home.before(), home.about()) else {
                    return;
                };
                if let Err(why) = home.whole(n) {
                    return self.tell(cannot, &why);
                }
                (
                    format!("Go back to before the update of {}?", date(runs.since())),
                    format!(
                        "{first}What has changed in your system since the update is not in it then. The system you \
                         have now stays on this Mac as it is, and you can change back to it in the System menu."
                    ),
                    "Go Back",
                )
            }
            To::Updated => {
                if let Err(why) = Template::in_bundle().and_then(|t| home.room(&t)) {
                    return self.tell(cannot, &why);
                }
                (
                    "Update your system to this version's?".to_string(),
                    format!(
                        "{first}Your files and settings stay in it. A copy of the system as it is now stays on this \
                         Mac, and you can go back to it in the System menu."
                    ),
                    "Update",
                )
            }
        };
        self.ask(
            &what,
            &why,
            (yes, move |this: &Delegate| this.change(to)),
            ("Cancel", Delegate::ask_about_none),
        );
    }

    // System `n` goes for good, if the person says so.
    fn offer_to_remove(&self, n: u32) {
        let Some(home) = self.home().filter(|_| self.may_change()) else {
            return;
        };
        let kept = home.beside().into_iter().find(|(k, _)| *k == n);
        let Some((_, about)) = kept else { return };
        let back = format!(
            "This gives {} back to this Mac's disk.",
            size(home.frees(n))
        );
        let (what, why) = match home.before().is_some_and(|(copy, _)| copy == n) {
            true => (
                "Remove the copy from before the update?".to_string(),
                format!(
                    "The system you have now stays as it is. You cannot go back to before its update any more.\n\n{back}"
                ),
            ),
            false => (
                format!("Remove the system of {}?", told(&about)),
                format!("Everything in it is deleted, and nothing brings it back.\n\n{back}"),
            ),
        };
        self.ask(
            &what,
            &why,
            ("Cancel", Delegate::ask_about_none),
            ("Remove", move |this: &Delegate| this.remove(n)),
        );
    }

    fn remove(&self, n: u32) {
        let Some(home) = self.home() else { return };
        match home.remove(n) {
            Ok(()) => {
                eprintln!("thylacine-mac: a system that was kept is removed");
                self.ask_about_none();
            }
            Err(why) => {
                eprintln!("thylacine-mac: a system that was kept is not removed: {why}");
                self.tell("Thylacine could not remove the system", &why);
            }
        }
    }

    // Another system, once the guest that runs has shut down.
    fn change(&self, to: To) {
        let iv = self.ivars();
        // It may have stopped, or be paused, since the question came up.
        if iv.running.borrow().is_none() {
            return self.change_now(to);
        }
        iv.leaving.set(Leaving::Changing(to));
        self.ask_to_shut_down();
    }

    // The machine is not there any more.
    fn change_now(&self, to: To) {
        let iv = self.ivars();
        iv.leaving.set(Leaving::Changing(to));
        if let Some(timer) = iv.looks.take() {
            timer.invalidate();
        }
        self.take_back();
        let home = self.home().expect("the systems are in it");
        match to {
            To::Kept(n) => self.changed(home.take(n)),
            To::Back => self.changed(home.go_back(Template::in_bundle().ok().as_ref())),
            // As one that this app has brought since the last start.
            To::Updated => {
                self.changed(Template::in_bundle().and_then(|new| home.accept(&new)));
            }
            To::New => self.make(
                "Setting up the new system.",
                |home, told| {
                    let n = home.add(&Template::in_bundle()?, told)?;
                    home.take(n)
                },
                Delegate::changed,
            ),
        }
    }

    fn changed(&self, done: Result<(), String>) {
        let iv = self.ivars();
        let to = iv.leaving.replace(Leaving::No);
        if let Some(window) = iv.window.get() {
            window.setTitle(&NSString::from_str(view::TITLE));
            window.makeKeyAndOrderFront(None);
        }
        match done {
            Ok(()) => {
                if to != Leaving::Changing(To::Updated) {
                    eprintln!("thylacine-mac: another system starts");
                }
                self.restart();
            }
            Err(why) => {
                eprintln!("thylacine-mac: the system is not changed: {why}");
                let why = format!("{why}\n\nThe system you had is as it was.");
                self.none_runs("Thylacine could not change the system", &why);
            }
        }
    }

    fn choose_folder(&self) {
        let Some(window) = self.ivars().window.get() else {
            return;
        };
        // The sheet takes the keys, and a captured pointer would be held over it.
        self.let_go();
        let panel = NSOpenPanel::openPanel(self.mtm());
        panel.setCanChooseDirectories(true);
        panel.setCanChooseFiles(false);
        panel.setAllowsMultipleSelection(false);
        panel.setMessage(Some(&NSString::from_str(
            "Thylacine will be able to read and change what is in the folder. It appears in /mnt/mac/folders.",
        )));
        panel.setPrompt(Some(&NSString::from_str("Share")));
        let (this, chosen) = (self.retain(), panel.clone());
        let answer = RcBlock::new(move |button: NSModalResponse| {
            let path = chosen.URL().and_then(|u| u.path());
            let (true, Some(path)) = (button == NSModalResponseOK, path) else {
                return;
            };
            if let Some(all) = &this.ivars().folders {
                this.folders_changed(all.share(Path::new(&path.to_string())));
            }
        });
        panel.beginSheetModalForWindow_completionHandler(window, &answer);
    }

    // The folder an item of the menu is about.
    fn with_folder(
        &self,
        item: &NSMenuItem,
        act: impl FnOnce(&Folders, &Share) -> Result<(), String>,
    ) {
        let name = item
            .representedObject()
            .and_then(|o| o.downcast::<NSString>().ok())
            .map(|s| s.to_string());
        let (Some(name), Some(all)) = (name, &self.ivars().folders) else {
            return;
        };
        if let Some(s) = all.list().iter().find(|s| s.name == name) {
            self.folders_changed(act(all, s));
        }
    }

    fn folders_changed(&self, done: Result<(), String>) {
        self.fill_folder_menu();
        if let Err(why) = done {
            self.not_kept("Sharing a folder", &why);
        }
    }

    // A choice of the menu's that could not be made or kept as it was meant.
    fn not_kept(&self, what: &str, why: &str) {
        eprintln!("thylacine-mac: {why}");
        if let (true, Some(window)) = (self.has_a_person(), self.ivars().window.get()) {
            let alert = alert(self.mtm(), what, why);
            alert.addButtonWithTitle(&NSString::from_str("OK"));
            alert.beginSheetModalForWindow_completionHandler(window, None);
        }
    }

    fn fill_folder_menu(&self) {
        let mtm = self.mtm();
        let menu = &self.ivars().folder_menu;
        menu.removeAllItems();
        let none = NSEventModifierFlags::empty();
        menu.addItem(&item(
            mtm,
            "Share a Folder\u{2026}",
            sel!(shareFolder:),
            "",
            none,
        ));
        let list = self.ivars().folders.as_ref().map(Folders::list);
        for (i, s) in list.unwrap_or_default().iter().enumerate() {
            if i == 0 {
                menu.addItem(&NSMenuItem::separatorItem(mtm));
            }
            let sub = NSMenu::new(mtm);
            let read_only = item(mtm, "Read Only", sel!(toggleReadOnly:), "", none);
            read_only.setState(match s.read_only {
                true => NSControlStateValueOn,
                false => NSControlStateValueOff,
            });
            let stop = item(mtm, "Stop Sharing", sel!(stopSharing:), "", none);
            let name = NSString::from_str(&s.name);
            for it in [&read_only, &stop] {
                // SAFETY: a string, which is what with_folder takes it for.
                unsafe { it.setRepresentedObject(Some(&name)) };
                sub.addItem(it);
            }
            let top = NSMenuItem::new(mtm);
            top.setTitle(&name);
            top.setToolTip(Some(&NSString::from_str(&s.path.to_string_lossy())));
            top.setSubmenu(Some(&sub));
            menu.addItem(&top);
        }
    }

    // In the Dock, with a menu, and in front if that is wanted.
    fn appear(&self) {
        let mtm = self.mtm();
        let app = NSApplication::sharedApplication(mtm);
        let bar = self.ivars().bar.get_or_init(|| {
            let bar = menu(mtm);
            // A test's run, which ends by itself or has keys of its own, neither looks for one nor leaves
            // Sparkle's settings behind.
            let a_tests = match &self.ivars().source {
                Source::Boot(boot) => matches!(boot.keys, Some(Keys::In(_))),
                _ => false,
            };
            let stays = self.has_a_person() && self.ivars().opts.exit_after.is_none() && !a_tests;
            let updates = stays.then(|| {
                let this = self.retain();
                Updates::start(mtm, Box::new(move || this.update_changed()))
            });
            let updates = updates.flatten();
            if let Some(updates) = updates {
                if let Some(first) = bar.itemAtIndex(0).and_then(|top| top.submenu()) {
                    first.insertItem_atIndex(&updates.item(mtm), 0);
                    first.insertItem_atIndex(&NSMenuItem::separatorItem(mtm), 1);
                }
                self.ivars().updates.set(updates).ok();
            }
            if self.ivars().folders.is_some() {
                self.fill_folder_menu();
                let top = NSMenuItem::new(mtm);
                top.setSubmenu(Some(&self.ivars().folder_menu));
                bar.insertItem_atIndex(&top, 1);
            }
            if self.home().is_some() {
                let top = NSMenuItem::new(mtm);
                self.fill_system_menu();
                let menu = &self.ivars().system_menu;
                menu.setDelegate(Some(ProtocolObject::from_ref(self)));
                top.setSubmenu(Some(menu));
                bar.insertItem_atIndex(&top, bar.numberOfItems() - 1);
            }
            bar
        });
        app.setMainMenu(Some(bar));
        app.setActivationPolicy(NSApplicationActivationPolicy::Regular);
        if self.ivars().activate {
            #[allow(deprecated)]
            app.activateIgnoringOtherApps(true);
        }
    }

    fn could_not_start(&self, why: &str) -> ! {
        eprintln!("thylacine-mac: {why}");
        self.tidy();
        while self.has_a_person() {
            // Said by an app that may have no window yet, and nothing in the Dock.
            self.appear();
            let alert = alert(self.mtm(), "Thylacine could not start", why);
            alert.addButtonWithTitle(&NSString::from_str("Quit"));
            // A version that never starts is brought up to date from here or not at all: nothing else takes a
            // click while this is up.
            let updates = self.ivars().updates.get();
            if updates.is_some() {
                alert.addButtonWithTitle(&NSString::from_str("Check for Updates\u{2026}"));
            }
            if let Some(title) = self.ivars().answers.borrow_mut().pop_front() {
                press(&alert, &title);
            }
            match (alert.runModal() - NSAlertFirstButtonReturn, updates) {
                (1, Some(updates)) => updates.look(self.mtm()),
                _ => break,
            }
        }
        std::process::exit(1)
    }

    // Whether somebody is there to answer a question. A test's run ends by itself, and has the
    // answers it was given; what is attached to another's machine is a developer's. Both are told
    // on the standard error.
    fn has_a_person(&self) -> bool {
        let iv = self.ivars();
        !matches!(iv.source, Source::Attach(_))
            && (iv.opts.exit_after.is_none() || !iv.answers.borrow().is_empty())
    }

    // The machine starts, if it is this app's, and `then` hears of its display. What this app has that is newer than
    // the person's system goes into that first, unless a machine waits that was put away: with another version it
    // could not go on.
    fn go(&self, then: Shows) {
        self.ivars().not_updated.take();
        let started = match &self.ivars().source {
            Source::Attach(path) => {
                display::connect(Qemu::At(path.clone())).map_err(|e| e.to_string())
            }
            Source::Refused(why) => Err(why.clone()),
            Source::Boot(boot) => match self.ready(boot) {
                Ok(ready) => match boot.due().filter(|_| ready.waiting.is_none()) {
                    Some(new) => return self.update(new, then),
                    None => self.start(boot, ready),
                },
                Err(why) => Err(why),
            },
        };
        then(self, started)
    }

    // This app's version goes into the person's system, which starts with it, or as it was if that does not work.
    fn update(&self, new: Template, then: Shows) {
        eprintln!("thylacine-mac: the system is brought up to date");
        self.make(
            "Updating Thylacine on this Mac.",
            move |home, told| home.update(&new, told),
            move |this, made| {
                let Source::Boot(boot) = &this.ivars().source else {
                    return;
                };
                if let Err(why) = &made {
                    eprintln!("thylacine-mac: the system keeps the version it has: {why}");
                    this.ivars().not_updated.replace(Some(why.clone()));
                }
                let started = this.ready(boot).and_then(|ready| this.start(boot, ready));
                let started = started.map_err(|e| match made {
                    Ok(()) => e,
                    Err(why) => format!("{e}\n\nThe update did not work either: {why}"),
                });
                then(this, started)
            },
        );
    }

    fn ready(&self, boot: &Boot) -> Result<Ready, String> {
        // Before the helper runs: an app that is brought up to date meanwhile has another one.
        let mut build = boot.place().map(|_| helper::build());
        let waiting = match (boot.place(), &mut build) {
            (Some(place), Some(build)) => self.waits(boot, &place, build)?,
            _ => boot.free().map(|_| None)?,
        };
        if let Some(Err(why)) = &build {
            eprintln!("thylacine-mac: which helper this is: {why}");
        }
        Ok(Ready { waiting, build })
    }

    fn start(&self, boot: &Boot, ready: Ready) -> Result<Display, String> {
        let iv = self.ivars();
        let number = iv.starts.get() + 1;
        iv.starts.set(number);
        let Ready { waiting, build } = ready;
        if let Some(home) = &boot.home {
            if waiting.is_none() && self.goes_back(home)? {
                home.go_back(Template::in_bundle().ok().as_ref())?;
                eprintln!("thylacine-mac: another system starts");
            }
            home.starts()?;
        }
        let machine = boot.machine()?;
        let system = machine.guest.system.as_deref().map(Mark::of).transpose();
        let system = system.map_err(|e| format!("the disk with the system's files: {e}"))?;
        let mut argv = machine.argv();
        if waiting.is_some() {
            argv.extend(["-incoming", "defer"].map(String::from));
        }

        let pair = || UnixStream::pair().map_err(|e| format!("a socket for the machine: {e}"));
        let (display, its_display) = pair()?;
        let (monitor, its_monitor) = pair()?;
        let (console, its_console) = pair()?;
        let (said, its_words) = pair()?;
        let this = Arc::new(MainThreadBound::new(self.retain(), self.mtm()));
        let logs = boot.logs.get_or_init(|| Logs::open(&boot.log_dir));
        let keep = |name: &str, source: UnixStream, hears: Box<dyn FnMut(&[u8]) + Send>| {
            Record::keep(name, source, &logs.path(name), hears)
                .map_err(|e| format!("a reader for the {name}: {e}"))
        };
        let (that, mut asks) = (this.clone(), asks::Listener::default());
        let offers = move |said: &[u8]| {
            if asks.hears(said) {
                let this = that.clone();
                DispatchQueue::main().exec_async(move || {
                    let mtm = MainThreadMarker::new().expect("the main queue's thread");
                    this.get(mtm).asks_for_a_name(number);
                });
            }
        };
        // The console's is read for as long as the machine runs, whoever looks at it.
        let guests = keep("console", console, Box::new(offers))?;
        let said = keep("machine", said, Box::new(|_| ()))?;

        let surfaces = Arc::new(Surfaces::default());
        let that = this.clone();
        let paused = Box::new(move |why: &str| {
            let (this, why) = (that.clone(), why.to_string());
            DispatchQueue::main().exec_async(move || {
                let mtm = MainThreadMarker::new().expect("the main queue's thread");
                this.get(mtm).machine_paused(number, &why);
            });
        });
        let helper = Helper::start(
            &argv,
            &[
                ("display", its_display.into()),
                ("monitor", its_monitor.into()),
                ("console", its_console.into()),
            ],
            its_words.into(),
            surfaces.clone(),
            move || {
                let this = this.clone();
                DispatchQueue::main().exec_async(move || {
                    let mtm = MainThreadMarker::new().expect("the main queue's thread");
                    this.get(mtm).machine_ended(number);
                });
            },
        )?;
        // QEMU's own words tell what its silence does not: a file it could not open, an option it
        // does not have.
        let ours = Qemu::Ours {
            monitor,
            display,
            surfaces,
            paused,
        };
        let shown = display::connect(ours)
            .map_err(|e| and_last(&format!("{e}."), said.last_words(LAST_LINE)))?;
        guests.came_up();
        said.came_up();
        iv.paused.set(false);
        iv.waiting.replace(waiting);
        iv.running.replace(Some(Running {
            number,
            helper,
            build,
            system,
            said,
            console: guests,
            _awake: Awake::new(),
        }));
        Ok(shown)
    }

    // The machine that was put away when the window was closed, if there is one and it can go on. One
    // that never can is thrown away: the guest starts anew, and changes the disk that it belongs to. One that
    // the Mac does not give out now is asked about, and nothing starts before the answer.
    fn waits(
        &self,
        boot: &Boot,
        place: &Place,
        helper: &mut Result<String, String>,
    ) -> Result<Option<(Loading, UnixStream)>, String> {
        let anew = &self.ivars().anew;
        let mut failed = self.ivars().failed.take();
        loop {
            let now = helper
                .as_ref()
                .map_err(Clone::clone)
                .and_then(|helper| boot.is_there().and_then(|()| boot.belongs(helper)));
            let found = match place.waits() {
                Ok(true) => match (failed.take(), &now) {
                    (Some(why), _) => Err(No::Now(why)),
                    (None, Ok(now)) => place.load(now),
                    (None, Err(why)) => Err(No::Now(why.clone())),
                },
                Ok(false) => {
                    if anew.borrow().is_none() {
                        anew.replace(place.lost().inspect(|why| {
                            eprintln!("thylacine-mac: no machine waits that was put away: {why}")
                        }));
                    }
                    return Ok(None);
                }
                Err(e) => Err(No::Now(e.to_string())),
            };
            // Not where a file is gone that no start could do without.
            let could_start = now.is_ok() || (helper.is_ok() && boot.mends());
            match found {
                Ok(it) => return Ok(Some(it)),
                Err(No::Never(why)) => self.throw_away(place, Some(&why))?,
                Err(No::Now(why)) if self.starts_all_the_same(&why, could_start)? => {
                    self.throw_away(place, None)?
                }
                // Everything is looked at again.
                Err(No::Now(_)) if helper.is_err() => *helper = helper::build(),
                Err(No::Now(_)) => {}
            }
        }
    }

    // What the window's closing saved cannot be read now. Whether the person wants to go on without it: if
    // not, it is tried again. Where a start from the beginning would have to do without the same file, it is no way.
    fn starts_all_the_same(&self, why: &str, could_start: bool) -> Result<bool, String> {
        eprintln!("thylacine-mac: the machine that was put away cannot be read now: {why}");
        if !self.has_a_person() {
            return Err(format!(
                "What was saved when the window was closed cannot be read now: {why}"
            ));
        }
        let what = "Thylacine cannot go on from where it was now";
        let then = match could_start {
            true => {
                "If you start from the beginning, your files are there as they were last written to the disk, \
                 and what was open and not saved is lost."
            }
            false => "Without that, Thylacine cannot start from the beginning either.",
        };
        let why = format!(
            "It was saved as it was when you closed its window, and it cannot be read now: {why}.\n\n\
             It stays saved if you try again or quit. {then}"
        );
        let ways = &["Try Again", "Quit", "Start From the Beginning"][..2 + could_start as usize];
        match self.ask_first(what, &why, ways) {
            0 => Ok(false),
            2 => Ok(true),
            _ => Err(self.quits()),
        }
    }

    // No machine has asked for a name since the system was updated, and one has started. Whether the person goes
    // back to the system from before that.
    fn goes_back(&self, home: &Home) -> Result<bool, String> {
        // One that does not say what it is does not start, and why is told then.
        let Ok(about) = home.about() else {
            return Ok(false);
        };
        let (Offered::No, Some(when), Some(_)) = (about.offered, about.updated, home.before())
        else {
            return Ok(false);
        };
        eprintln!("thylacine-mac: the system has not asked for a name since it was updated");
        if !self.has_a_person() {
            return Ok(false);
        }
        let why = format!(
            "It was updated on {}, and has not come so far since that it asks for a name. A copy of your system \
             from before the update is on this Mac.\n\n\
             If you go back, the updated system stays on this Mac too, with what has changed in it.",
            date(when)
        );
        let ways = &["Go Back", "Try Again", "Quit"];
        match self.ask_first("Thylacine has not started since its update", &why, ways) {
            0 => Ok(true),
            1 => Ok(false),
            _ => Err(self.quits()),
        }
    }

    // A question before there is a machine, and perhaps a window. Nothing goes on until it is answered. Which of
    // the ways it is; any other number is a Quit that came from elsewhere.
    fn ask_first(&self, what: &str, why: &str, ways: &[&str]) -> isize {
        self.appear();
        let alert = alert(self.mtm(), what, why);
        for title in ways {
            alert.addButtonWithTitle(&NSString::from_str(title));
        }
        eprintln!(
            "thylacine-mac: the person is asked: {what}: {}",
            ways.join(", ")
        );
        if let Some(title) = self.ivars().answers.borrow_mut().pop_front() {
            press(&alert, &title);
        }
        alert.runModal() - NSAlertFirstButtonReturn
    }

    // Its Quit, and what is said of a machine that does not start for it.
    fn quits(&self) -> String {
        self.quit();
        "Thylacine was told to quit.".into()
    }

    // `why` is told the person once the guest runs, in this run of the app or the next.
    fn throw_away(&self, place: &Place, why: Option<&str>) -> Result<(), String> {
        if let Some(why) = why {
            eprintln!("thylacine-mac: the machine that was put away cannot go on: {why}");
            self.ivars().anew.replace(Some(why.into()));
        }
        match place.throw_away(why) {
            Ok(_) => Ok(()),
            Err(e) => Err(cannot_throw_away(&e)),
        }
    }

    // The machine runs from here on. One that was put away gets its memory first.
    fn begin(&self) {
        let iv = self.ivars();
        let (Some(view), Source::Boot(boot)) = (iv.view.get(), &iv.source) else {
            return;
        };
        self.name_window();
        if let Some((loading, way)) = iv.waiting.take() {
            iv.loading.replace(Some(loading));
            eprintln!("thylacine-mac: the machine that was put away is read");
            let told = self.hears(Delegate::taken_out);
            view.take_out(Memory { way, told });
            return self.wait_for_memory();
        }
        // Nothing waits, by now. It is seen to once more, for the guest changes the disks from here on.
        let free = match boot.free() {
            Ok(free) => free,
            Err(why) => {
                self.end_machine();
                return self.none_runs("Thylacine could not start", &why);
            }
        };
        iv.line.take();
        view.run_machine(free);
        let place = boot.place().inspect(|place| place.forget_old_keys());
        let anew = place.filter(|_| self.has_a_person());
        let anew = anew.and_then(|place| Some((place, iv.anew.take()?)));
        let not_updated = iv.not_updated.take();
        let why = anew.as_ref().map(|(_, why)| why.as_str());
        if let Some((what, why)) = view::began(why, not_updated.as_deref()) {
            self.tell(what, &why);
        }
        if let Some((place, _)) = anew {
            place.told();
        }
    }

    // While a version that was just put into the system has not asked for a name yet, the window's title says so.
    fn name_window(&self) {
        let Some(window) = self.ivars().window.get() else {
            return;
        };
        let about = self.home().and_then(|home| home.about().ok());
        let new = about.is_some_and(|a| a.updated.is_some() && a.offered != Offered::Yes);
        let titles = [view::TITLE, view::UPDATED_TITLE];
        // One that says something else stays.
        if titles.contains(&&*window.title().to_string()) {
            window.setTitle(&NSString::from_str(titles[new as usize]));
        }
    }

    // The guest of that machine asks a person for something: the version it started with is a good one.
    fn asks_for_a_name(&self, number: u64) {
        let Some(home) = self.home().filter(|_| self.number() == Some(number)) else {
            return;
        };
        eprintln!("thylacine-mac: the guest asks for a name");
        if let Err(why) = home.has_offered() {
            eprintln!("thylacine-mac: that it does is not written down: {why}");
        }
        self.name_window();
    }

    // What is said on the input's thread of the memory of the machine that is there now, on this one.
    fn hears(&self, then: fn(&Delegate, u64, Result<(), QmpError>)) -> Told {
        let number = self.ivars().starts.get();
        let this = MainThreadBound::new(self.retain(), self.mtm());
        Box::new(move |done| {
            DispatchQueue::main().exec_async(move || {
                let mtm = MainThreadMarker::new().expect("the main queue's thread");
                then(this.get(mtm), number, done);
            });
        })
    }

    // The machine has the memory of the one that was put away, or QEMU says why not.
    fn taken_out(&self, number: u64, done: Result<(), QmpError>) {
        let iv = self.ivars();
        if self.number() != Some(number) {
            return;
        }
        let (Some(loading), Some(view)) = (iv.loading.take(), iv.view.get()) else {
            return;
        };
        // The question of one that takes long, and the look at it.
        if self.asks(STILL_READ) {
            self.take_back();
        }
        if let Some(timer) = iv.looks.take() {
            timer.invalidate();
        }
        let used = match done {
            Ok(()) => loading.used(),
            Err(why) => {
                // It lets go of the other end, if it has not yet.
                self.end_machine();
                Err(loading.failed(why.refused()))
            }
        };
        match used {
            Ok((n, free)) => {
                eprintln!(
                    "thylacine-mac: the machine that was put away goes on: {} MB",
                    n / 1_000_000
                );
                iv.line.take();
                view.run_machine(free);
                self.forget_old_keys();
                // A Quit that came before it could hear one.
                if iv.leaving.get().waits() {
                    self.press_power();
                }
            }
            Err(why) => self.not_taken(why),
        }
    }

    // The machine that was to go on does not. If what was put away is as good as before, the person is asked as
    // when it could not be read at all, and a Quit that waits has its answer.
    fn not_taken(&self, why: No) {
        // Whatever is asked now is about the machine that was read.
        self.take_back();
        let why = match why {
            No::Never(why) => return self.starts_anew(Some(&why)),
            No::Now(why) => why,
        };
        let iv = self.ivars();
        self.end_machine();
        match iv.leaving.get().then() {
            Then::Ends => self.leave(),
            Then::Changes(to) => self.change_now(to),
            Then::Asks => {
                iv.failed.replace(Some(why));
                self.restart()
            }
        }
    }

    fn forget_old_keys(&self) {
        if let Source::Boot(boot) = &self.ivars().source {
            if let Some(place) = boot.place() {
                place.forget_old_keys();
            }
        }
    }

    // The machine that was put away does not go on. The guest starts on the disk that it left, as after a
    // power cut. `why` is told, unless the person wants it so.
    fn starts_anew(&self, why: Option<&str>) {
        let iv = self.ivars();
        self.end_machine();
        let Source::Boot(boot) = &iv.source else {
            return;
        };
        let gone = boot.place().map_or(Ok(()), |p| self.throw_away(&p, why));
        match (iv.leaving.get().then(), gone) {
            (Then::Ends, _) => self.leave(),
            (_, Err(e)) => {
                iv.leaving.set(Leaving::No);
                self.none_runs("Thylacine could not start", &e)
            }
            (Then::Changes(to), _) => self.change_now(to),
            (Then::Asks, _) => self.restart(),
        }
    }

    fn wait_for_memory(&self) {
        let this = self.retain();
        let late = RcBlock::new(move |_: NonNull<NSTimer>| this.memory_is_late());
        self.look_in(GUEST_LEAVES.as_secs_f64(), false, &late);
    }

    // A machine is taken out in a second or two. One that never comes to an end would be there again at
    // each start.
    fn memory_is_late(&self) {
        if self.ivars().loading.borrow().is_none() {
            return;
        }
        eprintln!("thylacine-mac: the machine that was put away is not read yet");
        if !self.has_a_person() {
            self.ivars().loading.take();
            return self.not_taken(No::Now("it was not read to its end".into()));
        }
        self.ask(
            STILL_READ,
            "It was saved as it was when you closed its window. If you start from the beginning, your files are \
             there as they were last written to the disk, and what was open and not saved is lost.",
            ("Keep Waiting", Delegate::wait_for_memory),
            ("Start From the Beginning", |this: &Delegate| {
                if this.ivars().loading.take().is_some() {
                    this.starts_anew(None);
                }
            }),
        );
    }

    // The window is closed: what the machine has in memory goes to the disk, and the app ends. A machine
    // that draws by OpenGL cannot be put away so, and waits in this Mac's memory. False: there is none
    // that can wait, or another version of the app would find it.
    fn put_away(&self) -> bool {
        let iv = self.ivars();
        let (Some(view), Some(window), Source::Boot(boot)) =
            (iv.view.get(), self.open_window(), &iv.source)
        else {
            return false;
        };
        let known = iv.running.borrow().as_ref().and_then(|r| r.build.clone());
        let now = Now {
            leaving: iv.leaving.get() != Leaving::No,
            update: self.waits_for_update(),
            reads: iv.loading.borrow().is_some(),
            runs: known.is_some() && !iv.paused.get(),
            asked: window.attachedSheet().is_some(),
            gl: boot.machine.gl,
        };
        let closing = now.closing();
        match closing {
            Closing::Quit => return false,
            Closing::Ask => return self.ask_for_update(),
            Closing::StaysSaved => {
                eprintln!("thylacine-mac: the machine that was put away stays so");
                iv.loading.take();
                self.end_machine();
                return false;
            }
            Closing::InMemory | Closing::ToDisk => {}
        }
        // What the guest holds, and a captured pointer.
        view.part();
        if closing == Closing::InMemory {
            eprintln!("thylacine-mac: the window is closed: the machine waits in memory");
            view.stop_machine();
            iv.closed.set(true);
            window.close();
            return true;
        }
        let (Some(place), Some(known)) = (boot.place(), known) else {
            return false;
        };
        if let Err(why) = known {
            self.stays_open(&why);
            return true;
        }
        eprintln!("thylacine-mac: the window is closed: the machine is put away");
        match place.save() {
            Ok((mut saving, way)) => {
                let over = saving.over();
                iv.saving.replace(Some(saving));
                iv.leaving.set(Leaving::Saving { quit: false });
                iv.closed.set(true);
                window.close();
                let hears = self.hears(Delegate::is_out);
                let told = Box::new(move |done: Result<(), QmpError>| {
                    // The machine stands still, and so may the input's thread. This one has to answer a
                    // person while a slow disk takes the last of it.
                    if let (Ok(()), Some(over)) = (&done, over) {
                        over.recv().ok();
                    }
                    hears(done);
                });
                view.put_away(Memory { way, told });
                self.wait_for_state();
            }
            Err(e) => self.stays_open(&e.to_string()),
        }
        true
    }

    fn waits_for_update(&self) -> bool {
        self.ivars().updates.get().is_some_and(Updates::wait)
    }

    // Another version waits for the app's end now, or does not any more. A question that says otherwise goes.
    fn update_changed(&self) {
        if self.asks(NOT_SAVED) && !self.waits_for_update() {
            self.take_back();
        } else if self.asks(STILL_READ) && self.ivars().leaving.get().waits() {
            self.take_back();
            self.guest_stays();
        }
    }

    // The window is closed while another version waits for the app's end. That one could not go on from here, and
    // whoever closes the window counts on it. False: nobody is there to ask.
    fn ask_for_update(&self) -> bool {
        if !self.has_a_person() {
            return false;
        }
        self.ask(
            NOT_SAVED,
            "A newer version takes this one's place as soon as this one ends, and it starts the system from the \
             beginning. So Thylacine shuts down instead of being saved, and what is open and not saved is lost.",
            ("Shut Down", Delegate::quit),
            ("Cancel", |_: &Delegate| {}),
        );
        true
    }

    // The machine's memory is out, or QEMU says why not, and runs it on.
    fn is_out(&self, number: u64, done: Result<(), QmpError>) {
        let iv = self.ivars();
        let (Some(view), Source::Boot(boot)) = (iv.view.get(), &iv.source) else {
            return;
        };
        // The end of its process comes too (`machine_ended`), and it is told there.
        if self.number() != Some(number) || done.as_ref().is_err_and(QmpError::is_gone) {
            return;
        }
        let of_running = |r: &Running| Some((r.build.clone()?, r.system.clone()));
        let running = iv.running.borrow().as_ref().and_then(of_running);
        let (Some(mut saving), Some((Ok(build), system))) = (iv.saving.take(), running) else {
            return;
        };
        let belongs = || boot.belongs(&build)?.of_one_with(system.as_ref());
        let window = self.place_of_window();
        let out = done.is_ok();
        // One that has come since the window was closed: Sparkle goes on with what it does.
        let update = self.waits_for_update();
        let whole = done.map_err(|e| e.to_string()).and_then(|()| {
            if update {
                return Err("a newer version waits, which could not go on with it".into());
            }
            let now = belongs()?;
            saving.whole(&now, &window).map_err(|e| e.to_string())
        });
        if let Err(why) = whole {
            let (files, free) = saving.give_up();
            // QEMU was done with it, and the disk was not.
            if out {
                view.run_machine(free);
            }
            self.forget_old_keys();
            return self.stays_open(&files.unwrap_or(why));
        }
        let Some(ended) = self.end_machine() else {
            return;
        };
        match saving.keep(ended, belongs()) {
            Ok(n) => {
                eprintln!(
                    "thylacine-mac: the machine is put away: {} MB",
                    n / 1_000_000
                );
                self.leave();
            }
            Err(why) => self.is_lost(&why),
        }
    }

    // The machine was to be put away, and is gone with what it had in memory. The reason is on the disk: with a
    // Quit that waits, the next start tells of it.
    fn is_lost(&self, why: &str) {
        let iv = self.ivars();
        eprintln!("thylacine-mac: the machine could not be put away, and is gone: {why}");
        self.window_back();
        if iv.leaving.get().then() == Then::Ends {
            return self.leave();
        }
        iv.leaving.set(Leaving::No);
        self.none_runs("Thylacine could not be saved", why);
        self.told();
    }

    // The person knows of the machine that was put away, or was to be, and is not there.
    fn told(&self) {
        if let Source::Boot(boot) = &self.ivars().source {
            if let Some(place) = boot.place() {
                place.told();
            }
        }
    }

    // The machine could not be put away, and runs on.
    fn stays_open(&self, why: &str) {
        let iv = self.ivars();
        eprintln!("thylacine-mac: the machine is not put away: {why}");
        let quit = iv.leaving.replace(Leaving::No) == (Leaving::Saving { quit: true });
        if let Some(timer) = iv.looks.take() {
            timer.invalidate();
        }
        self.window_back();
        if quit {
            // It is the Quit that waits now, and there is a guest to ask unless its disk is full.
            iv.leaving.set(Leaving::Asked);
            return match iv.paused.get() {
                true => self.leave(),
                false => {
                    self.take_back();
                    self.ask_to_shut_down()
                }
            };
        }
        // A disk that is full is asked about now.
        if iv.paused.get() {
            return self.ask_about_pause();
        }
        if self.waits_for_update() && self.ask_for_update() {
            return;
        }
        self.tell(
            "Thylacine could not be saved",
            &format!(
                "Closing the window saves Thylacine as it is, for the next time. That did not work: {why}.\n\n\
                 It is still running, as you left it. If you quit, it shuts down."
            ),
        );
    }

    // The window is there again, if it was closed.
    fn window_back(&self) {
        if self.ivars().closed.replace(false) {
            if let Some(window) = self.ivars().window.get() {
                window.makeKeyAndOrderFront(None);
            }
        }
    }

    // The same, and with it a machine that waits in memory.
    fn wake(&self) {
        let iv = self.ivars();
        if !iv.closed.get() || iv.leaving.get() != Leaving::No {
            return;
        }
        self.window_back();
        if let Some(view) = iv.view.get() {
            eprintln!("thylacine-mac: the machine that waited in memory goes on");
            view.continue_machine();
        }
    }

    fn open_window(&self) -> Option<&Retained<NSWindow>> {
        let iv = self.ivars();
        iv.window.get().filter(|_| !iv.closed.get())
    }

    // Where the window is, in AppKit's own words. One that fills the screen says nothing of where it
    // would be without.
    fn place_of_window(&self) -> String {
        let window = self.ivars().window.get();
        window
            .filter(|w| !w.styleMask().contains(NSWindowStyleMask::FullScreen))
            .map(|w| w.stringWithSavedFrame().to_string())
            .unwrap_or_default()
    }

    // The machine that is there now.
    fn number(&self) -> Option<u64> {
        self.ivars().running.borrow().as_ref().map(|r| r.number)
    }

    // The machine ends, if there is one, as if its power were cut. QEMU is waited for, so that what it
    // has not written yet is written.
    fn end_machine(&self) -> Option<Ended> {
        let iv = self.ivars();
        let (run, view) = (iv.running.take()?, iv.view.get()?);
        view.halt_machine();
        Some(run.helper.end())
    }

    // A signal that ends a program: a Quit, and the second one does not wait for the guest any more. A
    // timed run leaves its picture and its figures, as at its deadline.
    fn asked_to_quit(&self) {
        if matches!(
            self.ivars().leaving.get(),
            Leaving::Asked | Leaving::Saving { quit: true }
        ) {
            eprintln!("thylacine-mac: told to end again: the machine's power is cut");
            return self.leave();
        }
        if let (Some(view), true) = (
            self.ivars().view.get(),
            self.ivars().opts.exit_after.is_some(),
        ) {
            view.finish();
        }
        NSApplication::sharedApplication(self.mtm()).terminate(None);
    }

    // Press the machine's power button, if it is this app's and its guest runs. The app then stays until
    // the machine has ended or nobody wants to wait for it any more. A timed run at its end does not wait.
    fn ask_guest(&self) -> bool {
        let iv = self.ivars();
        let Some(view) = iv.view.get() else {
            return false;
        };
        let there = iv.running.borrow().is_some();
        if iv.leaving.get() == Leaving::Over || !there || view.overdue() {
            return false;
        }
        // One that is being put away has its state on the disk in a moment, and the Quit has its end. That it
        // may have stopped for a full disk as well is asked about when it cannot be put away.
        if let Leaving::Saving { .. } = iv.leaving.get() {
            iv.leaving.set(Leaving::Saving { quit: true });
            return true;
        }
        if iv.paused.get() {
            return false;
        }
        self.wake();
        // Whether to go on without what is being read is no question any more.
        if iv.loading.borrow().is_some() {
            self.take_back();
        }
        // One that shuts down for another system does it for the Quit now, and the system stays.
        let before = iv.leaving.replace(Leaving::Asked);
        if let Leaving::Changing(_) = before {
            eprintln!("thylacine-mac: a Quit comes before the other system");
        }
        if !before.waits() {
            self.ask_to_shut_down();
        }
        true
    }

    fn ask_to_shut_down(&self) {
        let iv = self.ivars();
        // The keys of the Quit itself, which the guest saw go down, and a captured pointer.
        if let Some(view) = iv.view.get() {
            view.part();
        }
        eprintln!("thylacine-mac: the guest is asked to shut down");
        if let Some(window) = iv.window.get() {
            window.setTitle(&NSString::from_str(view::LEAVING_TITLE));
        }
        self.press_power();
    }

    // A guest that is shutting down takes no notice of another press. One that has said what the next press
    // does is not pressed before the person has read that.
    fn press_power(&self) {
        let iv = self.ivars();
        if let Some(run) = iv.running.borrow().as_ref() {
            iv.pressed.set(run.console.now());
        }
        if let Some(view) = iv.view.get() {
            view.press_power();
        }
        self.wait_for_guest();
    }

    fn wait_for_guest(&self) {
        let (this, since) = (self.retain(), Instant::now());
        let look = RcBlock::new(move |timer: NonNull<NSTimer>| {
            let late = since.elapsed() >= GUEST_LEAVES;
            if !this.ivars().leaving.get().waits()
                || ((late || this.stuck().is_some()) && this.guest_stays())
            {
                // SAFETY: the timer that fires, on the thread of its run loop.
                unsafe { timer.as_ref() }.invalidate();
            }
        });
        self.look_in(1.0, true, &look);
    }

    // `look` is run in so many seconds, or after each so many. Nothing else is looked after then.
    fn look_in(
        &self,
        seconds: f64,
        again: bool,
        look: &RcBlock<dyn Fn(NonNull<NSTimer>) + 'static>,
    ) {
        // SAFETY: the block runs on this thread, whose run loop the timer is added to. All its common modes:
        // a run loop that waits for the answer to a Quit is in one of its own.
        let timer = unsafe {
            let timer = NSTimer::timerWithTimeInterval_repeats_block(seconds, again, look);
            NSRunLoop::currentRunLoop().addTimer_forMode(&timer, NSRunLoopCommonModes);
            timer
        };
        if let Some(before) = self.ivars().looks.replace(Some(timer)) {
            before.invalidate();
        }
    }

    // A machine is put away in a second or two. One that is not has a disk that does not write, or a
    // QEMU that does not answer.
    fn wait_for_state(&self) {
        let this = self.retain();
        let late = RcBlock::new(move |_: NonNull<NSTimer>| this.state_is_late());
        self.look_in(GUEST_LEAVES.as_secs_f64(), false, &late);
    }

    fn state_is_late(&self) {
        let iv = self.ivars();
        if !matches!(iv.leaving.get(), Leaving::Saving { .. }) || iv.sheet.borrow().is_some() {
            return;
        }
        eprintln!("thylacine-mac: the machine is not put away yet");
        if !self.has_a_person() {
            return self.cut_power();
        }
        self.window_back();
        self.ask(
            "Thylacine is still being saved",
            "If its power is cut now, what its programs have not saved is lost.",
            ("Keep Waiting", Delegate::wait_for_state),
            ("Power Off", |this: &Delegate| {
                this.told();
                this.cut_power()
            }),
        );
        // The state may be there before the answer is, and the app ends then. AppKit refuses that while
        // a sheet is up, unless the sheet says otherwise.
        if let Some(asked) = iv.sheet.borrow().as_ref() {
            asked
                .window()
                .setPreventsApplicationTerminationWhenModal(false);
        }
    }

    // What the guest says of a shutdown that did not come to its end since the last press.
    fn stuck(&self) -> Option<Stuck> {
        let iv = self.ivars();
        let said = iv
            .running
            .borrow()
            .as_ref()?
            .console
            .since(iv.pressed.get());
        Stuck::of(&said)
    }

    // The guest has been asked to shut down and is there still. False: the person cannot be asked yet.
    fn guest_stays(&self) -> bool {
        let (stuck, person) = (self.stuck(), self.has_a_person());
        // The question that is up may be why the guest is late.
        if person && self.ivars().sheet.borrow().is_some() {
            return false;
        }
        match &stuck {
            Some(s) => eprintln!("thylacine-mac: the guest could not shut down: {}", s.why),
            None if person => eprintln!("thylacine-mac: the guest has not shut down yet"),
            None => eprintln!(
                "thylacine-mac: the guest has not shut down in {} s",
                GUEST_LEAVES.as_secs()
            ),
        }
        if !person {
            self.cut_power();
            return true;
        }
        let cut = Delegate::cut_power;
        if self.ivars().loading.borrow().is_some() {
            let then = match self.waits_for_update() {
                true => {
                    "If you quit now, a newer version of Thylacine takes this one's place, and cannot go on from \
                     there: it starts the system from the beginning, and what was open and not saved is lost."
                }
                false => "If you quit now, it stays saved.",
            };
            self.ask(
                STILL_READ,
                &format!("It was saved as it was when you closed its window. {then}"),
                ("Keep Waiting", Delegate::wait_for_guest),
                ("Quit", cut),
            );
            return true;
        }
        match stuck {
            Some(s) => self.ask(
                "Thylacine could not shut down",
                &s.told(),
                ("Press Power Button", Delegate::press_power),
                ("Power Off", cut),
            ),
            None => self.ask(
                "Thylacine has not shut down yet",
                "It may still be saving. If its power is cut now, what it has not saved is lost.",
                ("Keep Waiting", Delegate::wait_for_guest),
                ("Power Off", cut),
            ),
        }
        true
    }

    // The guest is not waited for any more.
    fn cut_power(&self) {
        let iv = self.ivars();
        eprintln!("thylacine-mac: the machine's power is cut");
        let Leaving::Changing(to) = iv.leaving.get() else {
            return self.leave();
        };
        self.end_machine();
        self.change_now(to);
    }

    // The app ends, and with it a machine that is there still. A Quit that waits has its answer.
    fn leave(&self) {
        let app = NSApplication::sharedApplication(self.mtm());
        match self.ivars().leaving.replace(Leaving::Over) {
            Leaving::Asked | Leaving::Saving { quit: true } => {
                app.replyToApplicationShouldTerminate(true)
            }
            Leaving::Saving { quit: false } => {
                self.take_back();
                app.terminate(None)
            }
            _ => {}
        }
    }

    // A question's Quit: about a machine that does not run, so there is no guest to wait for.
    fn quit(&self) {
        match self.ivars().leaving.get() {
            Leaving::Asked => self.leave(),
            _ => NSApplication::sharedApplication(self.mtm()).terminate(None),
        }
    }

    // The process that ran this machine is gone.
    fn machine_ended(&self, number: u64) {
        let iv = self.ivars();
        // Of one that never came up, or that was ended here, there is nothing more to tell.
        if self.number() != Some(number) {
            return;
        }
        let Some(run) = iv.running.take() else { return };
        if let Some(loading) = iv.loading.take() {
            return self.not_taken(loading.failed(None));
        }
        let why = iv.view.get().and_then(|v| v.why_ended());
        let (saving, then) = (iv.saving.take(), iv.leaving.get().then());
        if why.as_deref() == Some("guest-shutdown") {
            eprintln!("thylacine-mac: the guest powered off");
            // It was on its way down when the window was closed.
            saving.map(Saving::give_up);
            return match then {
                Then::Changes(to) => self.change_now(to),
                Then::Ends => self.leave(),
                Then::Asks => {
                    iv.leaving.set(Leaving::No);
                    self.quit()
                }
            };
        }
        let why = stop_reason(why.as_deref(), run.said.last_words(LAST_LINE));
        if let Some(saving) = saving {
            saving.gone("the program that runs it ended before all of it was on the disk");
            return self.is_lost(&why);
        }
        if then == Then::Asks {
            return self.stopped(&why);
        }
        eprintln!("thylacine-mac: the machine stopped before its guest had shut down: {why}");
        match then {
            Then::Changes(to) => self.change_now(to),
            _ => self.leave(),
        }
    }

    // The machine is not there any more and nobody asked for that. The window keeps the last picture.
    fn stopped(&self, why: &str) {
        eprintln!("thylacine-mac: the machine stopped: {why}");
        self.none_runs("Thylacine stopped", why);
    }

    // There is no machine, and the person is asked what is to be done.
    fn none_runs(&self, what: &'static str, why: &str) {
        if !self.has_a_person() {
            self.tidy();
            std::process::exit(MACHINE_STOPPED);
        }
        self.window_back();
        self.ivars().no_machine.replace((what, why.to_string()));
        self.ask_about_none();
    }

    // The same question again, if another one took its place. With a machine there is none.
    fn ask_about_none(&self) {
        if self.ivars().running.borrow().is_some() {
            return;
        }
        let (what, why) = self.ivars().no_machine.borrow().clone();
        self.ask(
            what,
            &why,
            ("Restart", Delegate::restart),
            ("Quit", Delegate::quit),
        );
    }

    // QEMU could not write to an image: the Mac's disk is full. The machine is there and does not run,
    // and the guest knows nothing of it. Told to run, it makes the same write again.
    fn machine_paused(&self, number: u64, why: &str) {
        if self.number() != Some(number) {
            return;
        }
        self.ivars().paused.set(true);
        let still = if self.paused_again() { "still " } else { "" };
        eprintln!("thylacine-mac: the machine is {still}paused: {why}");
        self.ivars().pause.replace(why.into());
        // One that is being put away goes to the disk or comes back, and is asked about then.
        if !matches!(self.ivars().leaving.get(), Leaving::Saving { .. }) {
            self.ask_about_pause();
        }
    }

    // Whether it was told to go on a moment ago, which did not help.
    fn paused_again(&self) -> bool {
        let went_on = self.ivars().went_on.get();
        went_on.is_some_and(|(n, at)| Some(n) == self.number() && at.elapsed() < AT_ONCE)
    }

    fn ask_about_pause(&self) {
        let (true, Some(number)) = (self.has_a_person(), self.number()) else {
            return;
        };
        self.window_back();
        // A disk that found out at a flush that it had no room is one QEMU does not try again.
        let what = if self.paused_again() {
            "If there is room by now, Thylacine cannot go on from here: quit and open it again. What \
             it wrote last may not be there then."
        } else {
            "Make room on the Mac's disk, and Thylacine goes on from where it was."
        };
        let why = self.ivars().pause.borrow().clone();
        let why = format!("The Mac could not write to Thylacine's disk ({why}). {what}");
        let go_on = move |this: &Delegate| {
            let iv = this.ivars();
            iv.went_on.set(Some((number, Instant::now())));
            iv.paused.set(false);
            if let Some(view) = iv.view.get() {
                view.continue_machine();
            }
            if iv.leaving.get().waits() {
                this.wait_for_guest();
            }
        };
        self.ask(
            "Thylacine is paused",
            &why,
            ("Continue", go_on),
            ("Quit", Delegate::quit),
        );
    }

    // Ask something in a sheet on the window. It has two answers, and what follows each.
    fn ask(
        &self,
        what: &str,
        why: &str,
        first: (&str, impl Fn(&Delegate) + 'static),
        second: (&str, impl Fn(&Delegate) + 'static),
    ) {
        eprintln!("thylacine-mac: the person is asked: {what}");
        self.sheet(
            what,
            why,
            vec![
                (first.0, Box::new(first.1) as Follows),
                (second.0, Box::new(second.1)),
            ],
        );
    }

    // Tell the person something, if there is one, in the same way.
    fn tell(&self, what: &str, why: &str) {
        if self.has_a_person() {
            eprintln!("thylacine-mac: the person is told: {what}");
            self.sheet(what, why, vec![("OK", Box::new(Delegate::ask_about_none))]);
        }
    }

    // A sheet with its buttons, and what follows each. One that is up already is taken back.
    fn sheet(&self, what: &str, why: &str, buttons: Vec<(&str, Follows)>) {
        let iv = self.ivars();
        let Some(window) = iv.window.get() else {
            return;
        };
        // Nothing takes them now, and a captured pointer would be held over the question.
        self.let_go();
        self.take_back();
        let alert = alert(self.mtm(), what, why);
        let mut then = Vec::new();
        for (title, follows) in buttons {
            alert.addButtonWithTitle(&NSString::from_str(title));
            then.push(follows);
        }
        let this = self.retain();
        let answer = RcBlock::new(move |button: NSModalResponse| {
            // Any other is no person's answer: this one was taken back.
            let which = usize::try_from(button - NSAlertFirstButtonReturn).ok();
            if let Some(follows) = which.and_then(|n| then.get(n)) {
                this.ivars().sheet.take();
                follows(&this);
            }
        });
        alert.beginSheetModalForWindow_completionHandler(window, Some(&answer));
        if let Some(title) = iv.answers.borrow_mut().pop_front() {
            press(&alert, &title);
        }
        iv.sheet.replace(Some(alert));
    }

    // Whether that is the question that is up.
    fn asks(&self, what: &str) -> bool {
        let sheet = self.ivars().sheet.borrow();
        sheet
            .as_ref()
            .is_some_and(|asked| asked.messageText().to_string() == what)
    }

    // The question that is up goes without an answer.
    fn take_back(&self) {
        let iv = self.ivars();
        if let (Some(window), Some(asked)) = (iv.window.get(), iv.sheet.take()) {
            window.endSheet_returnCode(&asked.window(), NSModalResponseAbort);
        }
    }

    // A test's choice of a menu's item, as a person's reaches it, by how its title begins. "hang <s>" is none: the
    // main thread stands still for so long.
    fn choose_next(&self) {
        let Some(title) = self.ivars().choices.borrow_mut().pop_front() else {
            return eprintln!("thylacine-mac: SIGUSR1: there is no --choose left");
        };
        if let Some(s) = title.strip_prefix("hang ").and_then(|s| s.parse().ok()) {
            return std::thread::sleep(Duration::from_secs(s));
        }
        // AppKit asks for this one when it opens the menu, and not when it is told to look at the items again.
        self.fill_system_menu();
        let bar = self.ivars().bar.get();
        let menus = bar.iter().flat_map(|bar| bar.itemArray().to_vec());
        for menu in menus.filter_map(|top| top.submenu()) {
            menu.update();
            for (i, it) in menu.itemArray().iter().enumerate() {
                if it.title().to_string().starts_with(&title) && it.isEnabled() {
                    return menu.performActionForItemAtIndex(i as isize);
                }
            }
        }
        eprintln!("thylacine-mac: --choose: no item {title} can be chosen now");
    }

    // By the run loop and not in the queue: it may ask something, and the queue brings nothing, a signal
    // neither, while a block of its own runs.
    fn restart(&self) {
        let this = MainThreadBound::new(self.retain(), self.mtm());
        let start = RcBlock::new(move || {
            let mtm = MainThreadMarker::new().expect("the main thread's run loop");
            this.get(mtm).start_again();
        });
        // SAFETY: this is the main thread already.
        unsafe { NSRunLoop::currentRunLoop().performBlock(&start) };
    }

    fn start_again(&self) {
        self.go(|this, started| match (started, this.ivars().view.get()) {
            (_, None) => {}
            (Ok(display), Some(view)) => {
                view.show(display);
                this.begin();
            }
            (Err(e), _) => {
                // Asked again once the sheet that was just answered has gone.
                let this = MainThreadBound::new(this.retain(), this.mtm());
                DispatchQueue::main().exec_async(move || {
                    let mtm = MainThreadMarker::new().expect("the main queue's thread");
                    this.get(mtm).stopped(&e);
                });
            }
        });
    }

    // What this app put in the temporary directory goes with it.
    fn tidy(&self) {
        if let Source::Boot(boot) = &self.ivars().source {
            if let Some(dir) = &boot.line_dir {
                dir.remove();
            }
        }
    }

    fn give_pointer_back(&self) {
        if let Some(v) = self.ivars().view.get() {
            v.capture(false);
        }
    }

    fn let_go(&self) {
        if let Some(v) = self.ivars().view.get() {
            v.release_keys();
        }
    }
}

// A moment, in seconds since 1970, as a person reads it.
fn date(when: u64) -> String {
    NSDateFormatter::localizedStringFromDate_dateStyle_timeStyle(
        &NSDate::dateWithTimeIntervalSince1970(when as f64),
        NSDateFormatterStyle::MediumStyle,
        NSDateFormatterStyle::ShortStyle,
    )
    .to_string()
}

// When a system was made, and which version it has since when: of two that were one before an update the first is
// the same.
fn told(about: &About) -> String {
    let (made, app) = (date(about.made), &about.app);
    match about.updated {
        Some(when) => format!("{made} (version {app} since {})", date(when)),
        None => format!("{made} (version {app})"),
    }
}

// So much room on a disk, counted as macOS does.
fn size(bytes: u64) -> String {
    match bytes.div_ceil(1_000_000) {
        mb @ 0..1000 => format!("{mb} MB"),
        mb => format!("{}.{} GB", mb / 1000, mb % 1000 / 100),
    }
}

// A line of text over a bar that goes from 0 to 100.
fn progress_window(
    mtm: MainThreadMarker,
    what: &str,
) -> (Retained<NSWindow>, Retained<NSProgressIndicator>) {
    let rect = |x, y, w, h| NSRect::new(NSPoint::new(x, y), NSSize::new(w, h));
    // SAFETY: released-when-closed is turned off below, as a window outside a controller needs.
    let window = unsafe {
        NSWindow::initWithContentRect_styleMask_backing_defer(
            NSWindow::alloc(mtm),
            rect(0.0, 0.0, 420.0, 96.0),
            NSWindowStyleMask::Titled,
            NSBackingStoreType::Buffered,
            false,
        )
    };
    unsafe { window.setReleasedWhenClosed(false) };
    window.setTitle(&NSString::from_str(view::TITLE));
    let text = NSTextField::labelWithString(&NSString::from_str(what), mtm);
    text.setFrame(rect(20.0, 56.0, 380.0, 20.0));
    let bar = NSProgressIndicator::initWithFrame(
        NSProgressIndicator::alloc(mtm),
        rect(20.0, 24.0, 380.0, 20.0),
    );
    bar.setIndeterminate(false);
    bar.setMinValue(0.0);
    bar.setMaxValue(100.0);
    if let Some(content) = window.contentView() {
        content.addSubview(&text);
        content.addSubview(&bar);
    }
    window.center();
    (window, bar)
}

// Every mode the main run loop waits in, one that waits for the answer to a Quit included.
fn common_modes() -> Retained<NSArray<NSString>> {
    // SAFETY: a constant of the system's.
    NSArray::from_slice(&[unsafe { NSRunLoopCommonModes }])
}

// A test's press of a button, as a person's reaches it, in a while.
fn press(alert: &NSAlert, title: &str) {
    match alert
        .buttons()
        .iter()
        .find(|b| b.title().to_string() == title)
    {
        // SAFETY: the selector is NSButton's own and takes any sender. The run loop keeps the button.
        Some(button) => unsafe {
            msg_send![&*button, performSelector: sel!(performClick:), withObject: std::ptr::null::<NSObject>(), afterDelay: THINKING, inModes: &*common_modes()]
        },
        None => eprintln!("thylacine-mac: --answer: there is no button {title}"),
    }
}

fn alert(mtm: MainThreadMarker, what: &str, why: &str) -> Retained<NSAlert> {
    let alert = NSAlert::new(mtm);
    // Quit from the menu, and by a signal, is an answer too: AppKit refuses it under a sheet that does
    // not say otherwise.
    alert
        .window()
        .setPreventsApplicationTerminationWhenModal(false);
    alert.setAlertStyle(NSAlertStyle::Critical);
    alert.setMessageText(&NSString::from_str(what));
    alert.setInformativeText(&NSString::from_str(why));
    alert
}

fn cannot_throw_away(e: &std::io::Error) -> String {
    format!(
        "What was saved when its window was closed does not go on, and it cannot be deleted: {e}. Thylacine does \
         not run beside it."
    )
}

// What a person is told of a machine that ended: QEMU's word for the reason if it had one, and the
// last thing it said.
fn stop_reason(word: Option<&str>, said: Option<String>) -> String {
    let why = match word {
        Some("host-signal") => "The Mac ended the program that runs it.".to_string(),
        Some(word) => format!("The program that runs it ended by itself ({word})."),
        None => "The program that runs it ended without a word of why.".to_string(),
    };
    and_last(&why, said)
}

fn and_last(why: &str, said: Option<String>) -> String {
    match said {
        Some(said) => format!("{why} It last said:\n\n{said}"),
        None => why.to_string(),
    }
}

// Where the Mac's Console looks for what programs say.
fn default_logs() -> Result<PathBuf, String> {
    let home = std::env::var_os("HOME").ok_or("--logs: there is no HOME to put them in")?;
    Ok(Path::new(&home).join("Library/Logs/Thylacine"))
}

fn fail(why: impl std::fmt::Display) -> ! {
    eprintln!("thylacine-mac: {why}");
    std::process::exit(2);
}

// The number after an option, which has to be one and in reach.
fn number(option: &str, given: Option<&String>, of: std::ops::RangeInclusive<u32>) -> u32 {
    match given.and_then(|s| s.parse().ok()) {
        Some(n) if of.contains(&n) => n,
        _ => fail(format!(
            "{option} takes a number from {} to {}",
            of.start(),
            of.end()
        )),
    }
}

fn item(
    mtm: MainThreadMarker,
    title: &str,
    action: Sel,
    key: &str,
    mods: NSEventModifierFlags,
) -> Retained<NSMenuItem> {
    let it = unsafe {
        NSMenuItem::initWithTitle_action_keyEquivalent(
            NSMenuItem::alloc(mtm),
            &NSString::from_str(title),
            Some(action),
            &NSString::from_str(key),
        )
    };
    it.setKeyEquivalentModifierMask(mods);
    it
}

fn menu(mtm: MainThreadMarker) -> Retained<NSMenu> {
    let bar = NSMenu::new(mtm);
    let add = |title: &str, items: &[Retained<NSMenuItem>]| {
        let top = NSMenuItem::new(mtm);
        let sub = NSMenu::initWithTitle(NSMenu::alloc(mtm), &NSString::from_str(title));
        for it in items {
            sub.addItem(it);
        }
        top.setSubmenu(Some(&sub));
        bar.addItem(&top);
    };
    add(
        "Thylacine",
        &[
            // With no shortcut: Command-W is the guest's.
            item(
                mtm,
                "Close Window",
                sel!(closeWindow:),
                "",
                NSEventModifierFlags::empty(),
            ),
            item(
                mtm,
                "Quit Thylacine",
                sel!(terminate:),
                "q",
                NSEventModifierFlags::Command,
            ),
        ],
    );
    // The view answers the second: it is the window's first responder.
    add(
        "View",
        &[
            item(
                mtm,
                "Enter Full Screen",
                sel!(toggleFullScreen:),
                "f",
                NSEventModifierFlags::Command | NSEventModifierFlags::Control,
            ),
            item(
                mtm,
                "Capture Pointer",
                sel!(toggleCapture:),
                "g",
                NSEventModifierFlags::Command | NSEventModifierFlags::Control,
            ),
            item(
                mtm,
                "Send Mac Shortcuts to Thylacine",
                sel!(toggleShortcuts:),
                "",
                NSEventModifierFlags::empty(),
            ),
        ],
    );
    bar
}

const USAGE: &str = "usage: thylacine-mac [--home <directory> | --boot <build directory> | --attach <qmp socket>]
  a machine of its own: [--cpus <n>] [--memory <MiB>] [--silent] [--gl] [--logs <directory>] [--boot-word <word>]...
    [--print-machine] [--answer <button>]... [--state-keys <directory>]
  the window: [--choose <menu item>|'hang <s>']... [--stats] [--no-activate] [--exit-after <s>] [--dump <ppm>] [--resize-to <w>x<h>] [--script <pipe>] [--scripted-input]
    [--scripted-bar] [--scripted-capture] [--scripted-hold] [--scripted-click <x>,<y>] [--scripted-captured-click <x>,<y>,<dx>,<dy>]
  the line to the Mac: [--mac-line <socket>] [--share <name>=<path>[:ro]]... [--line-log <path>]
    [--snarf-memory <text> | --snarf-board <name>] [--keymap <input source>] [--line-once]";

// The signals that ask a program to end: kill's, a terminal's Control-C, and a terminal that closes.
// Each ends the app as Quit does: the guest shuts down and nothing of the app's is left behind. The
// second one cuts the machine's power. SIGUSR1 is a test's, which chooses a menu's item by it. They are
// blocked before there is a second thread, so that each one is born with them blocked and the one thread
// that waits for them gets them.
fn block_ends() -> libc::sigset_t {
    // SAFETY: a set of this function's own, made empty before anything is added.
    unsafe {
        let mut set = std::mem::zeroed();
        libc::sigemptyset(&mut set);
        for signal in [libc::SIGTERM, libc::SIGINT, libc::SIGHUP, libc::SIGUSR1] {
            libc::sigaddset(&mut set, signal);
        }
        libc::pthread_sigmask(libc::SIG_BLOCK, &set, std::ptr::null_mut());
        set
    }
}

fn quit_on(ends: libc::sigset_t, delegate: Retained<Delegate>) {
    let mtm = delegate.mtm();
    let this = Arc::new(MainThreadBound::new(delegate, mtm));
    std::thread::Builder::new()
        .name("terminate".into())
        .spawn(move || {
            let mut which = 0;
            // SAFETY: a set every thread has blocked, and a number of this thread's.
            while unsafe { libc::sigwait(&ends, &mut which) } == 0 {
                let this = this.clone();
                DispatchQueue::main().exec_async(move || {
                    let quit = RcBlock::new(move || {
                        let mtm = MainThreadMarker::new().expect("the main queue's thread");
                        match which {
                            libc::SIGUSR1 => this.get(mtm).choose_next(),
                            _ => this.get(mtm).asked_to_quit(),
                        }
                    });
                    // By the run loop and not in the queue: a Quit waits for the guest in here, and the
                    // queue, which tells of the machine's end, brings nothing while a block of its own runs.
                    // SAFETY: this is the main thread already.
                    unsafe {
                        NSRunLoop::currentRunLoop().performInModes_block(&common_modes(), &quit)
                    };
                });
            }
        })
        .expect("a thread for the signals");
}

fn watch_shortcuts(delegate: Retained<Delegate>) {
    let mtm = delegate.mtm();
    let this = Arc::new(MainThreadBound::new(delegate, mtm));
    this.get(mtm).ivars().shortcuts.watch({
        let this = this.clone();
        move || {
            let this = this.clone();
            DispatchQueue::main().exec_async(move || {
                let mtm = MainThreadMarker::new().expect("the main queue's thread");
                this.get(mtm).ivars().shortcuts.settle();
            });
        }
    });
}

// A program from the Finder may have 256 files open, and the guest has the files of its shared folders
// open through this one.
fn more_files() {
    const ENOUGH: libc::rlim_t = 8192;
    let mut have = libc::rlimit {
        rlim_cur: 0,
        rlim_max: 0,
    };
    // SAFETY: a limit's number and a struct of the right type, both times. With a refusal the bounds of
    // the line are what the smaller limit gives (interop::tree).
    unsafe {
        if libc::getrlimit(libc::RLIMIT_NOFILE, &mut have) == 0 && have.rlim_cur < ENOUGH {
            have.rlim_cur = ENOUGH.min(have.rlim_max);
            libc::setrlimit(libc::RLIMIT_NOFILE, &have);
        }
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    // Before anything of the app's: this is one of the processes that use the pasteboard for it.
    if args.get(1).is_some_and(|a| a == interop::PASTEBOARD) {
        interop::pasteboard_process(&args[2..]);
    }
    let ends = block_ends();
    more_files();
    let mut qmp = None;
    let mut opts = Options::default();
    let mut activate = true;
    let mut mac_line: Option<PathBuf> = None;
    let mut shares = Vec::new();
    let mut line_log: Option<PathBuf> = None;
    let mut memory_snarf: Option<String> = None;
    let mut snarf_board: Option<String> = None;
    let mut keymap_named: Option<String> = None;
    let mut line_once = false;
    let mut boot: Option<PathBuf> = None;
    let mut home: Option<PathBuf> = None;
    let mut boot_option: Option<&str> = None; // the last one given that only a machine of ours has a use for
    let mut cpus = 4;
    let mut memory_mib = 2048;
    let mut sound = true;
    let mut gl = false;
    let mut words = Vec::new();
    let mut logs: Option<PathBuf> = None;
    let mut print_machine = false;
    let mut answers = VecDeque::new();
    let mut choices = VecDeque::new();
    let mut state_keys: Option<PathBuf> = None;
    let mut i = 1;
    while i < args.len() {
        match args[i].as_str() {
            "--attach" => {
                qmp = args.get(i + 1).cloned();
                i += 1;
            }
            "--boot" => {
                boot = args.get(i + 1).map(PathBuf::from);
                if boot.is_none() {
                    fail("--boot takes the directory tools/build.sh builds in");
                }
                i += 1;
            }
            "--home" => {
                home = args.get(i + 1).map(PathBuf::from);
                if home.is_none() {
                    fail("--home takes the directory a system is kept in");
                }
                i += 1;
            }
            option @ ("--cpus" | "--memory" | "--boot-word" | "--logs" | "--answer"
            | "--state-keys") => {
                let given = args.get(i + 1);
                match (option, given) {
                    // The kernel brings up no more (DTB_MAX_CPUS).
                    ("--cpus", n) => cpus = number(option, n, 1..=8),
                    ("--memory", n) => memory_mib = number(option, n, 256..=65536),
                    ("--boot-word", Some(w)) => words.push(w.clone()),
                    ("--logs", Some(d)) => logs = Some(PathBuf::from(d)),
                    ("--answer", Some(button)) => answers.push_back(button.clone()),
                    ("--state-keys", Some(d)) => state_keys = Some(PathBuf::from(d)),
                    _ => fail(format!("{option} takes a value")),
                }
                boot_option = Some(option);
                i += 1;
            }
            // A test's: some of the menus' items are the window's, whoever's machine it shows.
            "--choose" => {
                match args.get(i + 1) {
                    Some(title) => choices.push_back(title.clone()),
                    None => fail("--choose takes a value"),
                }
                i += 1;
            }
            option @ ("--silent" | "--gl" | "--print-machine") => {
                match option {
                    "--silent" => sound = false,
                    "--gl" => gl = true,
                    _ => print_machine = true,
                }
                boot_option = Some(option);
            }
            "--mac-line" => {
                mac_line = args.get(i + 1).map(PathBuf::from);
                i += 1;
            }
            "--share" => {
                match args.get(i + 1).map(|s| interop::Share::parse(s)) {
                    Some(Ok(s)) => shares.push(s),
                    Some(Err(e)) => {
                        eprintln!("thylacine-mac: --share: {e}");
                        std::process::exit(2);
                    }
                    None => {
                        eprintln!("thylacine-mac: --share takes <name>=<path>[:ro]");
                        std::process::exit(2);
                    }
                }
                i += 1;
            }
            "--line-log" => {
                line_log = args.get(i + 1).map(PathBuf::from);
                i += 1;
            }
            // A test's: snarf is this text in memory, and the person's pasteboard is not touched.
            "--snarf-memory" => {
                memory_snarf = args.get(i + 1).cloned();
                i += 1;
            }
            // A test's too: the pasteboard of this name in the place of the person's.
            "--snarf-board" => {
                snarf_board = args.get(i + 1).cloned();
                i += 1;
            }
            // A test's: what the keys type in this one of macOS's layouts, and not in the person's.
            "--keymap" => {
                keymap_named = args.get(i + 1).cloned();
                i += 1;
            }
            "--line-once" => line_once = true,
            "--stats" => opts.print_stats = true,
            "--no-activate" => activate = false,
            "--exit-after" => {
                opts.exit_after = args.get(i + 1).and_then(|s| s.parse().ok());
                i += 1;
            }
            "--dump" => {
                opts.dump = args.get(i + 1).cloned();
                i += 1;
            }
            "--script" => {
                opts.script = args.get(i + 1).cloned();
                i += 1;
            }
            "--scripted-input" => opts.scripted_input = true,
            "--scripted-bar" => opts.scripted_bar = true,
            "--scripted-capture" => opts.scripted_capture = true,
            "--scripted-hold" => opts.scripted_hold = true,
            "--scripted-captured-click" => {
                opts.scripted_captured_click = args.get(i + 1).and_then(|s| {
                    let mut n = s.split(',');
                    let at = (n.next()?.parse().ok()?, n.next()?.parse().ok()?);
                    let by = (n.next()?.parse().ok()?, n.next()?.parse().ok()?);
                    n.next().is_none().then_some((at.0, at.1, by.0, by.1))
                });
                if opts.scripted_captured_click.is_none() {
                    eprintln!("thylacine-mac: --scripted-captured-click takes <x>,<y>,<dx>,<dy>: a pixel of the guest's screen, and the guest pixels to move from it");
                    std::process::exit(2);
                }
                i += 1;
            }
            "--scripted-click" => {
                opts.scripted_click = args.get(i + 1).and_then(|s| {
                    let (x, y) = s.split_once(',')?;
                    Some((x.parse().ok()?, y.parse().ok()?))
                });
                if opts.scripted_click.is_none() {
                    eprintln!("thylacine-mac: --scripted-click takes <x>,<y>, a pixel of the guest's screen");
                    std::process::exit(2);
                }
                i += 1;
            }
            "--resize-to" => {
                opts.resize_to = args.get(i + 1).and_then(|s| {
                    let (w, h) = s.split_once('x')?;
                    Some((w.parse().ok()?, h.parse().ok()?))
                });
                if opts.resize_to.is_none() {
                    eprintln!("thylacine-mac: --resize-to takes <points>x<points>");
                    std::process::exit(2);
                }
                i += 1;
            }
            other => fail(format!("unknown argument {other}\n{USAGE}")),
        }
        i += 1;
    }
    if [boot.is_some(), home.is_some(), qmp.is_some()]
        .map(u8::from)
        .iter()
        .sum::<u8>()
        > 1
    {
        fail("--boot, --home and --attach each say whose machine it is: only one of them goes");
    }
    let mut first_run = None;
    let mut refused = None;
    // What the machine boots from, if it is this app's.
    let mut guest = if let Some(dir) = boot {
        Some((Guest::of_build(&dir).unwrap_or_else(|e| fail(e)), None))
    } else if home.is_some() || (qmp.is_none() && mac_line.is_none()) {
        let own = systems::own(home)
            .and_then(|(home, template)| Ok((home.guest(template.as_ref())?, home, template)));
        match own {
            Ok((guest, home, template)) => {
                first_run = template;
                Some((guest, Some(Arc::new(home))))
            }
            Err(e) if print_machine => fail(e),
            Err(e) => {
                refused = Some(e);
                None
            }
        }
    } else {
        None
    };
    let line_option = !shares.is_empty()
        || line_log.is_some()
        || memory_snarf.is_some()
        || snarf_board.is_some()
        || keymap_named.is_some()
        || line_once;
    let mut folders = None;
    if guest.is_some() || mac_line.is_some() {
        // What a person chose is kept with their own system, and --share is this run's.
        let home = guest.as_ref().and_then(|(_, home)| home.as_ref());
        let file = home.map(|h| h.folders());
        match Folders::new(shares, file, home.map(|h| h.given())) {
            Ok(all) => folders = Some(all),
            // Told as whatever else stops a person's system is.
            Err(e) if home.is_some() && !print_machine => {
                (guest, first_run, refused) = (None, None, Some(e));
            }
            Err(e) => fail(e),
        }
    }
    // The line's socket has a name, because the line is mended by connecting again. It is in a directory
    // only this user can open.
    let mut line_dir = None;
    if guest.is_some() && mac_line.is_none() && !print_machine {
        match Private::new() {
            Ok(dir) => mac_line = Some(line_dir.insert(dir).line()),
            // Told as whatever else stops a machine is: from the Dock nobody reads the standard error.
            Err(e) => {
                (guest, first_run, folders) = (None, None, None);
                refused = Some(format!("a directory for the line to the guest: {e}"));
            }
        }
    }
    // Remembered with their own system, as the folders are.
    let kept = guest.as_ref().and_then(|(_, home)| home.as_ref()).map(|h| h.shortcuts());
    let boot = match guest {
        Some((guest, home)) => {
            let log_dir = match logs {
                Some(dir) => dir,
                None => default_logs().unwrap_or_else(|e| fail(e)),
            };
            if mac_line.is_none() {
                mac_line = Some(PathBuf::from(LINE));
            }
            let machine = Machine {
                guest,
                cpus,
                memory_mib,
                sound,
                gl,
                line: mac_line.clone(),
                words,
            };
            if print_machine {
                for arg in machine.argv() {
                    println!("{arg}");
                }
                return;
            }
            // A test touches nobody's keychain: a timed run says where its keys go, or has none.
            let keys = match (state_keys, opts.exit_after) {
                (Some(dir), _) => Some(Keys::In(dir)),
                (None, None) => Some(Keys::Keychain),
                (None, Some(_)) => None,
            };
            Some(Boot {
                machine,
                log_dir,
                logs: OnceCell::new(),
                line_dir,
                home,
                keys,
            })
        }
        None => {
            if let (Some(option), None) = (boot_option, &refused) {
                fail(format!("{option} is for a machine this app starts"));
            }
            None
        }
    };
    let (begins, from) = match boot {
        Some(_) => {
            let (begins, from) = mpsc::channel();
            (Some(begins), Some(from))
        }
        None => (None, None),
    };
    let line = match (mac_line, &folders) {
        (Some(socket), Some(all)) => {
            let leave = |why: String| -> ! {
                if let Some(dir) = boot.as_ref().and_then(|b| b.line_dir.as_ref()) {
                    dir.remove();
                }
                fail(why)
            };
            let log = match interop::Log::open(line_log.as_deref()) {
                Ok(l) => Arc::new(l),
                Err(e) => leave(format!("--line-log: {e}")),
            };
            let pasteboard: Arc<dyn interop::Pasteboard> = match memory_snarf {
                Some(text) => Arc::new(interop::MemoryPasteboard::new(&text)),
                None => Arc::new(interop::SystemPasteboard::new(snarf_board)),
            };
            let keymap = Arc::new(interop::Keymap::default());
            let named = keymap_named.is_some();
            let put = {
                let keymap = keymap.clone();
                move |text: String| keymap.put(text.into_bytes())
            };
            if !layout::keep(keymap_named, put) && named {
                leave("--keymap takes the name of a layout that macOS has, such as com.apple.keylayout.Czech".into());
            }
            Some((
                interop::Config {
                    socket,
                    shares: all.shares(),
                    keymap,
                    once: line_once,
                    from,
                },
                pasteboard,
                log,
            ))
        }
        _ => {
            if line_option && refused.is_none() {
                eprintln!("thylacine-mac: --share, --line-log, --snarf-memory, --snarf-board, --keymap and --line-once need a line to the Mac: --attach alone has none");
                std::process::exit(2);
            }
            None
        }
    };
    let source = if let Some(boot) = boot {
        Source::Boot(Box::new(boot))
    } else if let Some(qmp) = qmp {
        Source::Attach(qmp)
    } else if let Some(why) = refused {
        Source::Refused(why)
    } else {
        // No window: the line alone, and the signals end it as they end any program.
        if let Some((cfg, pasteboard, log)) = line {
            // SAFETY: the set this thread has blocked, and there is no other thread yet.
            unsafe { libc::pthread_sigmask(libc::SIG_UNBLOCK, &ends, std::ptr::null_mut()) };
            if let Err(e) = interop::serve(cfg, pasteboard, log) {
                eprintln!("thylacine-mac: {e}");
                std::process::exit(1);
            }
        }
        return;
    };
    if let Some((cfg, pasteboard, log)) = line {
        std::thread::Builder::new()
            .name("mac line".into())
            .spawn(move || {
                if let Err(e) = interop::serve(cfg, pasteboard, log) {
                    eprintln!("thylacine-mac: the line to the Mac: {e}");
                }
            })
            .expect("a thread for the line");
    }
    let mtm = MainThreadMarker::new().expect("the main thread");
    // The first +sharedApplication decides the class of the one application object.
    let app: Retained<NSApplication> =
        unsafe { msg_send![Application::class(), sharedApplication] };
    let delegate: Retained<Delegate> = {
        let this = Delegate::alloc(mtm).set_ivars(Ivars {
            window: OnceCell::new(),
            view: OnceCell::new(),
            source,
            first_run: Cell::new(first_run),
            folders,
            shortcuts: Shortcuts::new(shortcuts::of_macos(), kept),
            line: RefCell::new(begins),
            folder_menu: NSMenu::initWithTitle(NSMenu::alloc(mtm), &NSString::from_str("Folders")),
            system_menu: NSMenu::initWithTitle(NSMenu::alloc(mtm), &NSString::from_str("System")),
            bar: OnceCell::new(),
            updates: OnceCell::new(),
            running: RefCell::new(None),
            starts: Cell::new(0),
            sheet: RefCell::new(None),
            paused: Cell::new(false),
            pause: RefCell::default(),
            went_on: Cell::new(None),
            leaving: Cell::new(Leaving::No),
            closed: Cell::new(false),
            saving: RefCell::new(None),
            waiting: RefCell::new(None),
            loading: RefCell::new(None),
            anew: RefCell::new(None),
            failed: RefCell::new(None),
            not_updated: RefCell::new(None),
            pressed: Cell::new(0),
            looks: RefCell::new(None),
            no_machine: RefCell::new(("", String::new())),
            answers: RefCell::new(answers),
            choices: RefCell::new(choices),
            opts,
            activate,
        });
        unsafe { msg_send![super(this), init] }
    };
    app.setDelegate(Some(ProtocolObject::from_ref(&*delegate)));
    quit_on(ends, delegate.clone());
    watch_shortcuts(delegate.clone());
    // The person goes to another layout, with the window in front or not.
    // SAFETY: the delegate lives as long as the application, and the selector is its own.
    unsafe {
        NSDistributedNotificationCenter::defaultCenter()
            .addObserver_selector_name_object_suspensionBehavior(
                &delegate,
                sel!(layoutChanged:),
                Some(ns_string!("com.apple.Carbon.TISNotifySelectedKeyboardInputSourceChanged")),
                None,
                NSNotificationSuspensionBehavior::DeliverImmediately,
            );
    }
    app.run();
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::ErrorKind;

    // Each has a disk of its own, and names the version that it starts with: a machine that was put away with one
    // does not go on with the other.
    #[test]
    fn each_of_a_persons_systems_starts_with_its_disk_and_its_version() {
        let dir = std::env::temp_dir().join(format!("thylacine-boot-{}", std::process::id()));
        let write = |file: PathBuf, what: &str| {
            std::fs::create_dir_all(file.parent().unwrap()).unwrap();
            std::fs::write(file, what).unwrap();
        };
        for (system, version) in [("system", "a"), ("system.1", "b")] {
            let (system, sum) = (dir.join(system), version.repeat(64));
            let version = dir.join("versions").join(&sum[..16]);
            for file in ["kernel/thylacine.bin", "ramfs.cpio", "made-from"] {
                write(version.join(file), "x");
            }
            write(version.join("fixtures/system.img"), &sum);
            write(system.join("pool.img"), "x");
            write(system.join("pool.key"), "x");
            let page = format!("thylacine system 1\nversion {sum}\nbuild 1\noffered yes\nmade 1\n");
            write(system.join("version"), &page);
        }
        let (home, to_make) = systems::own(Some(dir.clone())).unwrap();
        assert!(to_make.is_none());
        let boot = Boot {
            machine: Machine {
                guest: home.guest(None).unwrap(),
                cpus: 4,
                memory_mib: 2048,
                sound: false,
                gl: false,
                line: None,
                words: vec![],
            },
            log_dir: dir.clone(),
            logs: OnceCell::new(),
            line_dir: None,
            home: Some(Arc::new(home)),
            keys: None,
        };
        let seen = || {
            let words = boot.machine().unwrap().argv().join(" ");
            let said = [
                "system/pool.img",
                "thylacine.system-disk=",
                "aaaaaaaaaaaaaaaa/fixtures/system.img",
                "bbbbbbbbbbbbbbbb/fixtures/system.img",
                "disk.img",
            ];
            (
                said.map(|w| words.contains(w)),
                boot.belongs("helper").unwrap(),
            )
        };
        let (before, first) = seen();
        boot.home.as_ref().unwrap().take(1).unwrap();
        let (after, second) = seen();
        boot.home.as_ref().unwrap().take(1).unwrap();
        let back = seen();
        // What is not there any more is no other machine.
        std::fs::remove_file(dir.join("system/pool.img")).unwrap();
        let gone = boot.belongs("helper").unwrap_err();
        std::fs::remove_dir_all(&dir).unwrap();
        assert_eq!(before, [true, true, true, false, false]);
        assert_eq!(after, [true, true, false, true, false]);
        assert_eq!(back, (before, first.clone()));
        assert_ne!(first.system, second.system);
        assert!(gone.contains("system/pool.img: "), "{gone}");
    }

    #[test]
    fn room_on_a_disk_as_a_person_reads_it() {
        for (bytes, reads) in [
            (0, "0 MB"),
            (1, "1 MB"),
            (999_000_000, "999 MB"),
            (999_000_001, "1.0 GB"),
            (12_345_678_901, "12.3 GB"),
        ] {
            assert_eq!(size(bytes), reads);
        }
    }

    // Two that were one before an update are told apart.
    #[test]
    fn a_system_by_its_day_and_its_version() {
        let page = "thylacine system 1\nversion %\nbuild 1\napp 0.1\nmade 1000000000\n";
        let about = |more: &str| {
            let dir = std::env::temp_dir().join(format!("thylacine-told-{}", std::process::id()));
            std::fs::create_dir_all(dir.join("system")).unwrap();
            let page = page.replace('%', &"a".repeat(64)) + more;
            std::fs::write(dir.join("system/version"), page).unwrap();
            let about = systems::own(Some(dir.clone())).unwrap().0.about().unwrap();
            std::fs::remove_dir_all(&dir).unwrap();
            told(&about)
        };
        let (was, is) = (about(""), about("updated 1100000000\n"));
        assert!(
            was.contains("2001") && was.ends_with("(version 0.1)"),
            "{was}"
        );
        assert!(
            is.contains("2001") && is.contains("(version 0.1 since "),
            "{is}"
        );
        assert!(is.contains("2004"), "{is}");
    }

    #[test]
    fn what_becomes_of_the_machine_when_its_window_is_closed() {
        let first = |leaving, update, reads, runs, asked, gl| {
            let now = Now {
                leaving,
                update,
                reads,
                runs,
                asked,
                gl,
            };
            now.closing()
        };
        let (no, yes) = (false, true);
        let now = |leaving, reads, runs, asked, gl| first(leaving, no, reads, runs, asked, gl);
        assert_eq!(now(no, no, yes, no, no), Closing::ToDisk);
        assert_eq!(now(no, no, yes, no, yes), Closing::InMemory);
        // What is on the disk stays whole, whatever the machine that reads it does.
        for (runs, asked, gl) in [(no, no, no), (yes, no, no), (yes, yes, no), (yes, no, yes)] {
            assert_eq!(now(no, yes, runs, asked, gl), Closing::StaysSaved);
        }
        // One that does not run has something to say first, and so has a question that is up.
        for gl in [no, yes] {
            assert_eq!(now(no, no, no, no, gl), Closing::Quit);
            assert_eq!(now(no, no, yes, yes, gl), Closing::Quit);
        }
        // A Quit that waits is not made a Close, also while the machine is read: its guest shuts down.
        for (reads, gl) in [(no, no), (no, yes), (yes, no), (yes, yes)] {
            assert_eq!(now(yes, reads, yes, no, gl), Closing::Quit);
            assert_eq!(first(yes, yes, reads, yes, no, gl), Closing::Quit);
        }
        // Nothing is saved for a version that could not go on with it, nor stays so without a word.
        for reads in [no, yes] {
            assert_eq!(first(no, yes, reads, yes, no, no), Closing::Ask);
            assert_eq!(first(no, yes, reads, yes, yes, no), Closing::Quit);
        }
        assert_eq!(first(no, yes, no, yes, no, yes), Closing::InMemory);
    }

    // The app ends only for a Quit. For anybody else there is something to answer or to start.
    #[test]
    fn what_becomes_of_the_app_when_its_machine_is_gone() {
        for quit in [Leaving::Asked, Leaving::Saving { quit: true }] {
            assert_eq!(quit.then(), Then::Ends);
        }
        assert_eq!(Leaving::Over.then(), Then::Ends);
        for to in [To::New, To::Kept(3), To::Back, To::Updated] {
            assert_eq!(Leaving::Changing(to).then(), Then::Changes(to));
        }
        for stays in [Leaving::No, Leaving::Saving { quit: false }] {
            assert_eq!(stays.then(), Then::Asks);
        }
    }

    // Only QEMU's own word says anything against what was put away.
    #[test]
    fn what_becomes_of_a_state_is_not_said_by_a_qemu_that_is_gone() {
        let refused = QmpError::Refused("no such device".into());
        assert!(!refused.is_gone());
        assert_eq!(refused.refused().as_deref(), Some("no such device"));
        for (kind, gone) in [
            (ErrorKind::UnexpectedEof, true),
            (ErrorKind::BrokenPipe, true),
            (ErrorKind::ConnectionReset, true),
            (ErrorKind::TimedOut, false),
            (ErrorKind::WouldBlock, false),
        ] {
            let e = QmpError::Io(kind.into());
            assert_eq!(e.is_gone(), gone, "{kind}");
            assert_eq!(e.refused(), None, "{kind}");
        }
    }
}
