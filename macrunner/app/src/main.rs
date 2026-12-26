// Thylacine for Mac: a window on a guest. With no arguments it is a person's own system, made at the
// first run (install), on a machine in the app's hidden helper (vm, helper). --boot starts the guest of
// a build directory in the same way; --attach shows one somebody else started with
// `-display dbus,p2p=on`, by its monitor's socket. The line to the Mac (interop) is served beside the
// window, or alone when only --mac-line is given. The remaining arguments are a test's (view::Options).
mod display;
mod flush;
mod folders;
mod helper;
mod install;
mod interop;
mod keymap;
mod private;
mod record;
mod stuck;
mod surfaces;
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
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::ptr::NonNull;
use std::sync::Arc;
use std::time::{Duration, Instant, SystemTime};

use block2::RcBlock;
use dispatch2::{DispatchQueue, MainThreadBound};
use objc2::rc::Retained;
use objc2::runtime::{AnyObject, ProtocolObject};
use objc2::{define_class, msg_send, sel, ClassType, DefinedClass, MainThreadOnly, Message};
use objc2_app_kit::{
    NSAlert, NSAlertFirstButtonReturn, NSAlertSecondButtonReturn, NSAlertStyle, NSApplication,
    NSApplicationActivationPolicy, NSApplicationDelegate, NSApplicationTerminateReply,
    NSBackingStoreType, NSControlStateValueOff, NSControlStateValueOn, NSEvent,
    NSEventModifierFlags, NSEventType, NSMenu, NSMenuDidBeginTrackingNotification, NSMenuItem,
    NSModalResponse, NSModalResponseAbort, NSModalResponseOK, NSOpenPanel, NSProgressIndicator,
    NSResponder, NSTextField, NSWindow, NSWindowCollectionBehavior, NSWindowDelegate,
    NSWindowStyleMask,
};
use objc2_foundation::{
    ns_string, MainThreadMarker, NSActivityOptions, NSArray, NSDate, NSDateFormatter,
    NSDateFormatterStyle, NSNotification, NSNotificationCenter, NSObject, NSObjectProtocol,
    NSPoint, NSProcessInfo, NSRect, NSRunLoop, NSRunLoopCommonModes, NSSize, NSString, NSTimer,
};

use display::{Display, Qemu};
use folders::Folders;
use helper::Helper;
use install::{Home, Origin, Template};
use interop::Share;
use private::{Private, LINE};
use record::{Logs, Record};
use stuck::Stuck;
use surfaces::Surfaces;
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
}

// A machine of this app's that is running. Dropped, it ends.
struct Running {
    number: u64,
    _helper: Helper,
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

// How far a Quit has come, or a change to another system.
#[derive(Clone, Copy, PartialEq)]
enum Leaving {
    No,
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
}

// Another system of the person's.
#[derive(Clone, Copy, PartialEq)]
enum To {
    // One that is still to be made, from the guest this app carries.
    New,
    Kept(u32),
}

struct Ivars {
    window: OnceCell<Retained<NSWindow>>,
    view: OnceCell<Retained<GuestView>>,
    source: Source,
    first_run: Cell<Option<Template>>, // what the person's system is still to be made from
    running: RefCell<Option<Running>>,
    folders: Option<Folders>, // what the line to the Mac shares, if there is one
    folder_menu: Retained<NSMenu>, // made anew at every change of them
    system_menu: Retained<NSMenu>, // made anew when another system is started
    bar: OnceCell<Retained<NSMenu>>,
    starts: Cell<u64>, // how many machines have been started; a machine's number
    sheet: RefCell<Option<Retained<NSAlert>>>, // the question that is asked now
    paused: Cell<bool>, // the machine is there and does not run: the Mac's disk is full
    went_on: Cell<Option<(u64, Instant)>>, // the machine that was last told to go on, and when
    leaving: Cell<Leaving>,
    pressed: Cell<u64>, // where the guest's console was when its power button was pressed last
    looks: RefCell<Option<Retained<NSTimer>>>, // looks after a guest that was asked to shut down
    no_machine: RefCell<(&'static str, String)>, // why there is none, as the person was told it
    answers: RefCell<VecDeque<String>>, // a test's: the buttons it presses, in order
    choices: RefCell<VecDeque<String>>, // a test's: the menu items it chooses, one at each SIGUSR1
    opts: Options,
    activate: bool,
}

// How long what a machine said last may take to arrive once it has ended.
const LAST_LINE: Duration = Duration::from_secs(1);
// A machine that is paused again this soon after it was told to go on had no room, or cannot.
const AT_ONCE: Duration = Duration::from_secs(10);
// How long a guest that was asked to shut down is waited for before the person is asked. It takes a second
// or two; what it gives a program and its file server to end is longer than this, and seldom needed.
const GUEST_LEAVES: Duration = Duration::from_secs(20);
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

