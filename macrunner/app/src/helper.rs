// The hidden helper: QEMU as the XPC service in the app's bundle (docs/MAC-RUNNER.md 4.1). One
// message starts a machine (its shape is in macrunner/qemu-patches, system/main-xpc.c), launchd runs
// the process, and it ends when the machine does, when this app does, or when the Helper is dropped.
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::os::fd::{AsRawFd, OwnedFd};
use std::ptr::NonNull;
use std::sync::atomic::{AtomicU8, Ordering};
use std::sync::{mpsc, Arc};
use std::time::Duration;

use block2::{Block, RcBlock};
use objc2_core_foundation::CFRetained;
use objc2_io_surface::IOSurfaceRef;

use crate::install::{self, Sum};
use crate::surfaces::{Surface, Surfaces};

/// The service's bundle identifier (macrunner/helper/Info.plist).
const SERVICE: &CStr = c"org.thylacine.mac.vmm";
/// How long the service may take to answer the message that starts a machine, which it does before
/// QEMU looks at its arguments. launchd may hold a program back that ran for a moment only, for ten
/// seconds, and macOS looks a new one over before its first run.
const ANSWER: Duration = Duration::from_secs(20);

/// Which helper is in the bundle: the sum of its program. A machine that was put away goes on in the
/// same one or in none, because another QEMU may lay a machine out differently.
pub fn build() -> Result<String, String> {
    let program = "XPCServices/thylacine-vmm.xpc/Contents/MacOS/thylacine-vmm";
    let program = install::contents()?.join(program);
    Sum::of_file(&program).map_err(|e| format!("{}: {e}", program.display()))
}

type Object = *mut c_void;

#[repr(C)]
struct Opaque {
    _private: [u8; 0],
}

extern "C" {
    static _xpc_type_error: Opaque;
    static _xpc_type_dictionary: Opaque;
    static _xpc_error_key_description: *const c_char;

    fn xpc_get_type(object: Object) -> *const Opaque;
    fn xpc_retain(object: Object) -> Object;
    fn xpc_release(object: Object);
    fn xpc_connection_create(name: *const c_char, queue: *mut c_void) -> Object;
    fn xpc_connection_set_event_handler(connection: Object, handler: &Block<dyn Fn(Object)>);
    fn xpc_connection_activate(connection: Object);
    fn xpc_connection_cancel(connection: Object);
    fn xpc_connection_send_message_with_reply(
        connection: Object,
        message: Object,
        queue: *mut c_void,
        handler: &Block<dyn Fn(Object)>,
    );
    fn xpc_dictionary_create(
        keys: *const *const c_char,
        values: *const Object,
        count: usize,
    ) -> Object;
    fn xpc_dictionary_set_value(dictionary: Object, key: *const c_char, value: Object);
    fn xpc_dictionary_set_fd(dictionary: Object, key: *const c_char, fd: c_int);
    fn xpc_dictionary_set_bool(dictionary: Object, key: *const c_char, value: bool);
    fn xpc_dictionary_get_string(dictionary: Object, key: *const c_char) -> *const c_char;
    fn xpc_dictionary_get_uint64(dictionary: Object, key: *const c_char) -> u64;
    fn xpc_dictionary_get_value(dictionary: Object, key: *const c_char) -> Object;
    fn xpc_array_create(objects: *const Object, count: usize) -> Object;
    fn xpc_array_set_string(array: Object, index: usize, string: *const c_char);
}
#[link(name = "IOSurface", kind = "framework")]
extern "C" {
    fn IOSurfaceLookupFromXPCObject(object: Object) -> Option<NonNull<IOSurfaceRef>>;
}
const ARRAY_APPEND: usize = usize::MAX;

