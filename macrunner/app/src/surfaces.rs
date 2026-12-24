// The surfaces a machine's OpenGL frames come in (macrunner/qemu-patches, ui/iosurface-frames.m). The
// helper sends each one once, with a number, on its connection to this app (helper.rs). From then on QEMU
// tells the display a frame by the number of the surface it is in, and leaves that surface alone until it
// is given back (display.rs). The two ways are not ordered against each other.
use std::collections::BTreeMap;
use std::sync::{mpsc, Arc, Condvar, Mutex};
use std::time::Duration;

use objc2_core_foundation::CFRetained;
use objc2_io_surface::IOSurfaceRef;

/// A picture in memory that the helper, this app and the graphics chip all have.
pub struct Surface(CFRetained<IOSurfaceRef>);
// SAFETY: IOSurface's calls, and the counting of its references, are for any thread. What is in the
// surface is one side's at a time: a Frame is this side's turn.
unsafe impl Send for Surface {}
unsafe impl Sync for Surface {}

const BGRA: u32 = u32::from_be_bytes(*b"BGRA");

impl Surface {
    pub fn new(surface: CFRetained<IOSurfaceRef>) -> Surface {
        Surface(surface)
    }
    pub fn io(&self) -> &IOSurfaceRef {
        &self.0
    }
    /// Whether it is one picture of that many pixels, four bytes each: blue, green, red, alpha.
    pub fn is(&self, w: u32, h: u32) -> bool {
        self.0.width() == w as usize
            && self.0.height() == h as usize
            && self.0.pixel_format() == BGRA
            && self.0.plane_count() == 0
            && self.0.bytes_per_row() >= w as usize * 4
    }
}

#[derive(Default)]
struct Held {
    first: u32, // those with a lower number are not used again
    by_number: BTreeMap<u32, Arc<Surface>>,
}

/// The surfaces of one machine.
#[derive(Default)]
pub struct Surfaces {
    held: Mutex<Held>,
    came: Condvar,
}

pub enum Found {
    Here(Arc<Surface>),
    /// It is not used again: the guest has set another size since.
    Over,
    Missing,
}

impl Surfaces {
    /// Surface `id` has come, and those numbered below `first` are let go of. The guest decides how
    /// often its size changes, so what is kept must not grow with that.
    pub fn add(&self, id: u32, first: u32, surface: Surface) {
        let mut held = self.held.lock().unwrap();
        held.first = held.first.max(first);
        held.by_number.insert(id, Arc::new(surface));
        let first = held.first;
        held.by_number.retain(|id, _| *id >= first);
        self.came.notify_all();
    }

    /// Surface `id`, waited for up to `limit` if it is still on its way.
    pub fn find(&self, id: u32, limit: Duration) -> Found {
        let (held, _) = self
            .came
            .wait_timeout_while(self.held.lock().unwrap(), limit, |held| {
                id >= held.first && !held.by_number.contains_key(&id)
            })
            .unwrap();
        match held.by_number.get(&id) {
            Some(surface) => Found::Here(surface.clone()),
            None if id < held.first => Found::Over,
            None => Found::Missing,
        }
    }
}

/// A frame: what is in a surface until that is given back, which is when this is dropped.
pub struct Frame {
    id: u32,
    pub surface: Arc<Surface>,
    back: mpsc::Sender<u32>,
}

impl Frame {
    pub fn new(id: u32, surface: Arc<Surface>, back: mpsc::Sender<u32>) -> Frame {
        Frame { id, surface, back }
    }
}

impl Drop for Frame {
    fn drop(&mut self) {
        // Nobody is left to take it back once QEMU has ended.
        self.back.send(self.id).ok();
    }
}

#[cfg(test)]
pub mod tests {
    use super::*;
    use objc2_core_foundation::{CFDictionary, CFNumber, CFString};
    use objc2_io_surface::{
        kIOSurfaceBytesPerElement, kIOSurfaceHeight, kIOSurfacePixelFormat, kIOSurfaceWidth,
        IOSurfaceLockOptions,
    };
    use std::time::Instant;