        #[unsafe(method(applicationWillTerminate:))]
        fn will_terminate(&self, _n: &NSNotification) {
            if let Some(v) = self.ivars().view.get() {
                v.part();
                // No machine of this app's outlives it, and QEMU is waited for so that what it
                // has not written yet is written.
                if let Some(run) = self.ivars().running.take() {
                    v.halt_machine();
                    drop(run);
                }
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
            let waits = self.ivars().leaving.get() == Leaving::Asked;
            if waits && self.has_a_person() {
                self.guest_stays();
            }
            waits
        }
    }

    // The Folders menu. Its items have no target, so they come here at the end of the responders.
    impl Delegate {
        #[unsafe(method(shareFolder:))]
        fn share_folder(&self, _sender: Option<&AnyObject>) {
            self.choose_folder();
        }

        #[unsafe(method(validateMenuItem:))]
        fn validate_menu_item(&self, item: &NSMenuItem) -> bool {
            match item.action() {
                // A folder is chosen in a sheet of the window, and the first run has none yet.
                Some(a) if a == sel!(shareFolder:) => self.ivars().window.get().is_some(),
                Some(a) if a == sel!(newSystem:) || a == sel!(otherSystem:) => self.may_change(),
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

        // A menu that is open takes the key events, releases included, and the window stays key
        // throughout: what the guest holds is let go of as the menu opens.
        #[unsafe(method(menuDidBeginTracking:))]
        fn menu_did_begin_tracking(&self, _n: &NSNotification) {
            self.let_go();
        }
    }

    unsafe impl NSWindowDelegate for Delegate {
        #[unsafe(method(windowDidResignKey:))]
        fn did_resign_key(&self, _n: &NSNotification) {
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

        // The window stays until the machine has ended: the guest's last words are in it, and a
        // question needs it.
        #[unsafe(method(windowShouldClose:))]
        fn should_close(&self, _window: &NSWindow) -> bool {
            NSApplication::sharedApplication(self.mtm()).terminate(None);
            false
        }
    }
);

impl Delegate {
    // The window on the machine, which is started if it is this app's.
    fn open(&self) {
        let mtm = self.mtm();
        let display = self.display().unwrap_or_else(|e| self.could_not_start(&e));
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
        window.makeKeyAndOrderFront(None);
        // Before anything else is sent: a guest that has not started yet starts at this size,
        // and one of this app's own waits for it.
        view.tell_size();
        if matches!(self.ivars().source, Source::Boot(_)) {
            view.run_machine();
        }
        self.appear();
        self.ivars().window.set(window).ok();
        self.ivars().view.set(view).ok();
        if let Some(all) = &self.ivars().folders {
            self.folders_changed(all.all_taken());
        }
        self.fill_system_menu();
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
                Err(e) => this.could_not_start(e),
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

    // Make a system. A small window says how far it is, and `then` hears what became of it.
    fn make(
        &self,
        what: &str,
        how: impl FnOnce(&Home, &dyn Fn(u64, u64)) -> Result<(), String> + Send + 'static,
        then: fn(&Delegate, &Result<(), String>),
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
                let done = RcBlock::new(move || {
                    let mtm = MainThreadMarker::new().expect("the main queue's thread");
                    let (this, window, _) = this.get(mtm);
                    window.close();
                    then(this, &made);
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

    // The system that runs, the one this version of the app would make, and those that are kept.
    fn fill_system_menu(&self) {
        let Some(home) = self.home() else { return };
        let mtm = self.mtm();
        let menu = &self.ivars().system_menu;
        menu.removeAllItems();
        let none = NSEventModifierFlags::empty();
        let (runs, kept) = (home.origin(), home.beside());
        // It cannot be chosen, only read: it has no action.
        let this = NSMenuItem::new(mtm);
        this.setTitle(&NSString::from_str(&format!("System of {}", told(&runs))));
        menu.addItem(&this);
        menu.addItem(&NSMenuItem::separatorItem(mtm));
        let mut all = kept.iter().map(|(_, origin)| origin).chain([&runs]);
        if Template::in_bundle().is_ok_and(|t| all.all(|origin| origin.sum != t.sum)) {
            menu.addItem(&item(
                mtm,
                "Start With This Version's System\u{2026}",
                sel!(newSystem:),
                "",
                none,
            ));
        }
        for (n, origin) in &kept {
            let title = format!("Change to the System of {}\u{2026}", told(origin));
            let it = item(mtm, &title, sel!(otherSystem:), "", none);
            it.setTag(*n as isize);
            menu.addItem(&it);
        }
    }

    // Whether the person may be asked about another system now: the machine runs or has stopped, and no
    // other question is up but the one about that.
    fn may_change(&self) -> bool {
        let iv = self.ivars();
        let Some(window) = iv.window.get() else {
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
                let mb = match template.and_then(|t| home.room(&t).map(|()| t.total)) {
                    Ok(total) => total.div_ceil(1_000_000),
                    Err(why) => return self.tell(cannot, &why),
                };
                (
                    "Start with the system of this version?".to_string(),
                    format!(
                        "{first}{stays}\n\nThe new system is empty, asks for a name and a passphrase, and takes \
                         {mb} MB of this Mac's disk. A folder that you share is in both, so files can go \
                         across through one."
                    ),
                    "Start New System",
                )
            }
            To::Kept(n) => {
                let kept = home.beside().into_iter().find(|(k, _)| *k == n);
                let Some((_, origin)) = kept else { return };
                if let Err(why) = home.whole(n) {
                    return self.tell(cannot, &why);
                }
                (
                    format!("Change to the system of {}?", told(&origin)),
                    format!("{first}{stays}"),
                    "Change",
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
        match to {
            To::Kept(n) => {
                let home = self.home().expect("the systems that are kept are in it");
                self.changed(&home.take(n));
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

    fn changed(&self, done: &Result<(), String>) {
        let iv = self.ivars();
        iv.leaving.set(Leaving::No);
        if let Some(window) = iv.window.get() {
            window.setTitle(&NSString::from_str(view::TITLE));
            window.makeKeyAndOrderFront(None);
        }
        self.fill_system_menu();
        match done {
            Ok(()) => {
                eprintln!("thylacine-mac: another system starts");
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
        let Err(why) = done else { return };
        eprintln!("thylacine-mac: {why}");
        if let (true, Some(window)) = (self.has_a_person(), self.ivars().window.get()) {
            let alert = alert(self.mtm(), "Sharing a folder", &why);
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
            if self.ivars().folders.is_some() {
                self.fill_folder_menu();
                let top = NSMenuItem::new(mtm);
                top.setSubmenu(Some(&self.ivars().folder_menu));
                bar.insertItem_atIndex(&top, 1);
            }
            if self.home().is_some() {
                let top = NSMenuItem::new(mtm);
                top.setSubmenu(Some(&self.ivars().system_menu));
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
        if self.has_a_person() {
            // Said by an app that may have no window yet, and nothing in the Dock.
            self.appear();
            let alert = alert(self.mtm(), "Thylacine could not start", why);
            alert.addButtonWithTitle(&NSString::from_str("Quit"));
            alert.runModal();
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

    // A display of the machine to show, which is started if it is this app's.
    fn display(&self) -> Result<Display, String> {
        match &self.ivars().source {
            Source::Attach(path) => {
                display::connect(Qemu::At(path.clone())).map_err(|e| e.to_string())
            }
            Source::Boot(boot) => self.start(boot),
            Source::Refused(why) => Err(why.clone()),
        }
    }

    fn start(&self, boot: &Boot) -> Result<Display, String> {
        let iv = self.ivars();
        let number = iv.starts.get() + 1;
        iv.starts.set(number);

        let pair = || UnixStream::pair().map_err(|e| format!("a socket for the machine: {e}"));
        let (display, its_display) = pair()?;
        let (monitor, its_monitor) = pair()?;
        let (console, its_console) = pair()?;
        let (said, its_words) = pair()?;
        let logs = boot.logs.get_or_init(|| Logs::open(&boot.log_dir));
        let keep = |name: &str, source: UnixStream| {
            Record::keep(name, source, &logs.path(name))
                .map_err(|e| format!("a reader for the {name}: {e}"))
        };
        // The console's is read for as long as the machine runs, whoever looks at it.
        let guests = keep("console", console)?;
        let said = keep("machine", said)?;

        let this = Arc::new(MainThreadBound::new(self.retain(), self.mtm()));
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
            &boot.machine.argv(),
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
        iv.running.replace(Some(Running {
            number,
            _helper: helper,
            said,
            console: guests,
            _awake: Awake::new(),
        }));
        Ok(shown)
    }

    // A signal that ends a program: a Quit, and the second one does not wait for the guest any more. A
    // timed run leaves its picture and its figures, as at its deadline.
    fn asked_to_quit(&self) {
        if self.ivars().leaving.get() == Leaving::Asked {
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
        let runs = iv.running.borrow().is_some() && !iv.paused.get();
        if iv.leaving.get() == Leaving::Over || !runs || view.overdue() {
            return false;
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
        // SAFETY: the block runs on this thread, whose run loop the timer is added to. All its common modes:
        // a run loop that waits for the answer to a Quit is in one of its own.
        let timer = unsafe {
            let timer = NSTimer::timerWithTimeInterval_repeats_block(1.0, true, &look);
            NSRunLoop::currentRunLoop().addTimer_forMode(&timer, NSRunLoopCommonModes);
            timer
        };
        if let Some(before) = self.ivars().looks.replace(Some(timer)) {
            before.invalidate();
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
        if let (Some(run), Some(view)) = (iv.running.take(), iv.view.get()) {
            view.halt_machine();
            drop(run);
        }
        self.change_now(to);
    }

    // The Quit that waits has its answer: the app ends, and with it a machine that is there still.
    fn leave(&self) {
        if self.ivars().leaving.replace(Leaving::Over) == Leaving::Asked {
            NSApplication::sharedApplication(self.mtm()).replyToApplicationShouldTerminate(true);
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
        if iv.running.borrow().as_ref().map(|r| r.number) != Some(number) {
            return;
        }
        let Some(run) = iv.running.take() else { return };
        let why = iv.view.get().and_then(|v| v.why_ended());
        let to = match iv.leaving.get() {
            Leaving::Changing(to) => Some(to),
            _ => None,
        };
        if why.as_deref() == Some("guest-shutdown") {
            eprintln!("thylacine-mac: the guest powered off");
            return match to {
                Some(to) => self.change_now(to),
                None => self.quit(),
            };
        }
        let why = stop_reason(why.as_deref(), run.said.last_words(LAST_LINE));
        if iv.leaving.get().waits() {
            eprintln!("thylacine-mac: the machine stopped before its guest had shut down: {why}");
            return match to {
                Some(to) => self.change_now(to),
                None => self.leave(),
            };
        }
        self.stopped(&why);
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
        if self.ivars().running.borrow().as_ref().map(|r| r.number) != Some(number) {
            return;
        }
        self.ivars().paused.set(true);
        let went_on = self.ivars().went_on.get();
        let again = went_on.is_some_and(|(n, at)| n == number && at.elapsed() < AT_ONCE);
        let still = if again { "still " } else { "" };
        eprintln!("thylacine-mac: the machine is {still}paused: {why}");
        if !self.has_a_person() {
            return;
        }
        // A disk that found out at a flush that it had no room is one QEMU does not try again.
        let what = if again {
            "If there is room by now, Thylacine cannot go on from here: quit and open it again. What \
             it wrote last may not be there then."
        } else {
            "Make room on the Mac's disk, and Thylacine goes on from where it was."
        };
        let why = format!("The Mac could not write to Thylacine's disk ({why}). {what}");
        let go_on = move |this: &Delegate| {
            let iv = this.ivars();
            iv.went_on.set(Some((number, Instant::now())));
            iv.paused.set(false);
            if let Some(view) = iv.view.get() {
                view.run_machine();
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

    // Ask something in a sheet on the window. It has two answers, and what follows each. A question that
    // is up already is taken back.
    fn ask(
        &self,
        what: &str,
        why: &str,
        first: (&str, impl Fn(&Delegate) + 'static),
        second: (&str, impl Fn(&Delegate) + 'static),
    ) {
        let iv = self.ivars();
        let Some(window) = iv.window.get() else {
            return;
        };
        // Nothing takes them now, and a captured pointer would be held over the question.
        self.let_go();
        self.take_back();
        eprintln!("thylacine-mac: the person is asked: {what}");
        let alert = alert(self.mtm(), what, why);
        alert.addButtonWithTitle(&NSString::from_str(first.0));
        alert.addButtonWithTitle(&NSString::from_str(second.0));
        let (this, first, second) = (self.retain(), first.1, second.1);
        let answer = RcBlock::new(move |button: NSModalResponse| {
            // Any other is no person's answer: this one was taken back.
            if button == NSAlertFirstButtonReturn {
                this.ivars().sheet.take();
                first(&this);
            } else if button == NSAlertSecondButtonReturn {
                this.ivars().sheet.take();
                second(&this);
            }
        });
        alert.beginSheetModalForWindow_completionHandler(window, Some(&answer));
        if let Some(title) = iv.answers.borrow_mut().pop_front() {
            press(&alert, &title);
        }
        iv.sheet.replace(Some(alert));
    }

    // The question that is up goes without an answer.
    fn take_back(&self) {
        let iv = self.ivars();
        if let (Some(window), Some(asked)) = (iv.window.get(), iv.sheet.take()) {
            window.endSheet_returnCode(&asked.window(), NSModalResponseAbort);
        }
    }

    // A test's choice of a menu's item, as a person's reaches it, by how its title begins.
    fn choose_next(&self) {
        let Some(title) = self.ivars().choices.borrow_mut().pop_front() else {
            return eprintln!("thylacine-mac: SIGUSR1: there is no --choose left");
        };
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

    fn restart(&self) {
        let (Some(view), Source::Boot(boot)) = (self.ivars().view.get(), &self.ivars().source)
        else {
            return;
        };
        match self.start(boot) {
            Ok(display) => {
                view.show(display);
                view.run_machine();
            }
            Err(e) => {
                // Asked again once the sheet that was just answered has gone.
                let this = MainThreadBound::new(self.retain(), self.mtm());
                DispatchQueue::main().exec_async(move || {
                    let mtm = MainThreadMarker::new().expect("the main queue's thread");
                    this.get(mtm).stopped(&e);
                });
            }
        }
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

// When a system was made and by which version, as a person reads it.
fn told(origin: &Origin) -> String {
    let since = origin.made.duration_since(SystemTime::UNIX_EPOCH);
    let date = NSDate::dateWithTimeIntervalSince1970(since.unwrap_or_default().as_secs_f64());
    let date = NSDateFormatter::localizedStringFromDate_dateStyle_timeStyle(
        &date,
        NSDateFormatterStyle::MediumStyle,
        NSDateFormatterStyle::ShortStyle,
    );
    match origin.app.as_str() {
        "" => date.to_string(),
        app => format!("{date} (version {app})"),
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
    action: objc2::runtime::Sel,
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
        &[item(
            mtm,
            "Quit Thylacine",
            sel!(terminate:),
            "q",
            NSEventModifierFlags::Command,
        )],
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
        ],
    );
    bar
}

const USAGE: &str = "usage: thylacine-mac [--home <directory> | --boot <build directory> | --attach <qmp socket>]
  a machine of its own: [--cpus <n>] [--memory <MiB>] [--silent] [--gl] [--logs <directory>] [--boot-word <word>]...
    [--print-machine] [--answer <button>]... [--choose <menu item>]...
  the window: [--stats] [--no-activate] [--exit-after <s>] [--dump <ppm>] [--resize-to <w>x<h>] [--scripted-input]
    [--scripted-bar] [--scripted-capture] [--scripted-hold] [--scripted-click <x>,<y>] [--scripted-captured-click <x>,<y>,<dx>,<dy>]
  the line to the Mac: [--mac-line <socket>] [--share <name>=<path>[:ro]]... [--line-log <path>]
    [--snarf-memory <text>] [--line-once]";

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
    let ends = block_ends();
    more_files();
    let args: Vec<String> = std::env::args().collect();
    let mut qmp = None;
    let mut opts = Options::default();
    let mut activate = true;
    let mut mac_line: Option<PathBuf> = None;
    let mut shares = Vec::new();
    let mut line_log: Option<PathBuf> = None;
    let mut memory_snarf: Option<String> = None;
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
            option @ ("--cpus" | "--memory" | "--boot-word" | "--logs" | "--answer" | "--choose") => {
                let given = args.get(i + 1);
                match (option, given) {
                    // The kernel brings up no more (DTB_MAX_CPUS).
                    ("--cpus", n) => cpus = number(option, n, 1..=8),
                    ("--memory", n) => memory_mib = number(option, n, 256..=65536),
                    ("--boot-word", Some(w)) => words.push(w.clone()),
                    ("--logs", Some(d)) => logs = Some(PathBuf::from(d)),
                    ("--answer", Some(button)) => answers.push_back(button.clone()),
                    ("--choose", Some(title)) => choices.push_back(title.clone()),
                    _ => fail(format!("{option} takes a value")),
                }
                boot_option = Some(option);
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
        match install::own(home) {
            Ok((home, template)) => {
                first_run = template;
                Some((Guest::in_dir(&home.system()), Some(Arc::new(home))))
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
    let line_option =
        !shares.is_empty() || line_log.is_some() || memory_snarf.is_some() || line_once;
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
            Some(Boot {
                machine,
                log_dir,
                logs: OnceCell::new(),
                line_dir,
                home,
            })
        }
        None => {
            if let (Some(option), None) = (boot_option, &refused) {
                fail(format!("{option} is for a machine this app starts"));
            }
            None
        }
    };
    let line = match (mac_line, &folders) {
        (Some(socket), Some(all)) => {
            let log = match interop::Log::open(line_log.as_deref()) {
                Ok(l) => Arc::new(l),
                Err(e) => {
                    if let Some(dir) = boot.as_ref().and_then(|b| b.line_dir.as_ref()) {
                        dir.remove();
                    }
                    fail(format!("--line-log: {e}"));
                }
            };
            let pasteboard: Arc<dyn interop::Pasteboard> = match memory_snarf {
                Some(text) => Arc::new(interop::MemoryPasteboard::new(&text)),
                None => Arc::new(interop::SystemPasteboard),
            };
            Some((
                interop::Config {
                    socket,
                    shares: all.shares(),
                    once: line_once,
                },
                pasteboard,
                log,
            ))
        }
        _ => {
            if line_option && refused.is_none() {
                eprintln!("thylacine-mac: --share, --line-log, --snarf-memory and --line-once need a line to the Mac: --attach alone has none");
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
            folder_menu: NSMenu::initWithTitle(NSMenu::alloc(mtm), &NSString::from_str("Folders")),
            system_menu: NSMenu::initWithTitle(NSMenu::alloc(mtm), &NSString::from_str("System")),
            bar: OnceCell::new(),
            running: RefCell::new(None),
            starts: Cell::new(0),
            sheet: RefCell::new(None),
            paused: Cell::new(false),
            went_on: Cell::new(None),
            leaving: Cell::new(Leaving::No),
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
    app.run();
}