/// An object this side made or was handed, released when it goes out of use.
struct Owned(Object);
// SAFETY: XPC's objects may be used from any thread, and their references are counted for that.
unsafe impl Send for Owned {}
impl Drop for Owned {
    fn drop(&mut self) {
        // SAFETY: the one reference this value stands for.
        unsafe { xpc_release(self.0) }
    }
}
impl Owned {
    fn dictionary() -> Owned {
        // SAFETY: no keys and no values.
        Owned(unsafe { xpc_dictionary_create(std::ptr::null(), std::ptr::null(), 0) })
    }
    fn set(&self, key: &CStr, value: &Owned) {
        // SAFETY: self is a dictionary, which takes its own reference to the value.
        unsafe { xpc_dictionary_set_value(self.0, key.as_ptr(), value.0) }
    }
    fn set_fd(&self, key: &CStr, fd: &OwnedFd) {
        // SAFETY: self is a dictionary, which keeps a duplicate of the descriptor.
        unsafe { xpc_dictionary_set_fd(self.0, key.as_ptr(), fd.as_raw_fd()) }
    }
    fn is(&self, kind: &'static Opaque) -> bool {
        // SAFETY: any XPC object has a type.
        unsafe { std::ptr::eq(xpc_get_type(self.0), kind) }
    }
    // SAFETY of the caller: self is a dictionary, or an error, which is one too.
    unsafe fn string(&self, key: *const c_char) -> Option<String> {
        let s = xpc_dictionary_get_string(self.0, key);
        (!s.is_null()).then(|| CStr::from_ptr(s).to_string_lossy().into_owned())
    }
}

fn text(s: &str) -> Result<CString, String> {
    CString::new(s).map_err(|_| format!("{s:?} has a NUL in it"))
}

// The surface a message brings, its number, and the first number that is still in use
// (macrunner/qemu-patches, system/main-xpc.c).
// SAFETY of the caller: the message is a dictionary, and stays one for the length of the call.
unsafe fn surface_in(message: Object) -> Option<(u32, u32, Surface)> {
    let number = |key: &CStr| u32::try_from(xpc_dictionary_get_uint64(message, key.as_ptr())).ok();
    let object = xpc_dictionary_get_value(message, c"surface".as_ptr());
    if object.is_null() {
        return None;
    }
    // A reference of its own, which is this side's.
    let surface = CFRetained::from_raw(IOSurfaceLookupFromXPCObject(object)?);
    Some((number(c"id")?, number(c"first")?, Surface::new(surface)))
}

// Where a machine is, for the one word of its end.
const STARTING: u8 = 0;
const RUNNING: u8 = 1; // it was taken, and its end is to be told
const OVER: u8 = 2;

pub struct Helper {
    connection: Owned,
    state: Arc<AtomicU8>,
    // The connection holds the block too; this is only the reference it was given from.
    _handler: RcBlock<dyn Fn(Object)>,
}