    /// A surface as the helper makes one, every byte of it `v`.
    pub fn surface(w: u32, h: u32, v: u8) -> Surface {
        let number = |n: u32| CFNumber::new_i32(n as i32);
        // SAFETY: the framework's own constants.
        let keys: [&CFString; 4] = unsafe {
            [
                kIOSurfaceWidth,
                kIOSurfaceHeight,
                kIOSurfaceBytesPerElement,
                kIOSurfacePixelFormat,
            ]
        };
        let values = [number(w), number(h), number(4), number(BGRA)];
        let values: Vec<&CFNumber> = values.iter().map(|v| &**v).collect();
        let properties = CFDictionary::from_slices(&keys, &values);
        // SAFETY: strings to numbers, as the properties of a surface are.
        let made = unsafe { IOSurfaceRef::new(properties.as_opaque()) };
        let surface = Surface::new(made.expect("a surface"));
        write(&surface, v);
        surface
    }

    fn with_bytes<T>(surface: &Surface, what: impl FnOnce(&mut [u8]) -> T) -> T {
        let io = surface.io();
        // SAFETY: locked, the surface's memory is this process's to read and write, and it is its
        // rows long.
        unsafe {
            assert_eq!(io.lock(IOSurfaceLockOptions(0), std::ptr::null_mut()), 0);
            let bytes = std::slice::from_raw_parts_mut(
                io.base_address().as_ptr() as *mut u8,
                io.bytes_per_row() * io.height(),
            );
            let out = what(bytes);
            assert_eq!(io.unlock(IOSurfaceLockOptions(0), std::ptr::null_mut()), 0);
            out
        }
    }
    pub fn write(surface: &Surface, v: u8) {
        with_bytes(surface, |bytes| bytes.fill(v));
    }
    pub fn all_are(surface: &Surface, v: u8) -> bool {
        with_bytes(surface, |bytes| bytes.iter().all(|b| *b == v))
    }

    const NOW: Duration = Duration::ZERO;
    const LONG: Duration = Duration::from_secs(20);

    fn width(found: Found) -> Option<usize> {
        match found {
            Found::Here(s) => Some(s.io().width()),
            _ => None,
        }
    }

    #[test]
    fn a_surface_is_the_picture_it_says_it_is() {
        let s = surface(20, 10, 0);
        assert!(s.is(20, 10));
        assert!(!s.is(10, 20));
        assert!(!s.is(20, 11));
        assert!(!s.is(0, 0));
    }

    #[test]
    fn a_surface_is_found_by_its_number_when_it_has_come() {
        let all = Arc::new(Surfaces::default());
        all.add(1, 1, surface(16, 4, 0));
        all.add(2, 1, surface(32, 4, 0));
        assert_eq!(width(all.find(1, NOW)), Some(16));
        assert_eq!(width(all.find(2, NOW)), Some(32));
        assert!(matches!(all.find(3, NOW), Found::Missing));
        // One told of before it has come is waited for, and no longer than it takes.
        let later = all.clone();
        let sender = std::thread::spawn(move || {
            std::thread::sleep(Duration::from_millis(50));
            later.add(3, 1, surface(48, 4, 0));
        });
        let begun = Instant::now();
        assert_eq!(width(all.find(3, LONG)), Some(48));
        assert!(begun.elapsed() < LONG);
        sender.join().unwrap();
    }

    #[test]
    fn surfaces_that_are_not_used_again_are_let_go_of() {
        let all = Surfaces::default();
        let mut gone = Vec::new();
        for first in [1, 4, 7] {
            for id in first..first + 3 {
                all.add(id, first, surface(first * 16, 4, 0));
                let Found::Here(s) = all.find(id, NOW) else {
                    panic!("{id} has come");
                };
                gone.push(Arc::downgrade(&s));
            }
        }
        // The guest changed its size twice, and what the middle size had was never shown.
        assert_eq!(gone.iter().filter(|s| s.upgrade().is_some()).count(), 3);
        // A late frame in one of the old is known for that at once.
        let begun = Instant::now();
        assert!(matches!(all.find(6, LONG), Found::Over));
        assert!(begun.elapsed() < LONG);
        assert_eq!(width(all.find(7, NOW)), Some(7 * 16));
        // One that comes late, after its size is over, is not kept.
        all.add(5, 4, surface(64, 4, 0));
        assert!(matches!(all.find(5, NOW), Found::Over));
    }

    #[test]
    fn a_frame_is_given_back_once_and_when_its_last_holder_lets_go() {
        let (back, given_back) = mpsc::channel();
        let frame = Arc::new(Frame::new(9, Arc::new(surface(16, 4, 0)), back));
        let other = frame.clone();
        drop(frame);
        assert!(given_back.try_recv().is_err());
        drop(other);
        assert_eq!(given_back.try_iter().collect::<Vec<_>>(), [9]);
    }
}