impl Helper {
    /// Start a machine: QEMU's arguments, the sockets they name, and where QEMU's own words go.
    /// What its OpenGL frames come in is put into `surfaces`.
    /// `gone` is called once, when the process has ended after a start that was taken, unless the
    /// Helper was dropped first. It is called on a thread of XPC's, or on this one before `start`
    /// returns if the process has ended by then.
    pub fn start(
        args: &[String],
        sockets: &[(&str, OwnedFd)],
        log: OwnedFd,
        surfaces: Arc<Surfaces>,
        gone: impl Fn() + Send + Sync + 'static,
    ) -> Result<Helper, String> {
        let message = Owned::dictionary();
        // SAFETY: no objects.
        let argv = Owned(unsafe { xpc_array_create(std::ptr::null(), 0) });
        for arg in args {
            let arg = text(arg)?;
            // SAFETY: argv is an array, which copies the string.
            unsafe { xpc_array_set_string(argv.0, ARRAY_APPEND, arg.as_ptr()) }
        }
        message.set(c"argv", &argv);
        let fds = Owned::dictionary();
        for (name, fd) in sockets {
            fds.set_fd(&text(name)?, fd);
        }
        message.set(c"fds", &fds);
        message.set_fd(c"log", &log);

        // The connection is sent surfaces, and an error: the process ended, or was never there.
        let state = Arc::new(AtomicU8::new(STARTING));
        let gone = Arc::new(gone);
        let (at, tell) = (state.clone(), gone.clone());
        let handler: RcBlock<dyn Fn(Object)> = RcBlock::new(move |event: Object| {
            // SAFETY: the event is XPC's for the length of the call, and what kind it is is asked
            // before it is read.
            let (error, surface) = unsafe {
                let kind = xpc_get_type(event);
                let message = std::ptr::eq(kind, &_xpc_type_dictionary);
                (
                    std::ptr::eq(kind, &_xpc_type_error),
                    message.then(|| surface_in(event)).flatten(),
                )
            };
            if let Some((id, first, surface)) = surface {
                surfaces.add(id, first, surface);
            }
            if error && at.swap(OVER, Ordering::AcqRel) == RUNNING {
                tell();
            }
        });
        // SAFETY: a name, and no queue of ours. The connection is given its handler before it runs.
        let connection = unsafe {
            let c = Owned(xpc_connection_create(
                SERVICE.as_ptr(),
                std::ptr::null_mut(),
            ));
            xpc_connection_set_event_handler(c.0, &handler);
            xpc_connection_activate(c.0);
            c
        };
        let helper = Helper {
            connection,
            state,
            _handler: handler,
        };
        let (tx, answered) = mpsc::channel();
        // One that comes when nobody waits any more is released here.
        let heard: RcBlock<dyn Fn(Object)> = RcBlock::new(move |reply: Object| {
            // SAFETY: the reply is XPC's for the length of the call, and this reference is ours.
            tx.send(Owned(unsafe { xpc_retain(reply) })).ok();
        });
        // SAFETY: a live connection, a dictionary, no queue of ours, and a block XPC copies.
        unsafe {
            xpc_connection_send_message_with_reply(
                helper.connection.0,
                message.0,
                std::ptr::null_mut(),
                &heard,
            )
        };
        let Ok(reply) = answered.recv_timeout(ANSWER) else {
            return Err(format!(
                "no answer from {} in {} s",
                SERVICE.to_string_lossy(),
                ANSWER.as_secs()
            ));
        };
        // SAFETY: the two types are XPC's own, and an error is read by the key it has.
        let refused = unsafe {
            if reply.is(&_xpc_type_dictionary) {
                reply.string(c"error".as_ptr())
            } else if reply.is(&_xpc_type_error) {
                let why = reply.string(_xpc_error_key_description);
                Some(format!(
                    "no answer from {}: {}",
                    SERVICE.to_string_lossy(),
                    why.unwrap_or_default()
                ))
            } else {
                Some("an answer of no known kind".into())
            }
        };
        if let Some(why) = refused {
            return Err(why);
        }
        helper.await_end();
        // A machine that ends at once may be gone before its reply is read.
        let was =
            helper
                .state
                .compare_exchange(STARTING, RUNNING, Ordering::AcqRel, Ordering::Acquire);
        if was.is_err() {
            gone();
        }
        Ok(helper)
    }

    // A message the helper leaves unanswered for as long as it runs. macOS gives a service that owes
    // an answer what it gives the app that waits for it; one that owes none is background work, on
    // the slow cores, however busy it is: in two minutes a guest did a quarter of the start that takes it
    // a minute and a half.
    fn await_end(&self) {
        let message = Owned::dictionary();
        // The end of the process comes here too, and is told by the connection's own handler.
        let ended: RcBlock<dyn Fn(Object)> = RcBlock::new(|_: Object| {});
        // SAFETY: a live connection, a dictionary, no queue of ours, and a block XPC copies.
        unsafe {
            xpc_dictionary_set_bool(message.0, c"wait".as_ptr(), true);
            xpc_connection_send_message_with_reply(
                self.connection.0,
                message.0,
                std::ptr::null_mut(),
                &ended,
            );
        }
    }
}

/// Nobody can have the machine run on: the app has let go of it for good. Its QEMU has ended, or does so as
/// soon as it hears of that.
pub struct Ended(());

impl Helper {
    pub fn end(self) -> Ended {
        Ended(())
    }
}

#[cfg(test)]
impl Ended {
    pub fn of_a_test() -> Ended {
        Ended(())
    }
}

impl Drop for Helper {
    fn drop(&mut self) {
        self.state.store(OVER, Ordering::Release);
        // SAFETY: a live connection. The helper sees its end, and ends the machine.
        unsafe { xpc_connection_cancel(self.connection.0) }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_service_that_is_not_there_is_said_at_once() {
        // The tests' program is in no bundle.
        let log = std::fs::File::open("/dev/null").unwrap();
        let begun = std::time::Instant::now();
        let gone = || panic!("a machine that never was has ended");
        let why = Helper::start(&["-S".into()], &[], log.into(), Arc::default(), gone)
            .err()
            .unwrap();
        assert!(
            why.starts_with("no answer from org.thylacine.mac.vmm: "),
            "{why}"
        );
        assert!(begun.elapsed() < ANSWER / 2);
    }
}
