// The guest's screen as a view: a CAMetalLayer that shows the scanout, and the keys and pointer of
// whoever has the window. All of it runs on the main thread; the display thread only marks damage.
use std::cell::{Cell, OnceCell, RefCell};
use std::collections::HashSet;
use std::ptr::NonNull;
use std::rc::Rc;
use std::sync::atomic::Ordering;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use block2::RcBlock;
use objc2::rc::Retained;
use objc2::runtime::{AnyObject, ProtocolObject};
use objc2::{define_class, msg_send, sel, AnyThread, DefinedClass, MainThreadOnly, Message};
use objc2_app_kit::{
    NSApplication, NSBackingStoreType, NSBitmapFormat, NSBitmapImageRep, NSControlStateValueOff,
    NSControlStateValueOn, NSCursor, NSDeviceRGBColorSpace, NSEvent, NSEventModifierFlags,
    NSEventTrackingRunLoopMode, NSEventType, NSGraphicsContext, NSImage, NSMenu, NSMenuDidBeginTrackingNotification, NSMenuItem,
    NSResponder, NSScreen, NSView, NSWindow, NSWindowDidResignKeyNotification, NSWindowStyleMask,
};
use objc2_core_foundation::{CGPoint, CGSize};
use objc2_core_graphics::{
    kCGColorSpaceSRGB, CGAssociateMouseAndMouseCursorPosition, CGColorSpace, CGError, CGEvent,
    CGEventField, CGEventFlags, CGEventType, CGMouseButton, CGScrollEventUnit,
    CGWarpMouseCursorPosition,
};
use objc2_foundation::{
    ns_string, MainThreadMarker, NSArray, NSDate, NSNotificationCenter, NSObject, NSObjectProtocol, NSPoint,
    NSProcessInfo, NSRect, NSRunLoop, NSRunLoopCommonModes, NSSize, NSString, NSTimer,
};
use objc2_metal::{
    MTLBlendFactor, MTLClearColor, MTLCommandBuffer, MTLCommandEncoder, MTLCommandQueue,
    MTLCreateSystemDefaultDevice, MTLDevice, MTLLibrary, MTLLoadAction, MTLOrigin, MTLPixelFormat,
    MTLPrimitiveType, MTLRegion, MTLRenderCommandEncoder, MTLRenderPassDescriptor,
    MTLRenderPipelineDescriptor, MTLRenderPipelineState, MTLSamplerDescriptor,
    MTLSamplerMinMagFilter, MTLSamplerState, MTLScissorRect, MTLSize, MTLStorageMode,
    MTLStoreAction, MTLTexture, MTLTextureDescriptor, MTLTextureSwizzle, MTLTextureSwizzleChannels,
    MTLTextureUsage, MTLViewport,
};
use objc2_quartz_core::{CADisplayLink, CALayer, CAMetalDrawable, CAMetalLayer};

use crate::display::{pixels, Display, Input, Memory, Order, Pixels, Place, Pointer, Rect, UiInfo};
use crate::keymap;
use crate::layout;
use crate::saved::Free;
use crate::script::{Hand, Mouse, Step};
use crate::surfaces::{Frame, Surface};

const SHADERS: &str = r#"
#include <metal_stdlib>
using namespace metal;
struct V { float4 pos [[position]]; float2 uv; };
vertex V vs(uint vid [[vertex_id]]) {
    float2 p = float2((vid << 1) & 2, vid & 2);
    V o;
    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);
    o.uv = float2(p.x, 1.0 - p.y);
    return o;
}
fragment float4 fs(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return float4(t.sample(s, in.uv).rgb, 1.0);
}
fragment float4 fp(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, in.uv);
}
"#;

struct Renderer {
    device: Retained<ProtocolObject<dyn MTLDevice>>,
    queue: Retained<ProtocolObject<dyn MTLCommandQueue>>,
    pipeline: Retained<ProtocolObject<dyn MTLRenderPipelineState>>,
    over: Retained<ProtocolObject<dyn MTLRenderPipelineState>>, // lays the guest's pointer on the picture
    pointer: Option<Drawn>,
    nearest: Retained<ProtocolObject<dyn MTLSamplerState>>,
    linear: Retained<ProtocolObject<dyn MTLSamplerState>>,
    layer: Retained<CAMetalLayer>,
    texture: Option<Texture>,
    frame: Option<Arc<Frame>>, // whose the texture is, if it is a surface's
    surfaces: Vec<(Arc<Surface>, Texture)>,
    serial: u64,
    tex_size: (u32, u32),
    tex_order: Order,
    drawable_size: (u32, u32),
    way: Way,
}

// How the picture came here.
#[derive(Clone, Copy, Debug, PartialEq)]
enum Way {
    Messages, // in what QEMU sent
    Mapped,   // read from QEMU's memory
    Surface,  // not copied: the texture is what OpenGL drew into
}
impl Way {
    fn said(self) -> &'static str {
        match self {
            Way::Messages => "in the messages",
            Way::Mapped => "mapped",
            Way::Surface => "on a surface",
        }
    }
}

type Texture = Retained<ProtocolObject<dyn MTLTexture>>;

// The guest's pointer as the picture's pass draws it, which it does while the Mac's is held: the
// guest moves its own then, and the Mac's shows nothing of where.
struct Drawn {
    image: Arc<Pointer>,
    texture: Texture,
    at: (i32, i32), // the guest pixel the hot spot is on
}

// A BGRA texture takes a pixel's four bytes as blue, green, red and alpha, in that order. This is
// which of them each colour is read from when the frame's bytes are in another order.
fn swizzle(order: Order) -> MTLTextureSwizzleChannels {
    use MTLTextureSwizzle as From;
    let (red, green, blue) = match order {
        Order::Bgrx => (From::Red, From::Green, From::Blue),
        Order::Rgbx => (From::Blue, From::Green, From::Red),
        Order::Xrgb => (From::Green, From::Red, From::Alpha),
        Order::Xbgr => (From::Alpha, From::Red, From::Green),
    };
    MTLTextureSwizzleChannels {
        red,
        green,
        blue,
        alpha: From::One,
    }
}

#[derive(Default)]
pub struct Stats {
    pub frames: u64,
    pub uploads: u64,
    pub upload_px: u64,
    pub upload_us: u64,
    pub upload_us_max: u64,
    pub frame_us: u64,
    pub frame_us_max: u64,
}
impl Stats {
    fn add(&mut self, o: &Stats) {
        self.frames += o.frames;
        self.uploads += o.uploads;
        self.upload_px += o.upload_px;
        self.upload_us += o.upload_us;
        self.upload_us_max = self.upload_us_max.max(o.upload_us_max);
        self.frame_us += o.frame_us;
        self.frame_us_max = self.frame_us_max.max(o.frame_us_max);
    }
    fn line(&self) -> String {
        format!(
            "{} frames, {} uploads, {} px, upload avg {} us max {} us, frame avg {} us max {} us",
            self.frames,
            self.uploads,
            self.upload_px,
            self.upload_us / self.uploads.max(1),
            self.upload_us_max,
            self.frame_us / self.frames.max(1),
            self.frame_us_max
        )
    }
}

// How long the view's size must have stood before the guest is told it, in seconds. Each size told
// is a mode the guest sets.
const SETTLE: f64 = 0.25;

// A trackpad reports a scroll in points and a wheel in notches; the guest's wheel only has notches.
const POINTS_PER_NOTCH: f64 = 10.0;
const NOTCHES_PER_EVENT: f64 = 8.0;

// The whole notches a scroll of `dy` completes, carrying what is left in `acc`. Positive is up.
fn notches(acc: &mut f64, dy: f64, precise: bool) -> i32 {
    if !precise {
        return if dy > 0.0 {
            1
        } else if dy < 0.0 {
            -1
        } else {
            0
        };
    }
    if *acc * dy < 0.0 {
        *acc = 0.0; // the fingers turned round: what was owed the other way is dropped
    }
    *acc += dy;
    let n = (*acc / POINTS_PER_NOTCH)
        .trunc()
        .clamp(-NOTCHES_PER_EVENT, NOTCHES_PER_EVENT);
    *acc -= n * POINTS_PER_NOTCH;
    if acc.abs() >= POINTS_PER_NOTCH {
        *acc = 0.0; // a fling past the bound is not replayed afterwards
    }
    n as i32
}

// Where a tw x th picture goes in an area of w x h pixels that shows all of it, centred:
// (x, y, width, height, scale), from the top left, a rectangle of whole pixels inside the area. The
// drawing and the pointer both take the picture's place from here, and stretch the picture over
// that rectangle; the scale is the one the picture was placed for.
//
// A guest that cannot make a mode of the view's size makes one of that size over a whole number and
// drops the remainder, so the view is that many times its picture and a few pixels more. Filling the
// view would filter every pixel of the picture to make it at most one of its own pixels larger. So
// where the whole scale below the filling one comes that close, the picture is drawn at it, on the
// area's pixels, and what is left over is a bar.
fn fit(tw: f64, th: f64, w: f64, h: f64) -> Option<(f64, f64, f64, f64, f64)> {
    if tw <= 0.0 || th <= 0.0 || w <= 0.0 || h <= 0.0 {
        return None;
    }
    let fill = (w / tw).min(h / th);
    let whole = fill.floor();
    // (fill - whole) * t <= whole, t the picture's longer side, as products: whole numbers of
    // pixels are compared exactly.
    let t = tw.max(th);
    let near = w * t <= whole * (t + 1.0) * tw || h * t <= whole * (t + 1.0) * th;
    let (vw, vh, scale) = if whole >= 1.0 && near {
        (tw * whole, th * whole, whole)
    } else if w * th <= h * tw {
        // Filled: the side that bounds the scale takes all of the area's, exactly, and the other
        // the nearest whole number of pixels, which is never more than the area has.
        (w, (th * w / tw).round().max(1.0), fill)
    } else {
        ((tw * h / th).round().max(1.0), h, fill)
    };
    let (x, y) = (((w - vw) / 2.0).floor(), ((h - vh) / 2.0).floor());
    Some((x, y, vw, vh, scale))
}

// The picture's place in a view of bw x bh points at `s` pixels to a point, as AppKit counts:
// (x, y, width, height) in points from the bottom left, and the points a guest pixel takes. It is
// found in the drawable's pixels, as the drawing finds it, so that a bar one pixel high is a bar to
// the pointer too.
fn place(tw: u32, th: u32, bw: f64, bh: f64, s: f64) -> Option<(f64, f64, f64, f64, f64)> {
    if s <= 0.0 {
        return None;
    }
    let (w, h) = (pixels(bw, s) as f64, pixels(bh, s) as f64);
    let (x, y, vw, vh, scale) = fit(tw as f64, th as f64, w, h)?;
    Some((x / s, (h - y - vh) / s, vw / s, vh / s, scale / s))
}

// The scanout pixel under (px, py) of a view, which counts from its bottom left, where the picture
// of a tw x th scanout has the rectangle `r` (`place`'s): None over a bar. The drawing stretches the
// picture over that rectangle, each way by its own amount, and so does this.
fn guest_pixel(px: f64, py: f64, r: (f64, f64, f64, f64), tw: u32, th: u32) -> Option<(u32, u32)> {
    let (x, y, w, h) = r;
    // The guest counts from the top left.
    let (dx, dy) = (px - x, y + h - py);
    if tw == 0 || th == 0 || !(dx >= 0.0 && dx < w && dy >= 0.0 && dy < h) {
        return None;
    }
    let at = |d: f64, side: f64, n: u32| ((d * n as f64 / side) as u32).min(n - 1);
    Some((at(dx, w, tw), at(dy, h, th)))
}

// QEMU's number for a button AppKit numbers `number` (left 0, right 1, middle 2, then the side
// buttons). QEMU's 3 and 4 are the wheel.
fn button_code(number: isize) -> Option<u32> {
    Some(match number {
        0 => 0,
        1 => 2,
        2 => 1,
        3 => 5,
        4 => 6,
        _ => return None,
    })
}

// Copy rectangle `r` of a frame whose rows are `stride` bytes apart into the same place in `tex`,
// from `len` readable bytes at `src`. False, with nothing copied, if the rectangle's last pixel is not
// among them. Metal is asked for r.w pixels of each row and reads no further (the test below puts an
// unreadable page after the last one).
// SAFETY: `src` is valid for reads of `len` bytes for the whole call, and `r` lies inside `tex`.
unsafe fn replace(
    tex: &ProtocolObject<dyn MTLTexture>,
    src: *const u8,
    len: usize,
    stride: usize,
    r: Rect,
) -> bool {
    if r.w == 0 || r.h == 0 {
        return false;
    }
    let first = r.y as usize * stride + r.x as usize * 4;
    let last = (r.y + r.h - 1) as usize * stride + (r.x + r.w) as usize * 4;
    if last > len {
        return false;
    }
    let region = MTLRegion {
        origin: MTLOrigin {
            x: r.x as usize,
            y: r.y as usize,
            z: 0,
        },
        size: MTLSize {
            width: r.w as usize,
            height: r.h as usize,
            depth: 1,
        },
    };
    tex.replaceRegion_mipmapLevel_withBytes_bytesPerRow(
        region,
        0,
        NonNull::new_unchecked(src.add(first) as *mut std::ffi::c_void),
        stride,
    );
    true
}

// The Mac's pointer wearing the guest's image while it is over the picture. The guest moves its own
// pointer to the positions it is sent, so the Mac's is already where the guest's is, and has no lag.
#[derive(Default)]
struct Worn {
    image: Option<Arc<Pointer>>,
    on: bool,
    scale: f64, // view points to a guest pixel when `cursor` was made
    cursor: Option<Retained<NSCursor>>, // None: the Mac's arrow stays
}

// The view points an image pixel of the pointer gets: a guest pixel's worth, but no more than keeps
// the pointer within MAX_POINTER_POINTS a side. A guest may set a screen so small that its picture
// is magnified many times over, and its pointer would be with it.
const MAX_POINTER_POINTS: f64 = 256.0;

pub const TITLE: &str = "Thylacine";
// While the pointer is captured the window says how to get it back.
pub const LEAVING_TITLE: &str = "Thylacine \u{2014} shutting down";
/// Until a version that was just put in asks for a name.
pub const UPDATED_TITLE: &str = "Thylacine \u{2014} starting its new version";
const CAPTURED_TITLE: &str = "Thylacine \u{2014} \u{2303}\u{2318}G gives the pointer back";

/// What a person is told once the machine runs, if it is not as they left it: why it did not go on from where it
/// was, and why their system has its old version still. In one message, for a second one would take the first away.
pub fn began(anew: Option<&str>, not_updated: Option<&str>) -> Option<(&'static str, String)> {
    let anew = anew.map(|why| {
        format!(
            "It was saved as it was when you closed its window, and could not go on from there: {why}.\n\n\
             Your files are there as they were last written to the disk. What was open and not saved is lost."
        )
    });
    const AS_IT_WAS: &str =
        "The system starts with the version it had. The next time it starts, the update is tried again.";
    match (anew, not_updated) {
        (None, None) => None,
        (Some(anew), None) => Some(("Thylacine started from the beginning", anew)),
        (None, Some(why)) => Some((
            "Thylacine could not update your system",
            format!("{why}\n\n{AS_IT_WAS}"),
        )),
        (Some(anew), Some(why)) => Some((
            "Thylacine started from the beginning",
            format!("{anew}\n\nIt could not update your system either: {why}\n\n{AS_IT_WAS}"),
        )),
    }
}

// The whole guest pixels in a move of `points`, where a guest pixel takes `scale` points of the
// view. What is left over is kept in `carry` for the next move, so that slow motion is not lost.
fn guest_motion(carry: &mut f64, points: f64, scale: f64) -> i32 {
    if scale <= 0.0 || !scale.is_finite() || !points.is_finite() {
        return 0;
    }
    let all = *carry + points / scale;
    let whole = all.trunc().clamp(i32::MIN as f64, i32::MAX as f64);
    // More than a number holds is not carried over.
    *carry = if whole == all.trunc() {
        all - whole
    } else {
        0.0
    };
    whole as i32
}
// What a key can be to a shortcut: its sign with the modifiers of the event, with Shift alone of them, and with none.
// A layout may have a letter of its own there and Latin's with Command.
pub fn signs(ev: &NSEvent) -> [String; 3] {
    let none = ev.charactersByApplyingModifiers(NSEventModifierFlags::empty());
    [ev.characters(), ev.charactersIgnoringModifiers(), none].map(|s| s.map_or(String::new(), |s| s.to_string()))
}
// Whether a shortcut is for the key of these signs (`signs`) with Shift: it says Shift, or has a sign that the key
// has with Shift alone.
fn is_with_shift(shortcut: &str, says_shift: bool, signs: &[String; 3]) -> bool {
    let small = shortcut.to_lowercase();
    if says_shift || small != shortcut {
        return !small.is_empty() && signs.iter().any(|s| s.to_lowercase() == small);
    }
    !small.is_empty() && signs[1] == shortcut && signs[2] != shortcut
}
// Whether an item of the menu, or of one in it, has the event's key with Shift.
fn has_with_shift(menu: &NSMenu, signs: &[String; 3]) -> bool {
    menu.itemArray().iter().any(|item| {
        let shift = item.keyEquivalentModifierMask().contains(NSEventModifierFlags::Shift);
        is_with_shift(&item.keyEquivalent().to_string(), shift, signs) || item.submenu().is_some_and(|sub| has_with_shift(&sub, signs))
    })
}
// The machine's view that has the keys in the event's own window. A question of the app's has a window of its own.
pub fn with_the_keys(ev: &NSEvent, mtm: MainThreadMarker) -> Option<Retained<GuestView>> {
    ev.window(mtm)?.firstResponder()?.downcast::<GuestView>().ok()
}
// Whether a window on the screen shows a machine, whichever window has the keys. One that is closed, or in the Dock,
// is a window of the app's still.
pub fn shows_a_guest(app: &NSApplication) -> bool {
    app.windows().iter().any(|w| w.isVisible() && w.contentView().is_some_and(|v| v.downcast::<GuestView>().is_ok()))
}
// Whether a menu has the keys: the main loop is then in the mode in which AppKit follows one.
fn a_menu_has_the_keys() -> bool {
    // SAFETY: a constant of AppKit's.
    NSRunLoop::currentRunLoop().currentMode().is_some_and(|mode| *mode == *unsafe { NSEventTrackingRunLoopMode })
}
// Now, on the clock an event is stamped with: seconds since the Mac started.
fn uptime() -> f64 {
    NSProcessInfo::processInfo().systemUptime()
}
// How long before a change of hands an event can have been made and still be waiting to be taken.
const STALE_WITHIN: f64 = 5.0;
// The longest the promptest event taken of late can have waited, for the events' clock to be
// taken for the one `uptime` reads.
const LAG_MOST: f64 = 0.05;
// How long a span of the least lag is filled for.
const LAG_SPAN: f64 = 5.0;
// The least any event was behind the clock `uptime` reads when it was taken: over the span being
// filled and the one before it for the rule, and ever for --stats. Not ever for the rule: one
// event stamped ahead of its clock would then be the least for good, and after every change of
// hands the live events of that long would be taken for old ones. A span begins with an event,
// so the least outlasts a time with none.
#[derive(Clone, Copy, Debug, PartialEq)]
struct Lag {
    filling: f64, // the least in the span being filled
    filled: f64,  // the least in the span before it
    since: f64,   // when the span being filled began, on the clock `uptime` reads
    ever: f64,    // the least there has been
}
impl Lag {
    const NONE: Lag = Lag {
        filling: f64::INFINITY,
        filled: f64::INFINITY,
        since: f64::NEG_INFINITY,
        ever: f64::INFINITY,
    };
    fn least(&self) -> f64 {
        self.filling.min(self.filled)
    }
    fn take(&mut self, behind: f64, now: f64) {
        if now - self.since >= LAG_SPAN {
            self.filled = self.filling;
            self.filling = f64::INFINITY;
            self.since = now;
        }
        self.filling = self.filling.min(behind);
        self.ever = self.ever.min(behind);
    }
}
// Whether an event was made before the pointer last changed hands, and not long before. `made`
// is the event's stamp, on the events' clock; `now` and `turned` are on the clock `uptime` reads.
// `lag` carries the least any event was behind `now` when it was taken, of late. On one clock
// that is the promptest delivery of late, which is short, and the two times are compared as they
// are. Anything else is the distance between two clocks, an event not being taken before it is
// made: `turned` is then read on the events' clock by it, and an event made within that
// promptest delivery of the change is not told. A distance LAG_MOST or less behind is taken for
// a wait, and events made in the first that long after a change are taken for old ones.
fn stale_at(lag: &mut Lag, made: f64, now: f64, turned: f64) -> bool {
    // An event that was only made says 0 (`stamp`): it has no time to measure or to compare.
    if made == 0.0 {
        return false;
    }
    lag.take(now - made, now);
    let least = lag.least();
    let turned = if (0.0..=LAG_MOST).contains(&least) {
        turned
    } else {
        turned - least
    };
    made < turned && made > turned - STALE_WITHIN
}
// What `stale_at` has measured, for --stats: nothing until an event has been asked about.
fn lag_said(lag: f64) -> String {
    if lag.is_finite() {
        format!(
            ", an event taken {:.3} ms after it was made at the least",
            lag * 1e3
        )
    } else {
        String::new()
    }
}
// Stamp an event Core Graphics made for a script. The system stamps an event when it is posted,
// and one that is only made says 0.
fn stamp(cg: &CGEvent) {
    CGEvent::set_timestamp(Some(cg), (uptime() * 1e9) as u64);
}
fn pointer_scale(w: u32, h: u32, scale: f64) -> f64 {
    scale.min(MAX_POINTER_POINTS / w.max(h).max(1) as f64)
}

// A bitmap AppKit owns, `w` x `h` pixels of R, G, B, A.
fn bitmap(w: u32, h: u32, format: NSBitmapFormat) -> Option<Retained<NSBitmapImageRep>> {
    let rep = unsafe {
        NSBitmapImageRep::initWithBitmapDataPlanes_pixelsWide_pixelsHigh_bitsPerSample_samplesPerPixel_hasAlpha_isPlanar_colorSpaceName_bitmapFormat_bytesPerRow_bitsPerPixel(
            NSBitmapImageRep::alloc(),
            std::ptr::null_mut(),
            w as isize,
            h as isize,
            8,
            4,
            true,
            false,
            NSDeviceRGBColorSpace,
            format,
            w as isize * 4,
            32,
        )
    }?;
    (!rep.bitmapData().is_null() && rep.bytesPerRow() == w as isize * 4).then_some(rep)
}

// The guest's pointer as an NSCursor, `scale` view points to an image pixel.
fn ns_cursor(p: &Pointer, scale: f64) -> Option<Retained<NSCursor>> {
    // No flag: alpha last and multiplied in, which is what the guest's image is.
    let rep = bitmap(p.w, p.h, NSBitmapFormat(0))?;
    let rgba = p.rgba();
    // SAFETY: `bitmap` made room for w * h * 4 bytes, which is what a Pointer holds.
    unsafe { std::ptr::copy_nonoverlapping(rgba.as_ptr(), rep.bitmapData(), rgba.len()) };
    let size = NSSize::new(p.w as f64 * scale, p.h as f64 * scale);
    rep.setSize(size);
    let image = NSImage::initWithSize(NSImage::alloc(), size);
    image.addRepresentation(&rep);
    Some(NSCursor::initWithImage_hotSpot(
        NSCursor::alloc(),
        &image,
        NSPoint::new(p.hot_x as f64 * scale, p.hot_y as f64 * scale),
    ))
}

// What AppKit draws of a cursor's image over mid-grey, `w` x `h` pixels as RGB rows: for a test to
// compare, and for a person to look at.
fn over_grey(cursor: &NSCursor, w: u32, h: u32) -> Option<Vec<u8>> {
    let out = bitmap(w, h, NSBitmapFormat(0))?;
    let len = w as usize * h as usize * 4;
    // SAFETY: `bitmap` made room for `len` bytes, and nothing else holds them yet.
    for px in unsafe { std::slice::from_raw_parts_mut(out.bitmapData(), len) }.chunks_exact_mut(4) {
        px.copy_from_slice(&[0x80, 0x80, 0x80, 0xff]);
    }
    let ctx = NSGraphicsContext::graphicsContextWithBitmapImageRep(&out)?;
    NSGraphicsContext::saveGraphicsState_class();
    NSGraphicsContext::setCurrentContext(Some(&ctx));
    cursor.image().drawInRect(NSRect::new(
        NSPoint::new(0.0, 0.0),
        NSSize::new(w as f64, h as f64),
    ));
    ctx.flushGraphics();
    NSGraphicsContext::restoreGraphicsState_class();
    // SAFETY: as above; the drawing is done.
    let px = unsafe { std::slice::from_raw_parts(out.bitmapData(), len) };
    Some(
        px.chunks_exact(4)
            .flat_map(|p| [p[0], p[1], p[2]])
            .collect(),
    )
}

impl Renderer {
    fn new() -> Result<Renderer, String> {
        let device = MTLCreateSystemDefaultDevice().ok_or("no Metal device")?;
        let queue = device.newCommandQueue().ok_or("no command queue")?;
        let lib = device
            .newLibraryWithSource_options_error(ns_string!(SHADERS), None)
            .map_err(|e| e.to_string())?;
        let vs = lib
            .newFunctionWithName(ns_string!("vs"))
            .ok_or("no vertex function")?;
        let fs = lib
            .newFunctionWithName(ns_string!("fs"))
            .ok_or("no fragment function")?;
        let desc = MTLRenderPipelineDescriptor::new();
        desc.setVertexFunction(Some(&vs));
        desc.setFragmentFunction(Some(&fs));
        unsafe { desc.colorAttachments().objectAtIndexedSubscript(0) }
            .setPixelFormat(MTLPixelFormat::BGRA8Unorm);
        let pipeline = device
            .newRenderPipelineStateWithDescriptor_error(&desc)
            .map_err(|e| e.to_string())?;
        let sampler = |f: MTLSamplerMinMagFilter| {
            let d = MTLSamplerDescriptor::new();
            d.setMinFilter(f);
            d.setMagFilter(f);
            device.newSamplerStateWithDescriptor(&d).ok_or("no sampler")
        };
        let fp = lib
            .newFunctionWithName(ns_string!("fp"))
            .ok_or("no pointer function")?;
        let desc = MTLRenderPipelineDescriptor::new();
        desc.setVertexFunction(Some(&vs));
        desc.setFragmentFunction(Some(&fp));
        let att = unsafe { desc.colorAttachments().objectAtIndexedSubscript(0) };
        att.setPixelFormat(MTLPixelFormat::BGRA8Unorm);
        // The image's colours are already multiplied by its alpha.
        att.setBlendingEnabled(true);
        att.setSourceRGBBlendFactor(MTLBlendFactor::One);
        att.setSourceAlphaBlendFactor(MTLBlendFactor::One);
        att.setDestinationRGBBlendFactor(MTLBlendFactor::OneMinusSourceAlpha);
        att.setDestinationAlphaBlendFactor(MTLBlendFactor::OneMinusSourceAlpha);
        let over = device
            .newRenderPipelineStateWithDescriptor_error(&desc)
            .map_err(|e| e.to_string())?;
        let nearest = sampler(MTLSamplerMinMagFilter::Nearest)?;
        let linear = sampler(MTLSamplerMinMagFilter::Linear)?;
        let layer = CAMetalLayer::new();
        layer.setDevice(Some(&device));
        layer.setPixelFormat(MTLPixelFormat::BGRA8Unorm);
        layer.setFramebufferOnly(true);
        // The guest's pixels are sRGB; without a colour space the panel shows them in its own gamut.
        let srgb = CGColorSpace::with_name(Some(unsafe { kCGColorSpaceSRGB }));
        layer.setColorspace(srgb.as_deref());
        Ok(Renderer {
            device,
            queue,
            pipeline,
            over,
            pointer: None,
            nearest,
            linear,
            layer,
            texture: None,
            frame: None,
            surfaces: Vec::new(),
            serial: 0,
            tex_size: (0, 0),
            tex_order: Order::Bgrx,
            drawable_size: (0, 0),
            way: Way::Messages,
        })
    }

    fn make_texture(&self, w: u32, h: u32, order: Order) -> Option<Texture> {
        let d = unsafe {
            MTLTextureDescriptor::texture2DDescriptorWithPixelFormat_width_height_mipmapped(
                MTLPixelFormat::BGRA8Unorm,
                w as usize,
                h as usize,
                false,
            )
        };
        d.setSwizzle(swizzle(order));
        self.device.newTextureWithDescriptor(&d)
    }

    // The texture that is a surface. One is made for each surface, once; those of surfaces that
    // nobody else has any more are let go of.
    fn texture_of(&mut self, surface: &Arc<Surface>) -> Option<Texture> {
        if let Some((_, texture)) = self.surfaces.iter().find(|(s, _)| Arc::ptr_eq(s, surface)) {
            return Some(texture.clone());
        }
        self.surfaces.retain(|(s, _)| Arc::strong_count(s) > 1);
        let io = surface.io();
        let d = unsafe {
            MTLTextureDescriptor::texture2DDescriptorWithPixelFormat_width_height_mipmapped(
                MTLPixelFormat::BGRA8Unorm,
                io.width(),
                io.height(),
                false,
            )
        };
        d.setStorageMode(MTLStorageMode::Shared);
        let texture = self
            .device
            .newTextureWithDescriptor_iosurface_plane(&d, io, 0)?;
        self.surfaces.push((surface.clone(), texture.clone()));
        Some(texture)
    }

    // Show a frame where it is. Letting go of the one before it gives its surface back to QEMU,
    // as soon as the graphics chip has done with it too (`present`).
    fn show_frame(&mut self, frame: Arc<Frame>, size: (u32, u32), serial: u64) -> bool {
        if self.frame.as_ref().is_some_and(|f| Arc::ptr_eq(f, &frame)) {
            return false;
        }
        let had = self.texture.is_some();
        self.texture = self.texture_of(&frame.surface);
        self.serial = serial;
        self.tex_order = Order::Bgrx;
        self.way = Way::Surface;
        let shown = self.texture.is_some();
        self.tex_size = if shown { size } else { (0, 0) };
        self.frame = shown.then_some(frame);
        had || shown
    }

    // Bring the texture up to the scanout. Returns whether anything changed on screen.
    fn upload(&mut self, display: &Display, stats: &mut Stats) -> bool {
        self.upload_with(display, stats, Self::make_texture)
    }

    // `make` is the making of a texture, which a test replaces in order to act while it is made.
    fn upload_with(
        &mut self,
        display: &Display,
        stats: &mut Stats,
        make: impl FnOnce(&Renderer, u32, u32, Order) -> Option<Texture>,
    ) -> bool {
        let t0 = Instant::now();
        let mut s = display.shared.lock().unwrap();
        let Some(sc) = &s.scanout else {
            s.damage = None;
            self.serial = 0;
            self.tex_size = (0, 0);
            self.frame = None;
            return self.texture.take().is_some();
        };
        if let Pixels::Surface(frame) = &sc.pixels {
            let (frame, size, serial) = (frame.clone(), (sc.w, sc.h), sc.serial);
            s.damage = None;
            drop(s);
            let changed = self.show_frame(frame, size, serial);
            stats.uploads += changed as u64;
            return changed;
        }
        // A surface's texture is the helper's to draw into, and nothing is copied over it.
        let fits = self.texture.is_some()
            && self.frame.is_none()
            && self.tex_size == (sc.w, sc.h)
            && self.tex_order == sc.order;
        // A machine that is started again counts its scanouts from one, so the number alone may be
        // that of the last machine's.
        let fresh = sc.serial != self.serial || !fits;
        if !fits {
            // A texture is made with the lock released: QEMU waits on the display thread, for a
            // second at most, while it hands over a scanout, and gives up sharing its memory for
            // good if it is not answered. What the making costs is not added to that wait.
            let (serial, w, h, order) = (sc.serial, sc.w, sc.h, sc.order);
            drop(s);
            let made = make(self, w, h, order);
            s = display.shared.lock().unwrap();
            if s.scanout.as_ref().map(|sc| sc.serial) != Some(serial) {
                // The guest set another scanout meanwhile: that one is the next frame's. What is on
                // the glass, and the size the pointer is placed by, stay as they are until then.
                display.dirty.store(true, Ordering::Release);
                return false;
            }
            let had = self.texture.is_some();
            self.tex_size = if made.is_some() { (w, h) } else { (0, 0) };
            self.tex_order = order;
            self.texture = made;
            self.frame = None;
            if self.texture.is_none() {
                return had;
            }
        }
        let Some(tex) = &self.texture else {
            return false;
        };
        let damage = s.damage.take();
        let Some(sc) = &s.scanout else {
            return false;
        };
        if fresh {
            self.serial = sc.serial;
        }
        let r = if fresh {
            Rect {
                x: 0,
                y: 0,
                w: sc.w,
                h: sc.h,
            }
        } else {
            match damage {
                Some(r) => r,
                None => return false,
            }
        };
        if r.x + r.w > sc.w || r.y + r.h > sc.h {
            return false;
        }
        let stride = sc.stride as usize;
        let (way, copied) = match &sc.pixels {
            // A mapping outlives the lock through its own reference, so the display thread (and with it
            // QEMU's main loop) is not held for the length of the copy.
            Pixels::Mapped(region) => {
                let region = region.clone();
                drop(s);
                // SAFETY: the mapping is `len` bytes and lives until `region` is dropped below.
                let copied = unsafe { replace(tex, region.as_ptr(), region.len(), stride, r) };
                (Way::Mapped, copied)
            }
            Pixels::Owned(buf) => {
                // SAFETY: the buffer cannot change or move while the lock is held.
                let copied = unsafe { replace(tex, buf.as_ptr(), buf.len(), stride, r) };
                (Way::Messages, copied)
            }
            Pixels::Surface(_) => return false, // shown above, and not copied
        };
        self.way = way;
        if !copied {
            return false;
        }
        let us = t0.elapsed().as_micros() as u64;
        stats.uploads += 1;
        stats.upload_px += r.w as u64 * r.h as u64;
        stats.upload_us += us;
        stats.upload_us_max = stats.upload_us_max.max(us);
        true
    }

    // What the next frame draws of the guest's pointer: nothing, or `image` with its hot spot on
    // the guest pixel `at`. Returns whether that changes the frame.
    fn set_pointer(&mut self, want: Option<(&Arc<Pointer>, (i32, i32))>) -> bool {
        let Some((image, at)) = want else {
            return self.pointer.take().is_some();
        };
        if let Some(drawn) = &mut self.pointer {
            if Arc::ptr_eq(&drawn.image, image) {
                let moved = drawn.at != at;
                drawn.at = at;
                return moved;
            }
        }
        let d = unsafe {
            MTLTextureDescriptor::texture2DDescriptorWithPixelFormat_width_height_mipmapped(
                MTLPixelFormat::BGRA8Unorm,
                image.w as usize,
                image.h as usize,
                false,
            )
        };
        let bgra = image.cut();
        let all = Rect {
            x: 0,
            y: 0,
            w: image.w,
            h: image.h,
        };
        let texture = self.device.newTextureWithDescriptor(&d).filter(|t| {
            // SAFETY: a Pointer holds w * h * 4 bytes, rows w * 4 apart, and `all` is the texture.
            unsafe { replace(t, bgra.as_ptr(), bgra.len(), image.w as usize * 4, all) }
        });
        let had = self.pointer.take().is_some();
        self.pointer = texture.map(|texture| Drawn {
            image: image.clone(),
            texture,
            at,
        });
        had || self.pointer.is_some()
    }

    // One pass: clear to black, then the scanout letterboxed into a target of `size` pixels, and
    // the guest's pointer on it if it is drawn here.
    fn draw(
        &self,
        cmd: &ProtocolObject<dyn MTLCommandBuffer>,
        target: &ProtocolObject<dyn MTLTexture>,
        size: (u32, u32),
    ) {
        let pass = MTLRenderPassDescriptor::renderPassDescriptor();
        let att = unsafe { pass.colorAttachments().objectAtIndexedSubscript(0) };
        att.setTexture(Some(target));
        att.setLoadAction(MTLLoadAction::Clear);
        att.setStoreAction(MTLStoreAction::Store);
        att.setClearColor(MTLClearColor {
            red: 0.0,
            green: 0.0,
            blue: 0.0,
            alpha: 1.0,
        });
        let Some(enc) = cmd.renderCommandEncoderWithDescriptor(&pass) else {
            return;
        };
        if let Some(tex) = &self.texture {
            let (tw, th) = (self.tex_size.0 as f64, self.tex_size.1 as f64);
            if let Some((x, y, vw, vh, scale)) = fit(tw, th, size.0 as f64, size.1 as f64) {
                enc.setViewport(MTLViewport {
                    originX: x,
                    originY: y,
                    width: vw,
                    height: vh,
                    znear: 0.0,
                    zfar: 1.0,
                });
                // A whole-number scale keeps the guest's pixels square and sharp; anything else is filtered.
                let whole = (scale - scale.round()).abs() < 1e-6 && scale >= 1.0;
                enc.setRenderPipelineState(&self.pipeline);
                unsafe {
                    enc.setFragmentTexture_atIndex(Some(tex), 0);
                    enc.setFragmentSamplerState_atIndex(
                        Some(if whole { &self.nearest } else { &self.linear }),
                        0,
                    );
                    enc.drawPrimitives_vertexStart_vertexCount(MTLPrimitiveType::Triangle, 0, 3);
                }
                if let Some(p) = &self.pointer {
                    // An image pixel on a guest pixel, the hot spot on the guest's place. What
                    // falls off the picture is not drawn: the bars are not the guest's.
                    let within = |v: f64, most: u32| v.round().clamp(0.0, most as f64) as usize;
                    let (left, top) = (within(x, size.0), within(y, size.1));
                    enc.setScissorRect(MTLScissorRect {
                        x: left,
                        y: top,
                        width: within(x + vw, size.0) - left,
                        height: within(y + vh, size.1) - top,
                    });
                    enc.setViewport(MTLViewport {
                        originX: x + (p.at.0 as f64 - p.image.hot_x as f64) * scale,
                        originY: y + (p.at.1 as f64 - p.image.hot_y as f64) * scale,
                        width: p.image.w as f64 * scale,
                        height: p.image.h as f64 * scale,
                        znear: 0.0,
                        zfar: 1.0,
                    });
                    enc.setRenderPipelineState(&self.over);
                    unsafe {
                        enc.setFragmentTexture_atIndex(Some(&p.texture), 0);
                        enc.setFragmentSamplerState_atIndex(
                            Some(if whole { &self.nearest } else { &self.linear }),
                            0,
                        );
                        enc.drawPrimitives_vertexStart_vertexCount(
                            MTLPrimitiveType::Triangle,
                            0,
                            3,
                        );
                    }
                }
            }
        }
        enc.endEncoding();
    }

    // False if the layer had no drawable to give: the frame is still owed.
    fn present(&mut self) -> bool {
        let Some(drawable) = self.layer.nextDrawable() else {
            return false;
        };
        let Some(cmd) = self.queue.commandBuffer() else {
            return false;
        };
        self.draw(&cmd, &drawable.texture(), self.drawable_size);
        if let Some(frame) = &self.frame {
            hold_until_done(&cmd, frame.clone());
        }
        cmd.presentDrawable(ProtocolObject::from_ref(&*drawable));
        cmd.commit();
        true
    }

    // What the pipeline makes of the scanout at 1:1, read back as RGB rows: the picture the window shows,
    // minus the scaling. A test compares it with QEMU's own dump of the same frame.
    fn snapshot(&self) -> Option<(u32, u32, Vec<u8>)> {
        let (w, h) = self.tex_size;
        self.texture.as_ref()?;
        let d = unsafe {
            MTLTextureDescriptor::texture2DDescriptorWithPixelFormat_width_height_mipmapped(
                MTLPixelFormat::BGRA8Unorm,
                w as usize,
                h as usize,
                false,
            )
        };
        d.setUsage(MTLTextureUsage::RenderTarget | MTLTextureUsage::ShaderRead);
        let target = self.device.newTextureWithDescriptor(&d)?;
        let cmd = self.queue.commandBuffer()?;
        self.draw(&cmd, &target, (w, h));
        cmd.commit();
        cmd.waitUntilCompleted();
        let mut bgra = vec![0u8; w as usize * h as usize * 4];
        let region = MTLRegion {
            origin: MTLOrigin { x: 0, y: 0, z: 0 },
            size: MTLSize {
                width: w as usize,
                height: h as usize,
                depth: 1,
            },
        };
        unsafe {
            target.getBytes_bytesPerRow_fromRegion_mipmapLevel(
                NonNull::new_unchecked(bgra.as_mut_ptr() as *mut std::ffi::c_void),
                w as usize * 4,
                region,
                0,
            );
        }
        let mut rgb = Vec::with_capacity(w as usize * h as usize * 3);
        for px in bgra.chunks_exact(4) {
            rgb.extend_from_slice(&[px[2], px[1], px[0]]);
        }
        Some((w, h, rgb))
    }
}

// Keep a frame until the graphics chip has done what is in `cmd`, which reads it.
fn hold_until_done(cmd: &ProtocolObject<dyn MTLCommandBuffer>, frame: Arc<Frame>) {
    let frame = Mutex::new(Some(frame));
    let done = RcBlock::new(move |_: NonNull<ProtocolObject<dyn MTLCommandBuffer>>| {
        frame.lock().unwrap().take();
    });
    // SAFETY: a block, which the command buffer keeps a reference of its own to. It is run on a
    // thread of Metal's, and what it holds may be let go of on any.
    unsafe { cmd.addCompletedHandler(RcBlock::as_ptr(&done)) };
}

pub struct Ivars {
    display: RefCell<Rc<Display>>, // another one from `show` on
    renderer: RefCell<Option<Renderer>>,
    link: OnceCell<Retained<CADisplayLink>>,
    held: RefCell<keymap::Held>,
    pressed: RefCell<HashSet<u32>>, // buttons the guest holds, by QEMU's number
    stats: RefCell<Stats>,
    total: RefCell<Stats>,
    stats_since: Cell<Option<Instant>>,
    opts: Options,
    presented: Cell<u64>,
    owed: Cell<bool>, // the texture changed and no frame has shown it yet
    ticks: Cell<u64>,
    scroll: Cell<f64>,
    captured: Cell<bool>, // the pointer is captured: its moves are the guest's mouse's, and the guest's pointer is drawn
    seized: Cell<bool>, // the Mac's pointer is held and hidden (a captured pointer's is, in a window that was key)
    skip: Cell<bool>,   // the next move has in it the jump the Mac's pointer was just made to take
    turned: Cell<f64>,  // when the pointer last changed hands, on the clock `uptime` reads
    lag: Cell<Lag>,     // the least an event was behind that clock of late, and ever (`stale_at`)
    carry: Cell<(f64, f64)>, // the part of a guest pixel of a captured pointer's motion not sent yet
    script_step: Cell<u8>,   // how many steps of the paced capture script have run
    worn: RefCell<Worn>,
    told: Cell<Option<UiInfo>>, // the size the guest's display was last told
    tellings: Cell<u32>,
    settling: RefCell<Option<Retained<NSTimer>>>, // runs out SETTLE after the size last changed
    overdue: Cell<bool>,                          // the time of a timed run is over
}

// What a test asks of the window; a user's run leaves all of it off.
#[derive(Clone, Default)]
pub struct Options {
    pub print_stats: bool,
    pub exit_after: Option<f64>,                               // seconds
    pub dump: Option<String>, // a PPM of the pipeline's output, written at exit_after
    pub script: Option<String>, // a pipe that says what to do, a line at a time (script.rs)
    pub scripted_input: bool, // one second in, a fixed run of key and pointer events through the window
    pub resize_to: Option<(f64, f64)>, // one second in, the window's content set to this many points, and nudged a second later
    pub scripted_bar: bool, // one second in, the content set a point past the scanout each way; then clicks on the picture's corners and on the bars
    pub scripted_capture: bool, // one second in, the pointer captured (the Mac's is left alone: the window is not key), moved, clicked, scrolled and let go
    pub scripted_click: Option<(u32, u32)>, // one second in, the pointer to the middle of the picture; half a second on, a left click on this guest pixel; half a second on, the pointer to the last pixel
    pub scripted_hold: bool, // one second in, Shift goes down; a second and a half on, it comes up
    pub scripted_captured_click: Option<(u32, u32, i32, i32)>, // one second in, the pointer to this guest pixel; half a second on, captured and moved this many guest pixels; half a second on, a left click
}

define_class!(
    // SAFETY: NSView allows subclassing; GuestView has no Drop.
    #[unsafe(super(NSView, NSResponder, NSObject))]
    #[thread_kind = MainThreadOnly]
    #[name = "ThylacineGuestView"]
    #[ivars = Ivars]
    pub struct GuestView;

    unsafe impl NSObjectProtocol for GuestView {}

    impl GuestView {
        #[unsafe(method(acceptsFirstResponder))]
        fn accepts_first_responder(&self) -> bool { true }

        #[unsafe(method(wantsUpdateLayer))]
        fn wants_update_layer(&self) -> bool { true }

        #[unsafe(method_id(makeBackingLayer))]
        fn make_backing_layer(&self) -> Retained<CALayer> {
            match self.ivars().renderer.borrow().as_ref() {
                Some(r) => Retained::into_super(r.layer.clone()),
                None => CALayer::new(),
            }
        }

        #[unsafe(method(tick:))]
        fn tick(&self, _link: &CADisplayLink) {
            self.ivars().ticks.set(self.ivars().ticks.get() + 1);
            self.wear_pointer();
            self.frame();
        }

        #[unsafe(method(resetCursorRects))]
        fn reset_cursor_rects(&self) {
            let Ok(worn) = self.ivars().worn.try_borrow() else { return };
            if let (Some(cursor), Some((rect, _, _))) = (&worn.cursor, self.picture()) {
                self.addCursorRect_cursor(rect, cursor);
            }
        }

        // A display link is silent while the display sleeps, so a test's deadline has a timer of its own.
        #[unsafe(method(deadline:))]
        fn deadline(&self, _timer: &NSTimer) {
            self.finish();
            self.ivars().overdue.set(true);
            NSApplication::sharedApplication(self.mtm()).terminate(None);
        }

        #[unsafe(method(scripted:))]
        fn scripted(&self, _timer: &NSTimer) { self.scripted_input(); }

        #[unsafe(method(scriptedItem:))]
        fn scripted_item(&self, _sender: Option<&AnyObject>) { eprintln!("scripted: the menu's own item"); }

        #[unsafe(method(resize:))]
        fn resize(&self, _timer: &NSTimer) { self.scripted_resize(); }

        #[unsafe(method(resizeBack:))]
        fn resize_back(&self, _timer: &NSTimer) { self.scripted_resize_back(); }

        #[unsafe(method(barSize:))]
        fn bar_size(&self, _timer: &NSTimer) { self.scripted_bar_size(); }

        #[unsafe(method(barClicks:))]
        fn bar_clicks(&self, _timer: &NSTimer) { self.scripted_bar_clicks(); }

        #[unsafe(method(clickMiddle:))]
        fn click_middle(&self, _timer: &NSTimer) { self.scripted_click(0); }

        #[unsafe(method(clickPress:))]
        fn click_press(&self, _timer: &NSTimer) { self.scripted_click(1); }

        #[unsafe(method(clickLast:))]
        fn click_last(&self, _timer: &NSTimer) { self.scripted_click(2); }

        #[unsafe(method(holdKey:))]
        fn hold_key(&self, _timer: &NSTimer) { self.key(0x38, true); }

        #[unsafe(method(letKeyGo:))]
        fn let_key_go(&self, _timer: &NSTimer) { self.key(0x38, false); }

        #[unsafe(method(captureScript:))]
        fn capture_script(&self, _timer: &NSTimer) { self.scripted_capture(); }
        #[unsafe(method(capturedClick:))]
        fn captured_click(&self, _timer: &NSTimer) { self.scripted_captured_click(); }

        // View > Capture Pointer, and its chord.
        #[unsafe(method(toggleCapture:))]
        fn toggle_capture(&self, _sender: Option<&AnyObject>) {
            self.capture(!self.ivars().captured.get());
        }

        #[unsafe(method(validateMenuItem:))]
        fn validate_menu_item(&self, item: &NSMenuItem) -> bool {
            if item.action() == Some(sel!(toggleCapture:)) {
                let on = self.ivars().captured.get();
                item.setState(if on { NSControlStateValueOn } else { NSControlStateValueOff });
            }
            true
        }

        // Every change of the view's size comes through here, a step at a time while the window's
        // edge is dragged.
        #[unsafe(method(setFrameSize:))]
        fn set_frame_size(&self, size: NSSize) {
            let _: () = unsafe { msg_send![super(self), setFrameSize: size] };
            self.size_changed();
        }

        // The window's pixels to a point may have changed: it is on another screen.
        #[unsafe(method(viewDidChangeBackingProperties))]
        fn backing_changed(&self) {
            let _: () = unsafe { msg_send![super(self), viewDidChangeBackingProperties] };
            self.size_changed();
        }

        #[unsafe(method(settled:))]
        fn settled(&self, _timer: &NSTimer) {
            self.ivars().settling.borrow_mut().take();
            self.tell_size();
        }

        #[unsafe(method(keyDown:))]
        fn key_down(&self, ev: &NSEvent) {
            // What a menu lets go by is not the guest's: with Command it would be the bare letter there.
            if a_menu_has_the_keys() {
                return;
            }
            self.key_goes_down(ev);
        }

        // The app takes a key with Command before AppKit has it (main.rs, sendEvent:). What is asked about here has
        // Control or Option as well, and is no key of the view's.
        #[unsafe(method(performKeyEquivalent:))]
        fn perform_key_equivalent(&self, ev: &NSEvent) -> bool {
            let others = NSEventModifierFlags::Control | NSEventModifierFlags::Option;
            if self.ivars().opts.scripted_input && ev.modifierFlags().contains(NSEventModifierFlags::Command) && !ev.modifierFlags().intersects(others) {
                eprintln!("scripted: AppKit was asked about key {:#x} with Command", ev.keyCode());
            }
            false
        }

        #[unsafe(method(keyUp:))]
        fn key_up(&self, ev: &NSEvent) {
            self.settle_modifiers(ev);
            self.key(ev.keyCode(), false);
        }

        #[unsafe(method(flagsChanged:))]
        fn flags_changed(&self, ev: &NSEvent) {
            self.settle_modifiers(ev);
            self.settle_caps(ev);
            let vk = ev.keyCode();
            // macOS reports the lock's state, not the key: one event per toggle.
            if vk == keymap::CAPS_LOCK { return; }
            let was_held = self.ivars().held.borrow().holds(vk);
            let Some(down) = keymap::modifier_is_down(vk, ev.modifierFlags().0, was_held) else { return };
            if down != was_held { self.key(vk, down); }
        }

        #[unsafe(method(mouseMoved:))]
        fn mouse_moved(&self, ev: &NSEvent) { self.pointer(ev); }
        #[unsafe(method(mouseDragged:))]
        fn mouse_dragged(&self, ev: &NSEvent) { self.pointer(ev); }
        #[unsafe(method(rightMouseDragged:))]
        fn right_mouse_dragged(&self, ev: &NSEvent) { self.pointer(ev); }
        #[unsafe(method(otherMouseDragged:))]
        fn other_mouse_dragged(&self, ev: &NSEvent) { self.pointer(ev); }

        #[unsafe(method(mouseDown:))]
        fn mouse_down(&self, ev: &NSEvent) { self.button(ev, button_code(0), true); }
        #[unsafe(method(mouseUp:))]
        fn mouse_up(&self, ev: &NSEvent) { self.button(ev, button_code(0), false); }
        #[unsafe(method(rightMouseDown:))]
        fn right_mouse_down(&self, ev: &NSEvent) { self.button(ev, button_code(1), true); }
        #[unsafe(method(rightMouseUp:))]
        fn right_mouse_up(&self, ev: &NSEvent) { self.button(ev, button_code(1), false); }
        // Every button past the first two arrives here, with its number in the event.
        #[unsafe(method(otherMouseDown:))]
        fn other_mouse_down(&self, ev: &NSEvent) {
            self.button(ev, button_code(ev.buttonNumber()).filter(|&b| b != 0 && b != 2), true);
        }
        #[unsafe(method(otherMouseUp:))]
        fn other_mouse_up(&self, ev: &NSEvent) {
            self.button(ev, button_code(ev.buttonNumber()).filter(|&b| b != 0 && b != 2), false);
        }

        #[unsafe(method(scrollWheel:))]
        fn scroll_wheel(&self, ev: &NSEvent) {
            self.settle_modifiers(ev);
            // A scroll over the bars is not the guest's: it would land wherever its pointer last was.
            // A captured pointer is the guest's own, and a notch lands where the guest has it.
            // Asked of every event, captured or not: the asking measures it.
            let stale = self.stale(ev);
            let at = if self.ivars().captured.get() || stale {
                None
            } else {
                let Some(at) = self.guest_point(ev) else { return };
                Some(at)
            };
            let mut acc = self.ivars().scroll.get();
            let n = notches(&mut acc, ev.scrollingDeltaY(), ev.hasPreciseScrollingDeltas());
            self.ivars().scroll.set(acc);
            // A window that is not active is still scrolled, and is sent no moves: the guest's
            // pointer may be anywhere, so each notch goes with the place it was made over.
            for _ in 0..n.abs() { self.send(Input::Wheel { up: n > 0, at }); }
        }
    }
);

impl Ivars {
    fn display(&self) -> Rc<Display> {
        self.display.borrow().clone()
    }
}

impl GuestView {
    // Show another machine from here on: one that was started in the place of one that ended. That
    // one's keys and buttons are held by nobody any more, and the new one has been told no size.
    pub fn show(&self, display: Display) {
        let iv = self.ivars();
        self.capture(false);
        iv.held.take();
        iv.pressed.take();
        iv.told.set(None);
        display.dirty.store(true, Ordering::Release);
        display.pointer_dirty.store(true, Ordering::Release);
        iv.display.replace(Rc::new(display));
        self.tell_size();
    }

    // The machine has been told all it needs before its guest starts.
    pub fn run_machine(&self, free: Free) {
        self.send(Input::Run(free));
    }

    // One that was stopped, or stopped by itself, runs on.
    pub fn continue_machine(&self) {
        self.send(Input::Continue);
    }

    // The machine stands still until it is told to go on.
    pub fn stop_machine(&self) {
        self.send(Input::Stop);
    }

    // The machine stops, and what it has in memory goes out.
    pub fn put_away(&self, memory: Memory) {
        self.send(Input::PutAway(memory));
    }

    // The machine gets the memory of one that was put away. That guest knows of no size that this one was
    // told before, so it is told again. QEMU says nothing to the guest of a size that it has already, and
    // another one goes ahead: the guest looks when it runs, and sees the last.
    pub fn take_out(&self, memory: Memory) {
        self.send(Input::TakeOut(memory));
        if let Some(size) = self.ivars().told.take() {
            self.send(Input::Size(size.another()));
        }
        self.tell_size();
    }

    // Press the machine's power button.
    pub fn press_power(&self) {
        self.send(Input::PowerButton);
    }

    // Whether this is a timed run whose time is over.
    pub fn overdue(&self) -> bool {
        self.ivars().overdue.get()
    }

    // The machine's end, asked for: its power is cut, and QEMU has a moment to finish its writes.
    pub fn halt_machine(&self) {
        self.send(Input::Halt);
        self.why_ended();
    }

    // Why the machine ended, in QEMU's word for it, if it said.
    pub fn why_ended(&self) -> Option<String> {
        self.ivars().display().ended(Duration::from_secs(6))
    }

    pub fn new(
        mtm: MainThreadMarker,
        frame: NSRect,
        display: Display,
        opts: Options,
    ) -> Result<Retained<Self>, String> {
        let renderer = Renderer::new()?;
        let this = Self::alloc(mtm).set_ivars(Ivars {
            display: RefCell::new(Rc::new(display)),
            renderer: RefCell::new(Some(renderer)),
            link: OnceCell::new(),
            held: RefCell::new(keymap::Held::default()),
            pressed: RefCell::new(HashSet::new()),
            stats: RefCell::new(Stats::default()),
            total: RefCell::new(Stats::default()),
            stats_since: Cell::new(None),
            opts,
            presented: Cell::new(0),
            owed: Cell::new(false),
            ticks: Cell::new(0),
            scroll: Cell::new(0.0),
            captured: Cell::new(false),
            seized: Cell::new(false),
            skip: Cell::new(false),
            turned: Cell::new(0.0),
            lag: Cell::new(Lag::NONE),
            carry: Cell::new((0.0, 0.0)),
            script_step: Cell::new(0),
            worn: RefCell::new(Worn::default()),
            told: Cell::new(None),
            tellings: Cell::new(0),
            settling: RefCell::new(None),
            overdue: Cell::new(false),
        });
        let this: Retained<Self> = unsafe { msg_send![super(this), initWithFrame: frame] };
        this.setWantsLayer(true);
        // The link follows the display the view is on, and its rate.
        let link = unsafe {
            this.displayLinkWithTarget_selector(
                &*(Retained::as_ptr(&this) as *const AnyObject),
                sel!(tick:),
            )
        };
        unsafe { link.addToRunLoop_forMode(&NSRunLoop::mainRunLoop(), NSRunLoopCommonModes) };
        this.ivars().link.set(link).ok();
        if let Some(secs) = this.ivars().opts.exit_after {
            unsafe {
                NSTimer::scheduledTimerWithTimeInterval_target_selector_userInfo_repeats(
                    secs,
                    &*(Retained::as_ptr(&this) as *const AnyObject),
                    sel!(deadline:),
                    None,
                    false,
                );
            }
        }
        if this.ivars().opts.scripted_input {
            unsafe {
                NSTimer::scheduledTimerWithTimeInterval_target_selector_userInfo_repeats(
                    1.0,
                    &*(Retained::as_ptr(&this) as *const AnyObject),
                    sel!(scripted:),
                    None,
                    false,
                );
            }
        }
        if this.ivars().opts.resize_to.is_some() {
            unsafe {
                NSTimer::scheduledTimerWithTimeInterval_target_selector_userInfo_repeats(
                    1.0,
                    &*(Retained::as_ptr(&this) as *const AnyObject),
                    sel!(resize:),
                    None,
                    false,
                );
            }
        }
        if this.ivars().opts.scripted_bar {
            unsafe {
                NSTimer::scheduledTimerWithTimeInterval_target_selector_userInfo_repeats(
                    1.0,
                    &*(Retained::as_ptr(&this) as *const AnyObject),
                    sel!(barSize:),
                    None,
                    false,
                );
            }
        }
        if this.ivars().opts.scripted_capture {
            unsafe {
                NSTimer::scheduledTimerWithTimeInterval_target_selector_userInfo_repeats(
                    1.0,
                    &*(Retained::as_ptr(&this) as *const AnyObject),
                    sel!(captureScript:),
                    None,
                    false,
                );
            }
        }
        if this.ivars().opts.scripted_captured_click.is_some() {
            for secs in [1.0, 1.5, 2.0] {
                unsafe {
                    NSTimer::scheduledTimerWithTimeInterval_target_selector_userInfo_repeats(
                        secs,
                        &*(Retained::as_ptr(&this) as *const AnyObject),
                        sel!(capturedClick:),
                        None,
                        false,
                    );
                }
            }
        }
        let opts = &this.ivars().opts;
        for (asked, steps) in [
            (
                opts.scripted_click.is_some(),
                &[
                    (1.0, sel!(clickMiddle:)),
                    (1.5, sel!(clickPress:)),
                    (2.0, sel!(clickLast:)),
                ][..],
            ),
            (
                opts.scripted_hold,
                &[(1.0, sel!(holdKey:)), (2.5, sel!(letKeyGo:))],
            ),
        ] {
            for &(secs, step) in steps.iter().filter(|_| asked) {
                unsafe {
                    NSTimer::scheduledTimerWithTimeInterval_target_selector_userInfo_repeats(
                        secs,
                        &*(Retained::as_ptr(&this) as *const AnyObject),
                        step,
                        None,
                        false,
                    );
                }
            }
        }
        Ok(this)
    }

    // The view's size changed, and may be about to again. The guest is told the size that is still
    // standing SETTLE later. The timer is one of the run loop's ordinary mode, which is not the
    // mode a drag of the window's edge runs in.
    fn size_changed(&self) {
        let iv = self.ivars();
        if let Some(waiting) = iv.settling.borrow_mut().take() {
            waiting.invalidate();
        }
        let timer = unsafe {
            NSTimer::scheduledTimerWithTimeInterval_target_selector_userInfo_repeats(
                SETTLE,
                &*(self as *const Self as *const AnyObject),
                sel!(settled:),
                None,
                false,
            )
        };
        *iv.settling.borrow_mut() = Some(timer);
    }

    // Tell the guest's display the view's size, unless that is what it was last told. QEMU answers
    // the guest's next question about its display with it; a guest that has not booted yet boots
    // at it.
    pub fn tell_size(&self) {
        let Some(window) = self.window() else { return };
        let b = self.bounds();
        let scale = window.backingScaleFactor();
        let Some(size) = UiInfo::of(b.size.width, b.size.height, scale) else {
            return;
        };
        let iv = self.ivars();
        if iv.told.get() == Some(size) {
            return;
        }
        iv.told.set(Some(size));
        iv.tellings.set(iv.tellings.get() + 1);
        self.send(Input::Size(size));
    }

    // The window's content set to three sizes in one turn of the run loop, the last the one asked
    // for: what a resize is to the view, without a hand on the window's edge.
    fn scripted_resize(&self) {
        let (Some(window), Some((w, h))) = (self.window(), self.ivars().opts.resize_to) else {
            return;
        };
        for (dw, dh) in [(120.0, 40.0), (-60.0, 20.0), (0.0, 0.0)] {
            window.setContentSize(NSSize::new(w + dw, h + dh));
        }
        let b = self.bounds();
        eprintln!(
            "scripted: content set to {w}x{h} points; the view is {}x{}",
            b.size.width, b.size.height
        );
        unsafe {
            NSTimer::scheduledTimerWithTimeInterval_target_selector_userInfo_repeats(
                1.0,
                &*(self as *const Self as *const AnyObject),
                sel!(resizeBack:),
                None,
                false,
            );
        }
    }

    // A second later, when that size has been told: the content a point wider and back in one
    // turn of the run loop. The view's size changed and is what it was, so nothing is told.
    fn scripted_resize_back(&self) {
        let (Some(window), Some((w, h))) = (self.window(), self.ivars().opts.resize_to) else {
            return;
        };
        let before = self.ivars().tellings.get();
        window.setContentSize(NSSize::new(w + 1.0, h));
        window.setContentSize(NSSize::new(w, h));
        eprintln!("scripted: content set a point wider and back, after {before} tellings");
    }

    // The window's content set one point larger each way than the scanout has pixels. With a whole
    // number of pixels to a point the view is then that many times the picture and one of the
    // picture's own pixels more: the whole-scale rule's bound, which is more than a guest's fitted
    // mode leaves (that is under one of its pixels).
    fn scripted_bar_size(&self) {
        let iv = self.ivars();
        if let Some(r) = iv.renderer.borrow_mut().as_mut() {
            r.upload(&iv.display(), &mut iv.stats.borrow_mut());
        }
        let (tw, th) = iv
            .renderer
            .borrow()
            .as_ref()
            .map(|r| r.tex_size)
            .unwrap_or((0, 0));
        let Some(window) = self.window() else {
            eprintln!("scripted: no window");
            return;
        };
        if tw == 0 || th == 0 {
            eprintln!("scripted: no scanout, the bar is not tried");
            return;
        }
        window.setContentSize(NSSize::new(tw as f64 + 1.0, th as f64 + 1.0));
        unsafe {
            NSTimer::scheduledTimerWithTimeInterval_target_selector_userInfo_repeats(
                0.5,
                &*(self as *const Self as *const AnyObject),
                sel!(barClicks:),
                None,
                false,
            );
        }
    }

    // Right clicks on the bars and on the picture's first and last pixels beside them. The places
    // are worked out here from the rule alone (a guest pixel is a point; of the remainder, the half
    // rounded down is on the left and above), not through `place`: the caller reads QEMU's trace.
    fn scripted_bar_clicks(&self) {
        let Some(window) = self.window() else { return };
        let (tw, th) = self
            .ivars()
            .renderer
            .borrow()
            .as_ref()
            .map(|r| r.tex_size)
            .unwrap_or((0, 0));
        let s = window.backingScaleFactor();
        let b = self.bounds();
        let lead = (s / 2.0).floor() / s;
        let wn = window.windowNumber();
        let click = |x: f64, y_top: f64| {
            let p = self.convertPoint_toView(NSPoint::new(x, b.size.height - y_top), None);
            for ty in [NSEventType::RightMouseDown, NSEventType::RightMouseUp] {
                let ev = NSEvent::mouseEventWithType_location_modifierFlags_timestamp_windowNumber_context_eventNumber_clickCount_pressure(
                    ty, p, NSEventModifierFlags::empty(), 0.0, wn, None, 0, 1, 1.0);
                match ev {
                    Some(ev) => window.sendEvent(&ev),
                    None => eprintln!("scripted: no mouse event"),
                }
            }
        };
        click(b.size.width - 0.25, b.size.height / 2.0); // the bar on the right
        click(lead + 0.5, lead + (th / 2) as f64 + 0.5); // the first pixel of the middle row
        click(lead + tw as f64 - 0.5, lead + th as f64 - 0.5); // the last pixel of the last row
        click(b.size.width / 2.0, b.size.height - 0.25); // the bar below
        eprintln!(
            "scripted: bar: view {}x{} points at {s}, scanout {tw}x{th}",
            b.size.width, b.size.height
        );
    }

    // The pointer script for a guest that is running, a step at a time and half a second apart: a
    // compositor says where its pointer is once a frame, and the caller wants each place it was
    // sent to. The middle of the picture, a left click on the pixel asked for, the last pixel. The
    // events are handed to the view itself, because a window that is not active keeps a left click
    // for its own activation and is given no moves. A step aims at the middle of its pixel where
    // the view has the picture now, and is said as done only if the view sent that pixel: what a
    // step sent instead is said as that.
    fn scripted_click(&self, step: u8) {
        let iv = self.ivars();
        let (Some(window), Some((cx, cy))) = (self.window(), iv.opts.scripted_click) else {
            return;
        };
        // The script does not wait for a frame to bring the picture: with the Mac's display
        // asleep none comes.
        if let Some(r) = iv.renderer.borrow_mut().as_mut() {
            r.upload(&iv.display(), &mut iv.stats.borrow_mut());
        }
        let Some((_, _, (tw, th))) = self.picture() else {
            eprintln!("scripted: no scanout, the pointer is not tried");
            return;
        };
        let (what, gx, gy) = match step {
            0 => ("to the middle", tw / 2, th / 2),
            1 => ("a left click", cx.min(tw - 1), cy.min(th - 1)),
            _ => ("to the last pixel", tw - 1, th - 1),
        };
        let meant = Place {
            x: gx,
            y: gy,
            w: tw,
            h: th,
        };
        let Some(p) = self.over(gx, gy) else { return };
        let wn = window.windowNumber();
        // What the view sent for one event: None if nothing, or else the place it gave it.
        let sent = |ty: NSEventType, button: Option<bool>| {
            let ev = NSEvent::mouseEventWithType_location_modifierFlags_timestamp_windowNumber_context_eventNumber_clickCount_pressure(
                ty, p, NSEventModifierFlags::empty(), 0.0, wn, None, 0, 1, 1.0)?;
            let at = self.guest_point(&ev);
            match button {
                Some(down) => self.button(&ev, button_code(0), down),
                None => self.pointer(&ev),
            }
            .then_some(at)
        };
        let all: Vec<Option<Option<Place>>> = if step == 1 {
            vec![
                sent(NSEventType::LeftMouseDown, Some(true)),
                sent(NSEventType::LeftMouseUp, Some(false)),
            ]
        } else {
            vec![sent(NSEventType::MouseMoved, None)]
        };
        match all.iter().find(|&&s| s != Some(Some(meant))) {
            None => eprintln!("scripted: pointer {what}, guest pixel {gx},{gy} of {tw}x{th}"),
            Some(other) => {
                let other = match other {
                    Some(Some(at)) => format!("{},{} of {}x{}", at.x, at.y, at.w, at.h),
                    Some(None) => "an event with no place".into(),
                    None => "nothing".into(),
                };
                eprintln!("scripted: pointer {what}: meant {gx},{gy} of {tw}x{th}, sent {other}");
            }
        }
    }

    // A move of the Mac's pointer as Core Graphics makes one, with how far the pointer went in
    // the event, stamped when it is made.
    fn made_move(&self, dx: i64, dy: i64) -> Option<Retained<NSEvent>> {
        let cg = CGEvent::new_mouse_event(
            None,
            CGEventType::MouseMoved,
            CGPoint::new(0.0, 0.0),
            CGMouseButton::Left,
        );
        if let Some(cg) = &cg {
            CGEvent::set_integer_value_field(Some(cg), CGEventField::MouseEventDeltaX, dx);
            CGEvent::set_integer_value_field(Some(cg), CGEventField::MouseEventDeltaY, dy);
            stamp(cg);
        }
        let ev = cg.and_then(|cg| NSEvent::eventWithCGEvent(&cg));
        if ev.is_none() {
            eprintln!("scripted: no motion event");
        }
        ev
    }

    // Such a move made now and handed to the view. Handed back: the motion the event says it
    // has, as AppKit reads it.
    fn scripted_move(&self, dx: i64, dy: i64) -> (f64, f64) {
        match self.made_move(dx, dy) {
            Some(ev) => {
                let _: () = unsafe { msg_send![self, mouseMoved: &*ev] };
                (ev.deltaX(), ev.deltaY())
            }
            None => (0.0, 0.0),
        }
    }

    // The captured pointer for a guest that is running, paced as the click script is and for
    // its reason. The pointer goes to a guest pixel, as the tablet's; half a second on it is
    // captured and moved a number of guest pixels; half a second on, a left click, which lands
    // wherever the guest then has its pointer. The window is not key, so the Mac's pointer is
    // left alone. The pointer stays captured: the picture a test takes at the end has the
    // guest's own pointer in it.
    fn scripted_captured_click(&self) {
        let iv = self.ivars();
        let step = iv.script_step.get();
        iv.script_step.set(step.saturating_add(1));
        let (Some(window), Some((gx, gy, dx, dy))) =
            (self.window(), iv.opts.scripted_captured_click)
        else {
            return;
        };
        if let Some(r) = iv.renderer.borrow_mut().as_mut() {
            r.upload(&iv.display(), &mut iv.stats.borrow_mut());
        }
        let Some((rect, scale, (tw, th))) = self.picture() else {
            eprintln!("scripted: no scanout, the captured pointer is not tried");
            return;
        };
        let (gx, gy) = (gx.min(tw - 1), gy.min(th - 1));
        let x = rect.origin.x + (gx as f64 + 0.5) * rect.size.width / tw as f64;
        let y = rect.origin.y + rect.size.height - (gy as f64 + 0.5) * rect.size.height / th as f64;
        let p = self.convertPoint_toView(NSPoint::new(x, y), None);
        let wn = window.windowNumber();
        let event = |ty: NSEventType| {
            NSEvent::mouseEventWithType_location_modifierFlags_timestamp_windowNumber_context_eventNumber_clickCount_pressure(
                ty, p, NSEventModifierFlags::empty(), uptime(), wn, None, 0, 1, 1.0)
        };
        match step {
            0 => {
                let sent = event(NSEventType::MouseMoved).and_then(|ev| {
                    let at = self.guest_point(&ev);
                    self.pointer(&ev).then_some(at).flatten()
                });
                match sent {
                    Some(at) if (at.x, at.y) == (gx, gy) => eprintln!(
                        "scripted: captured click: the pointer to guest pixel {gx},{gy} of {tw}x{th}"
                    ),
                    Some(at) => eprintln!(
                        "scripted: captured click: meant {gx},{gy} of {tw}x{th}, sent {},{}",
                        at.x, at.y
                    ),
                    None => eprintln!(
                        "scripted: captured click: meant {gx},{gy} of {tw}x{th}, sent nothing"
                    ),
                }
            }
            1 => {
                self.capture(true);
                let held = iv.seized.get();
                // Whole points: an event's motion is a whole number of them.
                let by = self.scripted_move(
                    (dx as f64 * scale).round() as i64,
                    (dy as f64 * scale).round() as i64,
                );
                eprintln!(
                    "scripted: captured click: captured, the Mac's pointer held: {held}; a move of {},{} points at {scale} points to a guest pixel",
                    by.0, by.1
                );
            }
            _ => {
                let down = event(NSEventType::LeftMouseDown)
                    .is_some_and(|ev| self.button(&ev, button_code(0), true));
                let up = event(NSEventType::LeftMouseUp)
                    .is_some_and(|ev| self.button(&ev, button_code(0), false));
                eprintln!(
                    "scripted: captured click: a left click{}",
                    if down && up { "" } else { ", NOT SENT" }
                );
            }
        }
    }

    // The captured pointer as a person would use it, without taking the Mac's: the window is not
    // key, so the Mac's pointer is left alone. A move is made as Core Graphics makes one, with how
    // far the pointer went in the event, and handed to the view, as the buttons and the notch are.
    // A button between two moves keeps them two: adjacent moves may be sent as one.
    //
    // Three events are made on one side of a change of hands and handed over on the other, as a
    // queue does to an event made while the chord was on its way: a move made with the pointer
    // free, and a move and a press made with it captured. And the window is moved under a
    // captured pointer, which ends the capture.
    fn scripted_capture(&self) {
        let iv = self.ivars();
        // The script does not wait for a frame to bring the picture.
        if let Some(r) = iv.renderer.borrow_mut().as_mut() {
            r.upload(&iv.display(), &mut iv.stats.borrow_mut());
        }
        let (Some(window), Some((rect, scale, (tw, th)))) = (self.window(), self.picture()) else {
            eprintln!("scripted: no scanout, the captured pointer is not tried");
            return;
        };
        // A pointer as the guest would define one and where it would have it: three colours,
        // white, a clear pixel, and a colour at half strength with its alpha multiplied in.
        iv.display().define_pointer(
            3,
            2,
            1,
            1,
            vec![
                0, 0, 255, 255, 0, 255, 0, 255, 255, 0, 0, 255, // red, green, blue
                255, 255, 255, 255, 30, 20, 10, 0, 20, 50, 100, 128, // white, clear, half
            ],
        );
        iv.display().show_pointer(true);
        iv.display().place_pointer(100, 60);
        let wn = window.windowNumber();
        let none = NSEventModifierFlags::empty();
        let middle = self.convertPoint_toView(
            NSPoint::new(
                rect.origin.x + rect.size.width / 2.0,
                rect.origin.y + rect.size.height / 2.0,
            ),
            None,
        );
        // An event over the middle of the picture, stamped when it is made.
        let made = |ty: NSEventType| {
            let ev = NSEvent::mouseEventWithType_location_modifierFlags_timestamp_windowNumber_context_eventNumber_clickCount_pressure(
                ty, middle, none, uptime(), wn, None, 0, 1, 1.0);
            if ev.is_none() {
                eprintln!("scripted: no mouse event");
            }
            ev
        };
        let hand = |ev: &NSEvent| {
            let _: () = match ev.r#type() {
                NSEventType::MouseMoved => unsafe { msg_send![self, mouseMoved: ev] },
                NSEventType::LeftMouseDown => unsafe { msg_send![self, mouseDown: ev] },
                NSEventType::LeftMouseUp => unsafe { msg_send![self, mouseUp: ev] },
                NSEventType::RightMouseDown => unsafe { msg_send![self, rightMouseDown: ev] },
                _ => unsafe { msg_send![self, rightMouseUp: ev] },
            };
        };
        let button = |ty: NSEventType| {
            if let Some(ev) = made(ty) {
                hand(&ev);
            }
        };
        let moved = |dx: i64, dy: i64| self.scripted_move(dx, dy);
        // A notch up, stamped when it is made. Where it says it is is wherever the Mac's pointer
        // happens to be, and nothing made here may depend on that.
        let made_notch = || {
            let cg = CGEvent::new_scroll_wheel_event2(None, CGScrollEventUnit::Line, 1, 1, 0, 0);
            if let Some(cg) = &cg {
                stamp(cg);
            }
            let ev = cg.and_then(|cg| NSEvent::eventWithCGEvent(&cg));
            if ev.is_none() {
                eprintln!("scripted: no scroll event");
            }
            ev
        };
        let scroll = |ev: &NSEvent| {
            let _: () = unsafe { msg_send![self, scrollWheel: ev] };
        };
        // Made with the pointer free and handed over captured: no motion of a captured pointer.
        let early = self.made_move(7, 7);
        self.capture(true);
        let held = iv.seized.get();
        if let Some(ev) = &early {
            hand(ev);
        }
        let first = moved(51, -26);
        button(NSEventType::LeftMouseDown);
        let second = moved(-20, 10);
        button(NSEventType::LeftMouseUp);
        if let Some(ev) = made_notch() {
            scroll(&ev);
        }
        // Right goes down captured and comes up after the pointer was given back, over the
        // picture: it comes up on the mouse.
        button(NSEventType::RightMouseDown);
        // Made captured and handed over after the give-back. The move is no place: it says where
        // the Mac's pointer was held. The press and the notch are sent, with no place for the
        // same reason.
        let late = (
            made(NSEventType::MouseMoved),
            made(NSEventType::LeftMouseDown),
            made_notch(),
        );
        self.capture(false);
        button(NSEventType::RightMouseUp);
        for ev in [&late.0, &late.1].into_iter().flatten() {
            hand(ev);
        }
        if let Some(ev) = &late.2 {
            scroll(ev);
        }
        button(NSEventType::LeftMouseUp);
        // Then a click that is the tablet's again.
        button(NSEventType::LeftMouseDown);
        button(NSEventType::LeftMouseUp);
        // The window moves under a captured pointer. The Mac's pointer would be held at a point
        // the picture is no longer under, so the capture ends, and a click is the tablet's.
        self.capture(true);
        let o = window.frame().origin;
        window.setFrameOrigin(NSPoint::new(o.x + 1.0, o.y));
        let let_go = !iv.captured.get();
        button(NSEventType::LeftMouseDown);
        button(NSEventType::LeftMouseUp);
        // Captured again and left so, for the picture a test takes at the end: the guest's
        // pointer is in it.
        self.capture(true);
        eprintln!(
            "scripted: captured pointer: the Mac's pointer held: {held}; moves of {},{} and {},{} points at {scale} points to a guest pixel; given back when the window moved: {let_go}; the guest's pointer drawn at 100,60 of {tw}x{th}",
            first.0, first.1, second.0, second.1
        );
    }

    // Release everything the guest believes is held, keys and buttons: the window stopped being where
    // they go, and whatever is let go of from here on is let go of somewhere else.
    pub fn release_keys(&self) {
        // The Mac's pointer goes back with them: a window that is not key has no claim on it.
        self.capture(false);
        let held = self.ivars().held.borrow_mut().drain();
        for qnum in held {
            self.send(Input::Key { qnum, down: false });
        }
        let mut pressed: Vec<u32> = self.ivars().pressed.borrow_mut().drain().collect();
        pressed.sort_unstable();
        for button in pressed {
            self.send(Input::Button {
                button,
                down: false,
                at: None,
            });
        }
    }

    // Quit: what is held is let go of, and the releases are given a moment to reach QEMU, which
    // lets go of nothing by itself when the app goes away.
    pub fn part(&self) {
        self.release_keys();
        self.ivars().display().drain(Duration::from_millis(500));
    }

    // Every event, a click and a scroll as much as a key, says which modifiers are down. One the
    // guest holds that the event says is up was let go of where the view could not see it (a menu
    // that was open, a shortcut the system took), so the guest is told now, before the event's own
    // key or button.
    fn settle_modifiers(&self, ev: &NSEvent) {
        let gone = self
            .ivars()
            .held
            .borrow()
            .modifiers_gone(ev.modifierFlags().0);
        for code in gone {
            self.key(code, false);
        }
    }

    // The guest's Caps Lock is made the Mac's before a key goes there, which may have been turned where the view
    // could not see it.
    fn settle_caps(&self, ev: &NSEvent) {
        let on = ev.modifierFlags().contains(NSEventModifierFlags::CapsLock);
        if self.ivars().display().caps.differs(on) {
            self.key(keymap::CAPS_LOCK, true);
            self.key(keymap::CAPS_LOCK, false);
        }
    }

    fn send(&self, ev: Input) {
        self.ivars().display().input.send(ev).ok();
    }

    // `code` is the event's key code. Where that key is depends on the keyboard, and is settled
    // when it goes down.
    fn key(&self, code: u16, down: bool) {
        if down {
            layout::typed();
        }
        let sent = {
            let mut held = self.ivars().held.borrow_mut();
            if down {
                held.press(code, keymap::iso_keyboard())
            } else {
                held.release(code)
            }
        };
        if let Some(qnum) = sent {
            self.send(Input::Key { qnum, down });
        }
    }

    fn key_goes_down(&self, ev: &NSEvent) {
        self.settle_modifiers(ev);
        self.settle_caps(ev);
        self.key(ev.keyCode(), true);
    }

    // A key with Command, or with Shift and Command, is the guest's unless a menu of the app's has it. With
    // Control or Option as well it goes the way AppKit has for it: Lock Screen and Force Quit are such.
    // It is a chord there, and a chord is made once: a repeat of the key is not sent. The guest's keyboard has no
    // word for one, and an older system takes it for another press, and closes a tile for each. Whether it was taken.
    pub fn command_key(&self, ev: &NSEvent) -> bool {
        let flags = ev.modifierFlags();
        if ev.r#type() != NSEventType::KeyDown
            || !flags.contains(NSEventModifierFlags::Command)
            || flags.intersects(NSEventModifierFlags::Control | NSEventModifierFlags::Option)
            || a_menu_has_the_keys()
        {
            return false;
        }
        // The bar has the app's menus; macOS's own is not in it. With Shift a menu is asked only if an item of its
        // has that key with Shift, which a person can give it in System Settings: NSMenu goes by the letter, and
        // where a layout gives a small q, Shift-Command-Q is Quit to it.
        let shift = flags.contains(NSEventModifierFlags::Shift);
        let signs = signs(ev);
        let bar = NSApplication::sharedApplication(self.mtm()).mainMenu();
        let ours = bar.is_some_and(|bar| {
            bar.itemArray()
                .iter()
                .filter_map(|top| top.submenu())
                .any(|menu| (!shift || has_with_shift(&menu, &signs)) && menu.performKeyEquivalent(ev))
        });
        if !ours && !ev.isARepeat() {
            // Command may have gone down while another window or macOS had the keys. Without it the guest would
            // have the letter alone, and type it.
            let missing = self.ivars().held.borrow().modifiers_missing(flags.0);
            for code in missing {
                self.key(code, true);
            }
            self.keyDown(ev);
        }
        true
    }

    // Where the scanout is shown in the view, how many view points a guest pixel takes, and the
    // scanout's size. None while there is no scanout, or while a frame is being drawn.
    fn picture(&self) -> Option<(NSRect, f64, (u32, u32))> {
        let b = self.bounds();
        let s = self.window().map(|w| w.backingScaleFactor()).unwrap_or(1.0);
        let (tw, th) = self.ivars().renderer.try_borrow().ok()?.as_ref()?.tex_size;
        let (x, y, vw, vh, scale) = place(tw, th, b.size.width, b.size.height, s)?;
        let rect = NSRect::new(NSPoint::new(x, y), NSSize::new(vw, vh));
        Some((rect, scale, (tw, th)))
    }

    // The scanout pixel under a window event, if it is over the picture, and the scanout's size.
    fn guest_point(&self, ev: &NSEvent) -> Option<Place> {
        let p = self.convertPoint_fromView(ev.locationInWindow(), None);
        let (r, _, (w, h)) = self.picture()?;
        let rect = (r.origin.x, r.origin.y, r.size.width, r.size.height);
        let (x, y) = guest_pixel(p.x, p.y, rect, w, h)?;
        Some(Place { x, y, w, h })
    }

    // The place in the window over the middle of a pixel of the guest's.
    fn over(&self, gx: u32, gy: u32) -> Option<NSPoint> {
        let (rect, _, (tw, th)) = self.picture()?;
        let x = rect.origin.x + (gx as f64 + 0.5) * rect.size.width / tw as f64;
        let y = rect.origin.y + rect.size.height - (gy as f64 + 0.5) * rect.size.height / th as f64;
        Some(self.convertPoint_toView(NSPoint::new(x, y), None))
    }

    // One step of a test's script. Keys and the pointer's events go to the view itself: a window that is not key
    // keeps a click for itself.
    pub fn play(&self, step: &Step) {
        let Some(window) = self.window() else {
            return eprintln!("script: no window");
        };
        let (now, wn) = (uptime(), window.windowNumber());
        match step {
            // The guest's keys and no one else's: the view is told itself, and neither AppKit nor macOS hears of an
            // event. A chord of the guest's may be one of theirs, and Shift-Command-Q is Log Out.
            Step::Key(hand, code, flags) => {
                let ty = if *hand == Hand::Flags { NSEventType::FlagsChanged } else { NSEventType::KeyDown };
                match NSEvent::keyEventWithType_location_modifierFlags_timestamp_windowNumber_context_characters_charactersIgnoringModifiers_isARepeat_keyCode(
                    ty, NSPoint::new(0.0, 0.0), NSEventModifierFlags(*flags), now, wn, None, ns_string!(""), ns_string!(""), false, *code) {
                    None => eprintln!("script: no event for {step:?}"),
                    // Whatever has the Mac's keyboard meanwhile, a menu that the person at the Mac has opened say:
                    // these keys do not come from there.
                    Some(ev) => match hand {
                        Hand::Down => self.key_goes_down(&ev),
                        Hand::Up => self.keyUp(&ev),
                        Hand::Flags => self.flagsChanged(&ev),
                    },
                }
            }
            Step::Mouse(how, x, y, flags) => {
                let ty = match how {
                    Mouse::Move => NSEventType::MouseMoved,
                    Mouse::Drag => NSEventType::LeftMouseDragged,
                    Mouse::Press => NSEventType::LeftMouseDown,
                    Mouse::Release => NSEventType::LeftMouseUp,
                };
                let ev = self.over(*x, *y).and_then(|p| {
                    NSEvent::mouseEventWithType_location_modifierFlags_timestamp_windowNumber_context_eventNumber_clickCount_pressure(
                        ty, p, NSEventModifierFlags(*flags), now, wn, None, 0, 1, 1.0)
                });
                let sent = ev.is_some_and(|ev| match how {
                    Mouse::Move | Mouse::Drag => self.pointer(&ev),
                    Mouse::Press => self.button(&ev, button_code(0), true),
                    Mouse::Release => self.button(&ev, button_code(0), false),
                });
                if !sent {
                    eprintln!("script: not sent: {step:?}");
                }
            }
            Step::Size(w, h) => window.setContentSize(NSSize::new(*w, *h)),
            Step::Dump(path) => {
                self.catch_up();
                self.dump(path);
            }
        }
    }

    // Bring the Mac's pointer up to the guest's: its image, whether it shows one, and the size a
    // guest pixel has in the view now.
    fn wear_pointer(&self) {
        let iv = self.ivars();
        let picture = self.picture();
        let scale = picture.map_or(0.0, |(_, s, _)| s);
        let cursor = {
            let mut worn = iv.worn.borrow_mut();
            let news = iv.display().pointer_dirty.swap(false, Ordering::AcqRel);
            if !news && scale == worn.scale {
                return;
            }
            if news {
                let display = iv.display();
                let s = display.shared.lock().unwrap();
                worn.image = s.pointer.clone();
                worn.on = s.pointer_on;
            }
            worn.scale = scale;
            worn.cursor = match &worn.image {
                // A guest that never defined a pointer has none to wear: the Mac's arrow stays.
                None => None,
                Some(_) if scale <= 0.0 => None,
                Some(p) if worn.on => ns_cursor(p, pointer_scale(p.w, p.h, scale)),
                // A guest that hides its pointer is shown none.
                Some(_) => Pointer::new(1, 1, 0, 0, vec![0; 4]).and_then(|p| ns_cursor(&p, 1.0)),
            };
            worn.cursor.clone()
        };
        let Some(window) = self.window() else { return };
        // Also when the picture has gone: the rectangle that was registered for it goes with it.
        window.invalidateCursorRectsForView(self);
        // The rectangles are only looked at when the pointer next moves; one that is resting on the
        // picture would keep its old image until then.
        if let (Some(cursor), Some((rect, _, _)), true) = (cursor, picture, window.isKeyWindow()) {
            let p = self.convertPoint_fromView(window.mouseLocationOutsideOfEventStream(), None);
            let inside = p.x >= rect.origin.x
                && p.y >= rect.origin.y
                && p.x < rect.origin.x + rect.size.width
                && p.y < rect.origin.y + rect.size.height;
            if inside {
                cursor.set();
            }
        }
    }

    // Capture the pointer, or give it back. Captured, the Mac's pointer is put over the middle of
    // the picture, held there and hidden, its moves go to the guest's mouse as motion, and the
    // guest's own pointer is drawn in the picture. Nothing the guest holds is let go of either
    // way: a button comes up on the device it went down on. A capture that cannot hold the Mac's
    // pointer is not made.
    pub fn capture(&self, on: bool) {
        let iv = self.ivars();
        if iv.captured.get() == on {
            return;
        }
        // Only the capture that has just put the Mac's pointer somewhere has a jump to drop.
        iv.skip.set(false);
        if on {
            if !self.seize() {
                return;
            }
        } else {
            self.give_back();
        }
        iv.captured.set(on);
        iv.carry.set((0.0, 0.0));
        // Read after the Mac's pointer was moved: see `stale`.
        iv.turned.set(uptime());
        self.send(Input::Capture(on));
        // The guest's pointer comes into the picture, or goes from it.
        iv.owed.set(true);
        if let Some(window) = self.window() {
            window.setTitle(&NSString::from_str(if on { CAPTURED_TITLE } else { TITLE }));
        }
    }

    // An event made before the pointer last changed hands and taken after it: a queue does that
    // to whatever was made while the chord was on its way. Where it says the pointer is, and how
    // far it says the pointer went, are the other state's. A move made while the pointer was held
    // says the held place, and sent as a place it would put the guest's pointer there; one made
    // while it was free has no jump in it to drop. So such a move is not sent, and such a press
    // or notch is sent with no place.
    //
    // Only an event of the last few seconds before the change is one: nothing waits in a queue
    // for longer. An event is stamped on the clock `uptime` reads, by Apple's word, and no test
    // can be handed a real event to show it. So every event asked about is measured against that
    // clock, the rule does not stand on the two being one (`stale_at`), and --stats says what
    // was measured.
    fn stale(&self, ev: &NSEvent) -> bool {
        let iv = self.ivars();
        let mut lag = iv.lag.get();
        let stale = stale_at(&mut lag, ev.timestamp(), uptime(), iv.turned.get());
        iv.lag.set(lag);
        stale
    }

    // The Mac's side of a capture: its pointer put over the middle of the picture, so that a
    // click is this view's whatever the pointer was over when the chord was pressed (a menu,
    // another window), then held there and hidden. Only a key window's: a click goes to the
    // window the Mac's pointer is over, and a window that is not key does not hold that pointer
    // over itself; its capture stands with the Mac's pointer left alone. Handed back: whether
    // the capture can stand. It cannot when the pointer could not be put there and held: one
    // that is held somewhere else, or hidden and free, clicks on whatever is under it.
    fn seize(&self) -> bool {
        let iv = self.ivars();
        if !self.window().is_some_and(|w| w.isKeyWindow()) {
            return true;
        }
        let b = self.bounds();
        let middle = match self.picture() {
            Some((r, _, _)) => NSPoint::new(
                r.origin.x + r.size.width / 2.0,
                r.origin.y + r.size.height / 2.0,
            ),
            None => NSPoint::new(b.size.width / 2.0, b.size.height / 2.0),
        };
        let Some(p) = self.on_screen(middle) else {
            eprintln!("pointer: not captured: the view is on no screen");
            return false;
        };
        let e = CGWarpMouseCursorPosition(p);
        if e != CGError::Success {
            eprintln!(
                "pointer: not captured: the Mac's pointer could not be put over the picture ({})",
                e.0
            );
            return false;
        }
        let e = CGAssociateMouseAndMouseCursorPosition(false);
        if e != CGError::Success {
            eprintln!(
                "pointer: not captured: the Mac's pointer could not be held ({})",
                e.0
            );
            return false;
        }
        NSCursor::hide();
        iv.seized.set(true);
        // The first move made after this has the jump in it.
        iv.skip.set(true);
        true
    }

    // Give the Mac's pointer back, if it is held. Nothing between taking the flag and letting go
    // can leave early: letting go needs no window, only the place the pointer is put back to
    // does. That place is where the guest's pointer has got to, so that the next place sent is
    // the one the guest already has it at.
    fn give_back(&self) {
        let iv = self.ivars();
        if !iv.seized.replace(false) {
            return;
        }
        let at = match iv.display().shared.lock() {
            Ok(s) => s.pointer_at,
            Err(e) => e.into_inner().pointer_at,
        };
        let there = self.picture().map(|(r, _, (tw, th))| {
            NSPoint::new(
                r.origin.x + (at.0 as f64 + 0.5) * r.size.width / tw as f64,
                r.origin.y + r.size.height - (at.1 as f64 + 0.5) * r.size.height / th as f64,
            )
        });
        let done = |what: &str, e: CGError| {
            if e != CGError::Success {
                eprintln!("pointer: {what} failed ({})", e.0);
            }
        };
        if let Some(p) = there.and_then(|p| self.on_screen(p)) {
            done(
                "putting the Mac's pointer where the guest's is",
                CGWarpMouseCursorPosition(p),
            );
        }
        // Straight after the move: it also ends the moment for which the system holds a pointer
        // still after one.
        done(
            "letting go of the Mac's pointer",
            CGAssociateMouseAndMouseCursorPosition(true),
        );
        NSCursor::unhide();
    }

    // A point of the view where the system counts the pointer's place from: the first screen's
    // top left corner, down.
    fn on_screen(&self, p: NSPoint) -> Option<CGPoint> {
        let window = self.window()?;
        let s = window.convertPointToScreen(self.convertPoint_toView(p, None));
        let top = NSScreen::screens(self.mtm())
            .firstObject()?
            .frame()
            .size
            .height;
        Some(CGPoint::new(s.x, top - s.y))
    }

    // A captured pointer's move. The event says how far the Mac's pointer would have gone, in
    // points; the guest's mouse is moved as many guest pixels as that is in the picture.
    fn motion(&self, ev: &NSEvent) -> bool {
        let iv = self.ivars();
        if iv.skip.replace(false) {
            return false;
        }
        let Some((_, scale, _)) = self.picture() else {
            return false;
        };
        let (mut cx, mut cy) = iv.carry.get();
        let dx = guest_motion(&mut cx, ev.deltaX(), scale);
        let dy = guest_motion(&mut cy, ev.deltaY(), scale);
        iv.carry.set((cx, cy));
        if (dx, dy) != (0, 0) {
            self.send(Input::Rel { dx, dy });
        }
        true
    }

    // Whether a place was sent for the event: none is over a bar. For a captured pointer, whether
    // its motion was taken.
    fn pointer(&self, ev: &NSEvent) -> bool {
        self.settle_modifiers(ev);
        if self.stale(ev) {
            return false;
        }
        if self.ivars().captured.get() {
            return self.motion(ev);
        }
        let at = self.guest_point(ev);
        if let Some(at) = at {
            self.send(Input::Abs(at));
        }
        at.is_some()
    }

    // A press counts only over the picture: over the bars it would land wherever the guest's
    // pointer last was. A release is sent exactly when its press was, wherever it happens: with
    // its place over the picture, and with none off it. Whether the event was sent is handed back.
    // A captured pointer's buttons have no place, and every press of one counts: the guest's
    // pointer is wherever its mouse has moved it.
    fn button(&self, ev: &NSEvent, button: Option<u32>, down: bool) -> bool {
        self.settle_modifiers(ev);
        let Some(button) = button else { return false };
        // No place: the guest's pointer is where its mouse moved it, and not where this event
        // says the Mac's is.
        let stale = self.stale(ev);
        let placeless = self.ivars().captured.get() || stale;
        let at = if placeless {
            None
        } else {
            self.guest_point(ev)
        };
        if down {
            if (!placeless && at.is_none()) || !self.ivars().pressed.borrow_mut().insert(button) {
                return false;
            }
        } else if !self.ivars().pressed.borrow_mut().remove(&button) {
            return false;
        }
        self.send(Input::Button { button, down, at });
        true
    }

    // A fixed run of events, each made as AppKit makes them and handed to the window, so that what reaches
    // QEMU went through the same responder path a person's keys do. The caller reads QEMU's trace.
    fn scripted_input(&self) {
        let iv = self.ivars();
        if let Some(r) = iv.renderer.borrow_mut().as_mut() {
            r.upload(&iv.display(), &mut iv.stats.borrow_mut());
        }
        // A pointer as the guest would define one: three colours, white, a clear pixel whose colour
        // must not show, and a colour at half strength with its alpha multiplied in, which comes
        // out one way if it is taken so and another if the alpha is applied to it again. B, G, R, A.
        iv.display().define_pointer(
            3,
            2,
            1,
            1,
            vec![
                0, 0, 255, 255, 0, 255, 0, 255, 255, 0, 0, 255, // red, green, blue
                255, 255, 255, 255, 30, 20, 10, 0, 20, 50, 100, 128, // white, clear, half
            ],
        );
        iv.display().show_pointer(true);
        let Some(window) = self.window() else {
            eprintln!("scripted: no window");
            return;
        };
        let wn = window.windowNumber();
        let none = NSEventModifierFlags::empty();
        let key = |ty: NSEventType, vk: u16, flags: NSEventModifierFlags, repeat: bool| {
            let ev = NSEvent::keyEventWithType_location_modifierFlags_timestamp_windowNumber_context_characters_charactersIgnoringModifiers_isARepeat_keyCode(
                ty, NSPoint::new(0.0, 0.0), flags, 0.0, wn, None, ns_string!(""), ns_string!(""), repeat, vk);
            match ev {
                Some(ev) => window.sendEvent(&ev),
                None => eprintln!("scripted: no key event for {vk:#x}"),
            }
        };
        let mouse = |ty: NSEventType, p: NSPoint| {
            let ev = NSEvent::mouseEventWithType_location_modifierFlags_timestamp_windowNumber_context_eventNumber_clickCount_pressure(
                ty, p, none, 0.0, wn, None, 0, 1, 1.0);
            match ev {
                Some(ev) => window.sendEvent(&ev),
                None => eprintln!("scripted: no mouse event"),
            }
        };
        key(NSEventType::KeyDown, 0x00, none, false); // A
        key(NSEventType::KeyUp, 0x00, none, false);
        key(NSEventType::KeyDown, 0x7e, none, false); // Up
        key(NSEventType::KeyUp, 0x7e, none, false);
        key(
            NSEventType::FlagsChanged,
            0x38,
            NSEventModifierFlags::Shift,
            false,
        ); // left Shift down, then up
        key(NSEventType::FlagsChanged, 0x38, none, false);
        key(NSEventType::KeyDown, 0x00, none, false); // A held: one repeat
        key(NSEventType::KeyDown, 0x00, none, true);
        key(NSEventType::KeyUp, 0x00, none, false);
        // What AppKit posts when the window stops being where keys go, and when a menu opens. Posted
        // here as AppKit posts them, so that what answers is the app's own wiring.
        let center = NSNotificationCenter::defaultCenter();
        let lose_keys = || unsafe {
            center.postNotificationName_object(NSWindowDidResignKeyNotification, Some(&window))
        };
        // S down, the window loses the keys, another key is typed, and S up arrives late.
        key(NSEventType::KeyDown, 0x01, none, false);
        lose_keys();
        key(NSEventType::KeyDown, 0x04, none, false); // H
        key(NSEventType::KeyUp, 0x04, none, false);
        key(NSEventType::KeyUp, 0x01, none, false);
        // Option goes down and its release never arrives (a menu took it): the next key says no
        // modifier is down, so Option is let go of before that key is sent.
        key(
            NSEventType::FlagsChanged,
            0x3a,
            NSEventModifierFlags::Option,
            false,
        );
        key(NSEventType::KeyDown, 0x0b, none, false); // B
        key(NSEventType::KeyUp, 0x0b, none, false);
        key(NSEventType::FlagsChanged, 0x3a, none, false);
        // E down, a menu opens, another key is typed, and E up arrives late.
        key(NSEventType::KeyDown, 0x0e, none, false);
        unsafe { center.postNotificationName_object(NSMenuDidBeginTrackingNotification, None) };
        key(NSEventType::KeyDown, 0x05, none, false); // G
        key(NSEventType::KeyUp, 0x05, none, false);
        key(NSEventType::KeyUp, 0x0e, none, false);
        // The two Shifts as a keyboard reports them, each with its own bit beside the one they
        // share. Left goes down, the window loses the keys, right goes down, and left comes up:
        // a key the guest no longer holds, which the shared bit alone would take for a press.
        let shift = |own: usize| NSEventModifierFlags(NSEventModifierFlags::Shift.0 | own);
        key(NSEventType::FlagsChanged, 0x38, shift(0x02), false);
        lose_keys();
        key(NSEventType::FlagsChanged, 0x3c, shift(0x06), false);
        key(NSEventType::FlagsChanged, 0x38, shift(0x04), false);
        key(NSEventType::FlagsChanged, 0x3c, none, false);
        // The two Shifts from a source that gives neither a bit of its own. Both go down, the
        // window loses the keys, and the left one comes up while the right one holds the flag
        // they share: nothing tells that from a press, and it is sent as one, let go of when
        // the flag clears.
        key(
            NSEventType::FlagsChanged,
            0x38,
            NSEventModifierFlags::Shift,
            false,
        );
        key(
            NSEventType::FlagsChanged,
            0x3c,
            NSEventModifierFlags::Shift,
            false,
        );
        lose_keys();
        key(
            NSEventType::FlagsChanged,
            0x38,
            NSEventModifierFlags::Shift,
            false,
        );
        key(NSEventType::FlagsChanged, 0x3c, none, false);
        // The pointer: the middle of the view, then the centre of guest pixel (10, 10).
        let b = self.bounds();
        let (tw, th) = iv
            .renderer
            .borrow()
            .as_ref()
            .map(|r| r.tex_size)
            .unwrap_or((0, 0));
        if tw == 0 || th == 0 {
            eprintln!("scripted: no scanout, pointer events skipped");
            return;
        }
        let scale = (b.size.width / tw as f64).min(b.size.height / th as f64);
        let at = |gx: f64, gy: f64| {
            let x = (b.size.width - tw as f64 * scale) / 2.0 + gx * scale;
            let y_top = (b.size.height - th as f64 * scale) / 2.0 + gy * scale;
            self.convertPoint_toView(NSPoint::new(x, b.size.height - y_top), None)
        };
        let mid = at(tw as f64 / 2.0, th as f64 / 2.0);
        mouse(NSEventType::MouseMoved, mid);
        mouse(NSEventType::LeftMouseDown, mid);
        mouse(NSEventType::LeftMouseUp, mid);
        // A key between the two positions: adjacent positions may be sent as one, and the test wants both.
        key(NSEventType::KeyDown, 0x03, none, false); // F
        key(NSEventType::KeyUp, 0x03, none, false);
        let corner = at(10.5, 10.5);
        mouse(NSEventType::RightMouseDown, corner);
        mouse(NSEventType::RightMouseUp, corner);
        // Control goes down and its release is never seen. The next thing is a click whose flags
        // say no modifier is down: Control is let go of before the button goes down.
        key(
            NSEventType::FlagsChanged,
            0x3b,
            NSEventModifierFlags::Control,
            false,
        );
        mouse(NSEventType::RightMouseDown, corner);
        mouse(NSEventType::RightMouseUp, corner);
        key(NSEventType::FlagsChanged, 0x3b, none, false);
        // A wheel notch over the same pixel. AppKit makes no scroll events, so Core Graphics does;
        // the event belongs to no window, and its place is read as it is given. Core Graphics
        // counts down from the top of the first screen, AppKit up from its bottom.
        let top = NSScreen::screens(self.mtm())
            .firstObject()
            .map_or(0.0, |s| s.frame().size.height);
        let notch = CGEvent::new_scroll_wheel_event2(None, CGScrollEventUnit::Line, 1, 1, 0, 0);
        if let Some(cg) = &notch {
            CGEvent::set_location(Some(cg), CGPoint::new(corner.x, top - corner.y));
        }
        match notch.and_then(|cg| NSEvent::eventWithCGEvent(&cg)) {
            Some(ev) => unsafe { msg_send![self, scrollWheel: &*ev] },
            None => eprintln!("scripted: no scroll event"),
        }
        // The left button, handed to the view itself: a window that is not active keeps a left
        // click for its own activation, so the window's routing of one is not what is tried here.
        let left = |down: bool, p: NSPoint| {
            let ty = if down {
                NSEventType::LeftMouseDown
            } else {
                NSEventType::LeftMouseUp
            };
            let ev = NSEvent::mouseEventWithType_location_modifierFlags_timestamp_windowNumber_context_eventNumber_clickCount_pressure(
                ty, p, none, 0.0, wn, None, 0, 1, 1.0);
            match (ev, down) {
                (Some(ev), true) => unsafe { msg_send![self, mouseDown: &*ev] },
                (Some(ev), false) => unsafe { msg_send![self, mouseUp: &*ev] },
                (None, _) => eprintln!("scripted: no mouse event"),
            }
        };
        left(true, mid);
        left(false, mid);
        // The letterbox bar, outside the picture. A click there is nobody's in the guest.
        let bar = self.convertPoint_toView(NSPoint::new(1.0, b.size.height / 2.0), None);
        mouse(NSEventType::RightMouseDown, bar);
        mouse(NSEventType::RightMouseUp, bar);
        // A press over the picture let go of over the bar: the release is sent, without a position.
        mouse(NSEventType::RightMouseDown, corner);
        mouse(NSEventType::RightMouseUp, bar);
        // A button held when the window loses the keys is let go of then, and its own release is late.
        left(true, mid);
        lose_keys();
        left(false, mid);
        // A move over the bar reaches the guest as nothing.
        mouse(NSEventType::MouseMoved, bar);
        // A modifier whose release is never seen is let go of by whatever comes next, before
        // it: here by a move, with nothing else.
        key(
            NSEventType::FlagsChanged,
            0x3a,
            NSEventModifierFlags::Option,
            false,
        );
        mouse(NSEventType::MouseMoved, mid);
        key(NSEventType::FlagsChanged, 0x3a, none, false);
        // And by a click over the bar and a scroll over it, which send nothing of their own.
        // What reaches QEMU cannot show when the release was sent, the late one would look the
        // same, so the view says what the guest holds after each.
        let let_go = |what: &str, vk: u16| {
            let verdict = if iv.held.borrow().holds(vk) {
                "DID NOT let go of"
            } else {
                "let go of"
            };
            eprintln!("scripted: {what} over the bar {verdict} the modifier");
        };
        key(
            NSEventType::FlagsChanged,
            0x38,
            NSEventModifierFlags::Shift,
            false,
        );
        mouse(NSEventType::RightMouseDown, bar);
        let_go("a click", 0x38);
        mouse(NSEventType::RightMouseUp, bar);
        key(NSEventType::FlagsChanged, 0x38, none, false);
        key(
            NSEventType::FlagsChanged,
            0x3b,
            NSEventModifierFlags::Control,
            false,
        );
        // Core Graphics gives an event it makes the modifiers that are down on the Mac just
        // then; this one must say that none is.
        let over_bar = CGEvent::new_scroll_wheel_event2(None, CGScrollEventUnit::Line, 1, 1, 0, 0);
        if let Some(cg) = &over_bar {
            CGEvent::set_location(Some(cg), CGPoint::new(bar.x, top - bar.y));
            CGEvent::set_flags(Some(cg), CGEventFlags(0));
        }
        match over_bar.and_then(|cg| NSEvent::eventWithCGEvent(&cg)) {
            Some(ev) => unsafe { msg_send![self, scrollWheel: &*ev] },
            None => eprintln!("scripted: no scroll event"),
        }
        let_go("a scroll", 0x3b);
        key(NSEventType::FlagsChanged, 0x3b, none, false);
        // The same through NSApplication, as the event loop delivers them: a key-up while Command is held is
        // the one AppKit keeps to itself.
        let app = objc2_app_kit::NSApplication::sharedApplication(self.mtm());
        let akey = |ty: NSEventType, vk: u16, flags: NSEventModifierFlags| {
            let ev = NSEvent::keyEventWithType_location_modifierFlags_timestamp_windowNumber_context_characters_charactersIgnoringModifiers_isARepeat_keyCode(
                ty, NSPoint::new(0.0, 0.0), flags, 0.0, wn, None, ns_string!("d"), ns_string!("d"), false, vk);
            if let Some(ev) = ev {
                app.sendEvent(&ev);
            }
        };
        let cmd = NSEventModifierFlags::Command;
        akey(NSEventType::KeyDown, 0x02, none); // control: D down/up with no modifier -> 32, 32
        akey(NSEventType::KeyUp, 0x02, none);
        let fl = NSEvent::keyEventWithType_location_modifierFlags_timestamp_windowNumber_context_characters_charactersIgnoringModifiers_isARepeat_keyCode(
            NSEventType::FlagsChanged, NSPoint::new(0.0, 0.0), cmd, 0.0, wn, None, ns_string!(""), ns_string!(""), false, 0x37);
        if let Some(ev) = fl {
            app.sendEvent(&ev);
        } // Command down -> 219
        akey(NSEventType::KeyDown, 0x02, cmd); // D down with Command -> 32
        // Held: a repeat of it is no second press.
        if let Some(ev) = NSEvent::keyEventWithType_location_modifierFlags_timestamp_windowNumber_context_characters_charactersIgnoringModifiers_isARepeat_keyCode(
            NSEventType::KeyDown, NSPoint::new(0.0, 0.0), cmd, 0.0, wn, None, ns_string!("d"), ns_string!("d"), true, 0x02) {
            app.sendEvent(&ev);
        }
        akey(NSEventType::KeyUp, 0x02, cmd); // D up with Command -> 32 release, IF AppKit delivers it
        // The grave accent with Command is AppKit's, for the next window, and never a view's keyDown: the guest's here.
        if let Some(ev) = NSEvent::keyEventWithType_location_modifierFlags_timestamp_windowNumber_context_characters_charactersIgnoringModifiers_isARepeat_keyCode(
            NSEventType::KeyDown, NSPoint::new(0.0, 0.0), cmd, 0.0, wn, None, ns_string!("`"), ns_string!("`"), false, 0x32) {
            app.sendEvent(&ev);
        }
        akey(NSEventType::KeyUp, 0x32, cmd);
        // An item of the app's own menu has its key before the guest does, and only the key it names: with Shift as
        // well it is the guest's, the letter small as some layouts have it, or closing a tile would be Quit; and the
        // Shift that no event said was down goes down first. K has Shift in its item, as a person can give one, and the
        // item is in a menu inside the menu. With
        // Control or Option as well the view does not take a key. J, for which macOS has nothing: Q with either
        // would leave the session or lock it.
        if let Some(menu) = app.mainMenu().and_then(|bar| bar.itemAtIndex(0)?.submenu()) {
            let named = |other: NSEventModifierFlags, name: &NSString, vk: u16, window: isize| {
                NSEvent::keyEventWithType_location_modifierFlags_timestamp_windowNumber_context_characters_charactersIgnoringModifiers_isARepeat_keyCode(
                    NSEventType::KeyDown, NSPoint::new(0.0, 0.0), cmd | other, 0.0, window, None, name, name, false, vk)
            };
            let j = |other: NSEventModifierFlags, name: &NSString| named(other, name, 0x26, wn);
            // SAFETY: the selector is this view's own, and the view outlives the script.
            unsafe {
                let it = menu.addItemWithTitle_action_keyEquivalent(ns_string!("Trial"), Some(sel!(scriptedItem:)), ns_string!("j"));
                it.setTarget(Some(self));
                for ev in [j(none, ns_string!("j")), j(NSEventModifierFlags::Shift, ns_string!("j"))].into_iter().flatten() {
                    app.sendEvent(&ev);
                }
                menu.removeItem(&it);
            }
            akey(NSEventType::KeyUp, 0x26, cmd | NSEventModifierFlags::Shift);
            // The keyboard's own event has the letter two ways, with Shift and with Command, and NSMenu goes by both:
            // this one is made as macOS makes them, on the layout that the Mac has, and is no window's.
            let k = CGEvent::new_keyboard_event(None, 0x28, true).and_then(|cg| {
                CGEvent::set_flags(Some(&cg), CGEventFlags((cmd | NSEventModifierFlags::Shift).0 as u64));
                NSEvent::eventWithCGEvent(&cg)
            });
            match k.and_then(|ev| Some((ev.characters()?, ev))) {
                // SAFETY: as above.
                Some((letter, ev)) => unsafe {
                    let inner = NSMenu::new(self.mtm());
                    let holder = menu.addItemWithTitle_action_keyEquivalent(ns_string!("Trial"), None, ns_string!(""));
                    holder.setSubmenu(Some(&inner));
                    let it = inner.addItemWithTitle_action_keyEquivalent(ns_string!("Trial"), Some(sel!(scriptedItem:)), &letter.lowercaseString());
                    it.setTarget(Some(self));
                    it.setKeyEquivalentModifierMask(cmd | NSEventModifierFlags::Shift);
                    if !self.command_key(&ev) {
                        eprintln!("scripted: wrong: K with Shift and Command was not taken");
                    }
                    menu.removeItem(&holder);
                },
                None => eprintln!("scripted: wrong: no event was made for K"),
            }
            for (other, name) in [(NSEventModifierFlags::Control, "Control"), (NSEventModifierFlags::Option, "Option")] {
                if j(other, ns_string!("j")).is_none_or(|ev| self.command_key(&ev)) {
                    eprintln!("scripted: wrong: J with Command and {name} was taken");
                }
            }
            // A key for another window of the app's, a question say, is not the guest's.
            // SAFETY: released-when-closed is turned off, as a window outside a controller needs.
            let other = unsafe {
                let frame = NSRect::new(NSPoint::new(0.0, 0.0), NSSize::new(80.0, 40.0));
                let w = NSWindow::initWithContentRect_styleMask_backing_defer(
                    NSWindow::alloc(self.mtm()), frame, NSWindowStyleMask::Titled, NSBackingStoreType::Buffered, false);
                w.setReleasedWhenClosed(false);
                w
            };
            // It is asked and not sent: AppKit gives a key to the window that has the keys, whichever the event names,
            // and which one has them, if any, depends on who is at the Mac.
            for (window, guests) in [(wn, true), (other.windowNumber(), false)] {
                let ev = named(none, ns_string!("j"), 0x26, window).filter(|ev| ev.window(self.mtm()).is_some());
                if ev.is_none_or(|ev| with_the_keys(&ev, self.mtm()).is_some() != guests) {
                    eprintln!("scripted: wrong: whose J with Command is, in a window of the guest's: {guests}");
                }
            }
            other.close();
            // What a menu that is open lets go by is not the guest's, neither with Command nor as the letter alone. As
            // it opens the guest's keys are let go of, Command among them, and none is pressed again meanwhile. A
            // test's script goes on typing: its K is the guest's.
            unsafe { center.postNotificationName_object(NSMenuDidBeginTrackingNotification, None) };
            for flags in [Some(cmd), Some(none), None] {
                let (app, view) = (app.clone(), self.retain());
                let ev = flags.and_then(|flags| NSEvent::keyEventWithType_location_modifierFlags_timestamp_windowNumber_context_characters_charactersIgnoringModifiers_isARepeat_keyCode(
                    NSEventType::KeyDown, NSPoint::new(0.0, 0.0), flags, 0.0, wn, None, ns_string!("j"), ns_string!("j"), false, 0x26));
                let block = RcBlock::new(move || match &ev {
                    _ if !a_menu_has_the_keys() => {}
                    Some(ev) => {
                        eprintln!("scripted: J while a menu has the keys");
                        app.sendEvent(ev);
                    }
                    None => [Hand::Down, Hand::Up].into_iter().for_each(|hand| view.play(&Step::Key(hand, 0x28, 0))),
                });
                // SAFETY: a constant of AppKit's, and the block runs on this thread, before the loop below ends.
                unsafe {
                    let here = NSRunLoop::currentRunLoop();
                    here.performInModes_block(&NSArray::from_slice(&[NSEventTrackingRunLoopMode]), &block);
                    here.runMode_beforeDate(NSEventTrackingRunLoopMode, &NSDate::dateWithTimeIntervalSinceNow(0.1));
                }
            }
        }
        // Log Out's chord is macOS's again when no guest is on the screen.
        if let Some(w) = self.window() {
            let before = shows_a_guest(&app);
            w.orderOut(None);
            eprintln!("scripted: a guest is on the screen: {before}, and with its window away: {}", shows_a_guest(&app));
            w.orderFrontRegardless();
        }
        let fl = NSEvent::keyEventWithType_location_modifierFlags_timestamp_windowNumber_context_characters_charactersIgnoringModifiers_isARepeat_keyCode(
            NSEventType::FlagsChanged, NSPoint::new(0.0, 0.0), none, 0.0, wn, None, ns_string!(""), ns_string!(""), false, 0x37);
        if let Some(ev) = fl {
            app.sendEvent(&ev);
        } // Command up -> 219 release
          // The left button goes down and the run ends with it down: it is let go of on the way out.
        left(true, mid);
        eprintln!(
            "scripted: sent; view {}x{} points, scanout {tw}x{th}, scale {scale:.4}",
            b.size.width, b.size.height
        );
    }

    // The end of a timed run: bring the texture up to date whether or not a frame was ever due, and
    // write what the pipeline makes of it.
    pub fn finish(&self) {
        let iv = self.ivars();
        self.catch_up();
        let b = self.bounds();
        let told = match iv.told.get() {
            Some(t) => format!(
                "told {}x{} px {}x{} mm, {} tellings",
                t.width,
                t.height,
                t.width_mm,
                t.height_mm,
                iv.tellings.get()
            ),
            None => "told nothing".to_string(),
        };
        eprintln!(
            "size: view {}x{} points at {}, {told}",
            b.size.width,
            b.size.height,
            self.window().map_or(0.0, |w| w.backingScaleFactor())
        );
        if let Some(r) = iv.renderer.borrow().as_ref() {
            let worn = iv.worn.borrow();
            let pointer = match (&worn.image, &worn.cursor) {
                (None, _) => "none".to_string(),
                (Some(p), cursor) => format!(
                    "{}x{} hot {},{} {}",
                    p.w,
                    p.h,
                    p.hot_x,
                    p.hot_y,
                    match (cursor.is_some(), worn.on) {
                        (false, _) => "NOT WORN",
                        (true, true) => "shown",
                        (true, false) => "hidden",
                    }
                ),
            };
            eprintln!(
                "finish: {} display-link ticks, {} presented frames, texture {}x{}, pixels {}, pointer {}",
                iv.ticks.get(),
                iv.presented.get(),
                r.tex_size.0,
                r.tex_size.1,
                r.way.said(),
                pointer
            );
            if iv.opts.print_stats {
                let mut total = iv.total.borrow_mut();
                total.add(&iv.stats.borrow());
                eprintln!(
                    "stats in all: {}{}",
                    total.line(),
                    lag_said(iv.lag.get().ever)
                );
            }
        }
        if let Some(path) = &iv.opts.dump {
            self.dump(path);
        }
    }

    // The frame and the pointer as the guest has them now. A display that sleeps gives no ticks, and a
    // script does not wait for one.
    fn catch_up(&self) {
        let iv = self.ivars();
        if let Some(r) = iv.renderer.borrow_mut().as_mut() {
            r.upload(&iv.display(), &mut iv.stats.borrow_mut());
        }
        self.wear_pointer();
        if let Some(r) = iv.renderer.borrow_mut().as_mut() {
            self.draw_pointer(r);
        }
    }

    // The pipeline's output as a PPM, and beside it the pointer that the Mac wears.
    fn dump(&self, path: &str) {
        let iv = self.ivars();
        let (guard, worn) = (iv.renderer.borrow(), iv.worn.borrow());
        let Some(r) = guard.as_ref() else {
            return eprintln!("dump: nothing is drawn yet");
        };
        match r.snapshot() {
            Some((w, h, rgb)) => {
                let mut out = format!("P6\n{w} {h}\n255\n").into_bytes();
                out.extend_from_slice(&rgb);
                match std::fs::write(path, out) {
                    Ok(()) => eprintln!("dump: {w}x{h} to {path}"),
                    Err(e) => eprintln!("dump: {path}: {e}"),
                }
            }
            None => eprintln!("dump: no scanout to show"),
        }
        // The pointer the Mac wears, beside the picture: <name>-pointer.ppm.
        if let (Some(p), Some(cursor), true) = (&worn.image, &worn.cursor, worn.on) {
            let beside = format!("{}-pointer.ppm", path.trim_end_matches(".ppm"));
            match over_grey(cursor, p.w, p.h) {
                Some(rgb) => {
                    let mut out = format!("P6\n{} {}\n255\n", p.w, p.h).into_bytes();
                    out.extend_from_slice(&rgb);
                    match std::fs::write(&beside, out) {
                        Ok(()) => eprintln!("dump: pointer {}x{} to {beside}", p.w, p.h),
                        Err(e) => eprintln!("dump: {beside}: {e}"),
                    }
                }
                None => eprintln!("dump: the pointer could not be drawn"),
            }
        }
    }

    // What the pass draws of the guest's pointer from here on. A captured pointer is drawn: the
    // image the guest shows, where the guest has it. Whether that changes the frame.
    fn draw_pointer(&self, r: &mut Renderer) -> bool {
        let iv = self.ivars();
        let drawn = match (iv.captured.get(), iv.worn.try_borrow()) {
            (true, Ok(worn)) if worn.on => worn
                .image
                .clone()
                .map(|image| (image, iv.display().shared.lock().unwrap().pointer_at)),
            _ => None,
        };
        r.set_pointer(drawn.as_ref().map(|(image, at)| (image, *at)))
    }

    fn frame(&self) {
        let iv = self.ivars();
        let mut guard = iv.renderer.borrow_mut();
        let Some(r) = guard.as_mut() else { return };
        let t0 = Instant::now();
        let scale = self.window().map(|w| w.backingScaleFactor()).unwrap_or(1.0);
        let b = self.bounds();
        let want = (pixels(b.size.width, scale), pixels(b.size.height, scale));
        let mut changed = false;
        if want != r.drawable_size {
            r.layer.setContentsScale(scale);
            r.layer.setDrawableSize(CGSize {
                width: want.0 as f64,
                height: want.1 as f64,
            });
            r.drawable_size = want;
            changed = true;
        }
        let mut stats = iv.stats.borrow_mut();
        if iv.display().dirty.swap(false, Ordering::AcqRel) {
            changed |= r.upload(&iv.display(), &mut stats);
        }
        changed |= self.draw_pointer(r);
        if changed {
            iv.owed.set(true);
        }
        if !iv.owed.get() || !r.present() {
            return;
        }
        iv.owed.set(false);
        iv.presented.set(iv.presented.get() + 1);
        let us = t0.elapsed().as_micros() as u64;
        stats.frames += 1;
        stats.frame_us += us;
        stats.frame_us_max = stats.frame_us_max.max(us);
        if iv.opts.print_stats {
            let since = iv.stats_since.get().unwrap_or(t0);
            if iv.stats_since.get().is_none() {
                iv.stats_since.set(Some(t0));
            }
            if since.elapsed().as_secs_f64() >= 1.0 {
                let s = std::mem::take(&mut *stats);
                iv.total.borrow_mut().add(&s);
                eprintln!(
                    "stats: {}, texture {}x{}, drawable {}x{}{}",
                    s.line(),
                    r.tex_size.0,
                    r.tex_size.1,
                    r.drawable_size.0,
                    r.drawable_size.1,
                    lag_said(iv.lag.get().ever)
                );
                iv.stats_since.set(Some(Instant::now()));
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{is_with_shift, 
        began, button_code, fit, guest_motion, guest_pixel, lag_said, notches, place,
        pointer_scale, replace, stale_at, stamp, uptime, Lag, Renderer, Stats, Way, LAG_MOST,
        LAG_SPAN, STALE_WITHIN,
    };
    use crate::display::{pixels, Display, Order, Pointer, Rect};
    use objc2::runtime::ProtocolObject;
    use objc2_metal::{
        MTLCommandBuffer, MTLCommandQueue, MTLCreateSystemDefaultDevice, MTLDevice, MTLOrigin,
        MTLPixelFormat, MTLRegion, MTLSize, MTLTexture, MTLTextureDescriptor, MTLTextureUsage,
    };
    use std::ptr::NonNull;
    use std::sync::atomic::Ordering;
    use std::sync::Arc;

    fn texture(
        device: &ProtocolObject<dyn MTLDevice>,
        w: u32,
        h: u32,
        target: bool,
    ) -> objc2::rc::Retained<ProtocolObject<dyn MTLTexture>> {
        let d = unsafe {
            MTLTextureDescriptor::texture2DDescriptorWithPixelFormat_width_height_mipmapped(
                MTLPixelFormat::BGRA8Unorm,
                w as usize,
                h as usize,
                false,
            )
        };
        if target {
            d.setUsage(MTLTextureUsage::RenderTarget | MTLTextureUsage::ShaderRead);
        }
        device.newTextureWithDescriptor(&d).unwrap()
    }

    // The texture's pixels, four bytes each, rows w * 4 apart.
    fn read(tex: &ProtocolObject<dyn MTLTexture>, w: u32, h: u32) -> Vec<u8> {
        let mut out = vec![0u8; w as usize * h as usize * 4];
        let region = MTLRegion {
            origin: MTLOrigin { x: 0, y: 0, z: 0 },
            size: MTLSize {
                width: w as usize,
                height: h as usize,
                depth: 1,
            },
        };
        unsafe {
            tex.getBytes_bytesPerRow_fromRegion_mipmapLevel(
                NonNull::new_unchecked(out.as_mut_ptr() as *mut std::ffi::c_void),
                w as usize * 4,
                region,
                0,
            );
        }
        out
    }

    #[test]
    fn a_shortcut_with_shift_is_found_by_any_sign_of_its_key() {
        // A key's sign with Shift and Command, with Shift alone, and with neither, on an American keyboard.
        let key = |s: [&str; 3]| s.map(str::to_string);
        let (q, minus, slash, one) = (key(["q", "Q", "q"]), key(["-", "_", "-"]), key(["/", "?", "/"]), key(["1", "!", "1"]));
        for (shortcut, says_shift, signs) in [
            ("q", true, &q), ("Q", false, &q), ("Q", true, &q),
            ("-", true, &minus), ("_", true, &minus), ("_", false, &minus),
            ("?", false, &slash), ("/", true, &slash), ("1", true, &one), ("!", false, &one),
        ] {
            assert!(is_with_shift(shortcut, says_shift, signs), "{shortcut} {says_shift}");
        }
        // One without Shift is not meant, nor another key's, nor none.
        for (shortcut, says_shift, signs) in [("q", false, &q), ("-", false, &minus), ("/", false, &slash), ("w", true, &q), ("", true, &q), ("", false, &q)] {
            assert!(!is_with_shift(shortcut, says_shift, signs), "{shortcut} {says_shift}");
        }
        // A layout whose Shift changes nothing on the key, and one that has Latin's letter with Command alone.
        assert!(!is_with_shift("q", false, &key(["q", "q", "q"])));
        assert!(is_with_shift("q", true, &key(["Q", "\u{419}", "\u{439}"])));
        assert!(!is_with_shift("", true, &key(["", "", ""])), "a dead key has no sign, and an item without a shortcut none");
    }

    #[test]
    fn a_picture_is_fitted_whole_and_centred() {
        assert_eq!(
            fit(4.0, 2.0, 400.0, 300.0),
            Some((0.0, 50.0, 400.0, 200.0, 100.0))
        );
        assert_eq!(
            fit(2.0, 4.0, 400.0, 300.0),
            Some((125.0, 0.0, 150.0, 300.0, 75.0))
        );
        assert_eq!(
            fit(4.0, 2.0, 400.0, 200.0),
            Some((0.0, 0.0, 400.0, 200.0, 100.0))
        );
        assert_eq!(
            fit(640.0, 480.0, 320.0, 240.0),
            Some((0.0, 0.0, 320.0, 240.0, 0.5))
        );
        for (tw, th, w, h) in [
            (0.0, 2.0, 4.0, 4.0),
            (2.0, 0.0, 4.0, 4.0),
            (2.0, 2.0, 0.0, 4.0),
            (2.0, 2.0, 4.0, -1.0),
        ] {
            assert_eq!(fit(tw, th, w, h), None);
        }
    }

    #[test]
    fn a_picture_a_pixel_of_its_own_short_of_the_view_keeps_a_whole_scale() {
        // What a guest makes of 3025 x 1891 over two, and over four of 3027 x 1893: the remainder is
        // a bar, on the right and at the bottom when it is one pixel.
        assert_eq!(
            fit(1512.0, 945.0, 3025.0, 1891.0),
            Some((0.0, 0.0, 3024.0, 1890.0, 2.0))
        );
        assert_eq!(
            fit(756.0, 473.0, 3027.0, 1893.0),
            Some((1.0, 0.0, 3024.0, 1892.0, 4.0))
        );
        // A picture of another shape than the view: the side that limits it decides.
        assert_eq!(
            fit(1280.0, 800.0, 2561.0, 1700.0),
            Some((0.0, 50.0, 2560.0, 1600.0, 2.0))
        );
        // The same on its side, where the height limits.
        assert_eq!(
            fit(800.0, 1280.0, 1700.0, 2561.0),
            Some((50.0, 0.0, 1600.0, 2560.0, 2.0))
        );
        // A view one pixel larger than its picture each way shows it a pixel to a pixel.
        assert_eq!(
            fit(2560.0, 1600.0, 2561.0, 1601.0),
            Some((0.0, 0.0, 2560.0, 1600.0, 1.0))
        );
        // The bound is one of the picture's own pixels, counted: at it, and one view pixel past it.
        assert_eq!(fit(4.0, 2.0, 10.0, 91.0), Some((1.0, 43.0, 8.0, 4.0, 2.0)));
        assert_eq!(
            fit(4.0, 2.0, 11.0, 91.0),
            Some((0.0, 42.0, 11.0, 6.0, 2.75))
        );
        // Past it the view is filled, as any picture far from a whole scale is.
        assert_eq!(
            fit(1280.0, 800.0, 2800.0, 1800.0),
            Some((0.0, 25.0, 2800.0, 1750.0, 2.1875))
        );
        // A picture larger than the view is never at a whole scale: there is none below one.
        assert_eq!(
            fit(1280.0, 800.0, 640.0, 200.0),
            Some((160.0, 0.0, 320.0, 200.0, 0.25))
        );
    }

    #[test]
    fn a_filled_picture_has_whole_pixels_inside_the_view() {
        // The height bounds the scale and 480 times it is a hair over 1000 in floating point: the
        // picture takes the 1000 rows, from the first, and the nearest whole number of columns.
        assert_eq!(
            fit(640.0, 480.0, 1334.0, 1000.0),
            Some((0.0, 0.0, 1333.0, 1000.0, 1000.0 / 480.0))
        );
        // A picture so flat that its height rounds to nothing is a row high.
        assert_eq!(
            fit(16384.0, 1.0, 100.0, 100.0),
            Some((0.0, 49.0, 100.0, 1.0, 100.0 / 16384.0))
        );
        let mut filled = 0u32;
        for (tw, th) in [
            (640u32, 480u32),
            (1024, 768),
            (1280, 800),
            (800, 1280),
            (1512, 945),
            (37, 91),
            (16384, 1),
            (1, 16384),
        ] {
            for w in (1u32..4000).step_by(7).chain([1334, 16384, 65535]) {
                for h in [1u32, 2, 199, 480, 500, 767, 1000, 1117, 2160, 16384] {
                    let at = format!("{tw}x{th} in {w}x{h}");
                    let (x, y, vw, vh, scale) =
                        fit(tw as f64, th as f64, w as f64, h as f64).unwrap();
                    for v in [x, y, vw, vh] {
                        assert_eq!(v, v.floor(), "{at}");
                    }
                    assert!(x >= 0.0 && y >= 0.0 && vw >= 1.0 && vh >= 1.0, "{at}");
                    assert!(x + vw <= w as f64 && y + vh <= h as f64, "{at}");
                    if scale < 1.0 || scale != scale.floor() {
                        filled += 1;
                        assert!(vw == w as f64 || vh == h as f64, "{at}");
                        assert!(
                            x <= (w as f64 - vw) / 2.0 && y <= (h as f64 - vh) / 2.0,
                            "{at}"
                        );
                    } else {
                        assert_eq!((vw, vh), (tw as f64 * scale, th as f64 * scale), "{at}");
                    }
                }
            }
        }
        assert!(filled > 10000, "{filled}");
    }

    #[test]
    fn every_picture_a_guest_fits_to_a_view_is_drawn_whole() {
        // A view's size over k with the remainder dropped, as libhalcyon's fit_mode makes a mode.
        let mut n = 0u32;
        for long in 640u32..=8192 {
            for short in [
                200u32, 399, 400, 401, 480, 481, 720, 768, 945, 1117, 1964, 2234, 3384,
            ] {
                for (w, h) in [(long, short), (short, long)] {
                    for k in 2..=4u32 {
                        let (tw, th) = (w / k, h / k);
                        n += 1;
                        assert_eq!(
                            fit(tw as f64, th as f64, w as f64, h as f64),
                            Some((
                                ((w - tw * k) / 2) as f64,
                                ((h - th * k) / 2) as f64,
                                (tw * k) as f64,
                                (th * k) as f64,
                                k as f64
                            )),
                            "{w}x{h} over {k}"
                        );
                    }
                }
            }
        }
        assert!(n > 500000, "{n}");
    }

    #[test]
    fn a_pointer_over_the_picture_is_over_the_pixel_drawn_there() {
        // A whole scale with half a point of bar on the right and below (two pixels to a point).
        let (tw, th) = (1512, 945);
        let (x, y, w, h, _) = place(tw, th, 1512.5, 945.5, 2.0).unwrap();
        let r = (x, y, w, h);
        assert_eq!(guest_pixel(0.25, 945.25, r, tw, th), Some((0, 0)));
        assert_eq!(guest_pixel(1511.75, 0.75, r, tw, th), Some((1511, 944)));
        assert_eq!(guest_pixel(1512.25, 500.0, r, tw, th), None);
        assert_eq!(guest_pixel(100.0, 0.25, r, tw, th), None);
        // The top edge is the first row's and the bottom edge is nobody's; left and right likewise.
        assert_eq!(guest_pixel(0.0, 945.5, r, tw, th), Some((0, 0)));
        assert_eq!(guest_pixel(0.0, 0.5, r, tw, th), None);
        assert_eq!(guest_pixel(1512.0, 945.5, r, tw, th), None);
        assert_eq!(guest_pixel(-0.25, 500.0, r, tw, th), None);
        assert_eq!(guest_pixel(f64::NAN, 500.0, r, tw, th), None);
        // A filled picture is stretched each way by its own amount: 640 columns over 1333 pixels
        // and 480 rows over 1000. Its last column and its last row are the last ones drawn.
        let (tw, th) = (640, 480);
        let (x, y, w, h, _) = place(tw, th, 1334.0, 1000.0, 1.0).unwrap();
        let r = (x, y, w, h);
        assert_eq!(r, (0.0, 0.0, 1333.0, 1000.0));
        assert_eq!(guest_pixel(1332.5, 0.5, r, tw, th), Some((639, 479)));
        assert_eq!(guest_pixel(1333.5, 0.5, r, tw, th), None);
        assert_eq!(guest_pixel(0.5, 999.5, r, tw, th), Some((0, 0)));
        assert_eq!(guest_pixel(666.5, 500.5, r, tw, th), Some((320, 239)));
        assert_eq!(guest_pixel(1.0, 1.0, r, 0, th), None);
        // Three rows drawn as one, a hundred columns as ten: the two ways differ by thirty times.
        let (x, y, w, h, _) = place(100, 3, 10.0, 10.0, 1.0).unwrap();
        assert_eq!((x, y, w, h), (0.0, 5.0, 10.0, 1.0));
        assert_eq!(guest_pixel(5.5, 5.5, (x, y, w, h), 100, 3), Some((55, 1)));
        // Anywhere inside, to the last number below the far edges, is a pixel the scanout has.
        for w in 1..4000u32 {
            for n in [1u32, 3, 640, 1000, 1512, 16384] {
                let side = w as f64;
                let last = f64::from_bits(side.to_bits() - 1);
                let r = (0.0, 0.0, side, side);
                assert_eq!(
                    guest_pixel(last, side - last, r, n, n),
                    Some((n - 1, n - 1))
                );
                assert_eq!(guest_pixel(0.0, side, r, n, n), Some((0, 0)));
            }
        }
    }

    #[test]
    fn the_pointer_takes_the_place_the_drawing_takes() {
        // 1512.5 x 945.5 points at two pixels to a point are 3025 x 1891 pixels: the picture is drawn
        // from the top left corner and the odd row is a bar at the bottom, half a point high.
        assert_eq!(
            place(1512, 945, 1512.5, 945.5, 2.0),
            Some((0.0, 0.5, 1512.0, 945.0, 1.0))
        );
        // One pixel to a point: a bar of one row above and two below.
        assert_eq!(
            place(100, 50, 201.0, 103.0, 1.0),
            Some((0.0, 2.0, 200.0, 100.0, 2.0))
        );
        // Bars that are even stay even.
        assert_eq!(
            place(4, 2, 200.0, 150.0, 2.0),
            Some((0.0, 25.0, 200.0, 100.0, 50.0))
        );
        assert_eq!(place(4, 2, 200.0, 150.0, 0.0), None);
        assert_eq!(place(0, 2, 200.0, 150.0, 2.0), None);
    }

    #[test]
    fn a_button_keeps_its_meaning() {
        // AppKit: left, right, middle, then the side buttons. QEMU: left 0, middle 1, right 2, side 5, extra 6.
        assert_eq!(
            [0, 1, 2, 3, 4].map(button_code),
            [Some(0), Some(2), Some(1), Some(5), Some(6)]
        );
        assert_eq!(button_code(5), None);
        assert_eq!(button_code(-1), None);
    }

    #[test]
    fn an_upload_reads_the_rectangle_and_no_byte_past_it() {
        let Some(device) = MTLCreateSystemDefaultDevice() else {
            eprintln!("no Metal device: not tried");
            return;
        };
        // A frame 8 x 4 whose rows are 48 bytes apart, placed so that its last pixel is the last
        // readable byte: the page after it faults on any read.
        let (w, h, stride) = (8u32, 4u32, 48usize);
        let need = (h as usize - 1) * stride + w as usize * 4;
        let page = unsafe { libc::sysconf(libc::_SC_PAGESIZE) } as usize;
        let base = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                2 * page,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_ANON | libc::MAP_PRIVATE,
                -1,
                0,
            )
        };
        assert_ne!(base, libc::MAP_FAILED);
        assert_eq!(
            unsafe { libc::mprotect(base.add(page), page, libc::PROT_NONE) },
            0
        );
        let frame = unsafe { (base as *mut u8).add(page - need) };
        // That a read of the very next byte does fault, shown by a child that makes one. It takes the
        // signal itself: one that dies of it leaves a crash report in the person's log.
        extern "C" fn faulted(_: libc::c_int) {
            unsafe { libc::_exit(3) }
        }
        let child = unsafe { libc::fork() };
        assert!(child >= 0);
        if child == 0 {
            let faulted = faulted as extern "C" fn(libc::c_int) as libc::sighandler_t;
            unsafe {
                libc::signal(libc::SIGBUS, faulted);
                libc::signal(libc::SIGSEGV, faulted);
                let byte = std::ptr::read_volatile(frame.add(need));
                libc::_exit(byte as i32 & 1);
            }
        }
        let mut status = 0;
        assert_eq!(unsafe { libc::waitpid(child, &mut status, 0) }, child);
        assert!(
            libc::WIFEXITED(status) && libc::WEXITSTATUS(status) == 3,
            "the byte past the frame was readable"
        );
        let paint = |add: u8| {
            let bytes = unsafe { std::slice::from_raw_parts_mut(frame, need) };
            bytes.fill(0xee); // what lies between the rows
            for y in 0..h as usize {
                for x in 0..w as usize {
                    let px = [x as u8 + add, y as u8 + add, (x ^ y) as u8, 255];
                    bytes[y * stride + x * 4..][..4].copy_from_slice(&px);
                }
            }
        };
        let want = |x: usize, y: usize, add: u8| [x as u8 + add, y as u8 + add, (x ^ y) as u8, 255];
        let tex = texture(&device, w, h, false);
        let all = Rect { x: 0, y: 0, w, h };
        paint(0);
        assert!(unsafe { replace(&tex, frame, need, stride, all) });
        let got = read(&tex, w, h);
        for y in 0..h as usize {
            for x in 0..w as usize {
                assert_eq!(
                    got[(y * w as usize + x) * 4..][..4],
                    want(x, y, 0),
                    "({x}, {y})"
                );
            }
        }
        // A rectangle that ends on the frame's last pixel: only it changes.
        let part = Rect {
            x: 5,
            y: 2,
            w: 3,
            h: 2,
        };
        paint(100);
        assert!(unsafe { replace(&tex, frame, need, stride, part) });
        let got = read(&tex, w, h);
        for y in 0..h as usize {
            for x in 0..w as usize {
                let add = if x >= 5 && y >= 2 { 100 } else { 0 };
                assert_eq!(
                    got[(y * w as usize + x) * 4..][..4],
                    want(x, y, add),
                    "({x}, {y})"
                );
            }
        }
        // A byte short of the last pixel, or no pixels at all: refused, and nothing is read.
        assert!(!unsafe { replace(&tex, frame, need - 1, stride, all) });
        assert!(!unsafe { replace(&tex, frame, need - 1, stride, part) });
        assert!(!unsafe {
            replace(
                &tex,
                frame,
                need,
                stride,
                Rect {
                    x: 0,
                    y: 0,
                    w: 0,
                    h: 1,
                },
            )
        });
        assert!(unsafe {
            replace(
                &tex,
                frame,
                need - 1,
                stride,
                Rect {
                    x: 0,
                    y: 0,
                    w: 7,
                    h: 4,
                },
            )
        });
        unsafe { libc::munmap(base, 2 * page) };
    }

    #[test]
    fn the_picture_is_drawn_where_the_pointer_is_mapped() {
        let Ok(mut r) = Renderer::new() else {
            eprintln!("no Metal device: not tried");
            return;
        };
        // A scanout 4 x 2, every pixel its own colour (B, G, R, A).
        let (tw, th) = (4u32, 2u32);
        let colour = |x: u32, y: u32| {
            [
                10 + 60 * x as u8,
                20 + 100 * y as u8,
                200 - 40 * x as u8,
                255u8,
            ]
        };
        let mut src = Vec::new();
        for y in 0..th {
            for x in 0..tw {
                src.extend_from_slice(&colour(x, y));
            }
        }
        let tex = texture(&r.device, tw, th, false);
        let all = Rect {
            x: 0,
            y: 0,
            w: tw,
            h: th,
        };
        assert!(unsafe { replace(&tex, src.as_ptr(), src.len(), tw as usize * 4, all) });
        r.texture = Some(tex);
        r.tex_size = (tw, th);
        // Bars above and below, bars at the sides, no bars; a size a pixel past nine times the
        // picture, which is drawn at nine; then one that nothing divides, at a scale and a half.
        for (dw, dh, exact) in [
            (400u32, 300u32, true),
            (300, 400, true),
            (400, 200, true),
            (37, 91, true),
            (6, 91, false),
        ] {
            let target = texture(&r.device, dw, dh, true);
            let cmd = r.queue.commandBuffer().unwrap();
            r.draw(&cmd, &target, (dw, dh));
            cmd.commit();
            cmd.waitUntilCompleted();
            let got = read(&target, dw, dh);
            // The view at a pixel to a point, and each device pixel's middle as a pointer there.
            let (x0, y0, vw, vh, _) = place(tw, th, dw as f64, dh as f64, 1.0).unwrap();
            let rect = (x0, y0, vw, vh);
            let mut inside = 0;
            for py in 0..dh {
                for px in 0..dw {
                    let under = guest_pixel(px as f64 + 0.5, (dh - py) as f64 - 0.5, rect, tw, th);
                    let at = &got[(py as usize * dw as usize + px as usize) * 4..][..4];
                    match under {
                        Some((gx, gy)) if exact => {
                            inside += 1;
                            assert_eq!(at, colour(gx, gy), "{dw}x{dh} at ({px}, {py})");
                        }
                        // Filtered: some mixture of the picture's colours, none of which is black.
                        Some(_) => {
                            inside += 1;
                            assert_ne!(at[..3], [0, 0, 0], "{dw}x{dh} at ({px}, {py})");
                        }
                        None => assert_eq!(at, [0, 0, 0, 255], "{dw}x{dh} bar at ({px}, {py})"),
                    }
                }
            }
            assert_eq!(inside, (vw * vh) as u32, "{dw}x{dh}");
            if !exact {
                // The device pixel a guest pixel's middle falls in shows that pixel, near enough.
                for y in 0..th {
                    for x in 0..tw {
                        let px = (x0 + (x as f64 + 0.5) * vw / tw as f64) as u32;
                        let up = y0 + vh - (y as f64 + 0.5) * vh / th as f64;
                        let py = dh - 1 - up as u32;
                        assert_eq!(
                            guest_pixel(px as f64 + 0.5, (dh - py) as f64 - 0.5, rect, tw, th),
                            Some((x, y))
                        );
                        let at = &got[(py as usize * dw as usize + px as usize) * 4..][..4];
                        for (a, b) in at.iter().zip(colour(x, y)) {
                            assert!(
                                (*a as i32 - b as i32).abs() <= 40,
                                "{dw}x{dh} guest ({x}, {y}): {at:?}"
                            );
                        }
                    }
                }
            }
        }
    }

    // A tw x th scanout drawn into dw x dh device pixels and read back. Each of its pixels says
    // which it is (and is never black), or all of them are white.
    fn drawn(r: &mut Renderer, tw: u32, th: u32, dw: u32, dh: u32, white: bool) -> Vec<u8> {
        let mut src = Vec::with_capacity(tw as usize * th as usize * 4);
        for y in 0..th {
            for x in 0..tw {
                let own = [
                    x as u8,
                    y as u8,
                    0x80 | (x >> 8) as u8 | ((y >> 8) << 3) as u8,
                    255,
                ];
                src.extend_from_slice(if white { &[255; 4] } else { &own });
            }
        }
        let tex = texture(&r.device, tw, th, false);
        let all = Rect {
            x: 0,
            y: 0,
            w: tw,
            h: th,
        };
        assert!(unsafe { replace(&tex, src.as_ptr(), src.len(), tw as usize * 4, all) });
        r.texture = Some(tex);
        r.tex_size = (tw, th);
        let target = texture(&r.device, dw, dh, true);
        let cmd = r.queue.commandBuffer().unwrap();
        r.draw(&cmd, &target, (dw, dh));
        cmd.commit();
        cmd.waitUntilCompleted();
        read(&target, dw, dh)
    }

    // The scanout pixel a device pixel of `drawn` shows at a whole scale; None for a bar.
    fn shown(at: &[u8]) -> Option<(u32, u32)> {
        if at[..3] == [0, 0, 0] {
            return None;
        }
        let r = at[2] as u32;
        Some((
            at[0] as u32 | (r & 7) << 8,
            at[1] as u32 | (r >> 3 & 15) << 8,
        ))
    }

    #[test]
    fn at_a_whole_scale_every_device_pixel_shows_the_pixel_a_click_on_it_sends() {
        let Ok(mut r) = Renderer::new() else {
            eprintln!("no Metal device: not tried");
            return;
        };
        let mut views = 0;
        for (tw, th) in [(64u32, 48u32), (48, 64), (33, 17)] {
            for k in 1..=4u32 {
                // What is left over each way: nothing, one pixel, the most a fitted mode leaves,
                // and a whole guest pixel, which is the rule's bound.
                for (rw, rh) in [
                    (0, 0),
                    (1, 0),
                    (0, 1),
                    (1, 1),
                    (k - 1, k - 1),
                    (k, k),
                    (k, 0),
                    (1, k),
                ] {
                    let (dw, dh) = (tw * k + rw, th * k + rh);
                    let got = drawn(&mut r, tw, th, dw, dh, false);
                    for s in [1.0f64, 2.0] {
                        let (x, y, w, h, scale) =
                            place(tw, th, dw as f64 / s, dh as f64 / s, s).unwrap();
                        assert_eq!(scale * s, k as f64, "{tw}x{th} in {dw}x{dh}");
                        views += 1;
                        for py in 0..dh {
                            for px in 0..dw {
                                let at = &got[(py as usize * dw as usize + px as usize) * 4..][..4];
                                let click = ((px as f64 + 0.5) / s, ((dh - py) as f64 - 0.5) / s);
                                assert_eq!(
                                    shown(at),
                                    guest_pixel(click.0, click.1, (x, y, w, h), tw, th),
                                    "{tw}x{th} in {dw}x{dh} at {s}: device ({px}, {py})"
                                );
                            }
                        }
                    }
                }
            }
        }
        assert_eq!(views, 3 * 4 * 8 * 2);
    }

    #[test]
    fn a_filled_picture_covers_exactly_the_device_pixels_a_click_is_sent_from() {
        let Ok(mut r) = Renderer::new() else {
            eprintln!("no Metal device: not tried");
            return;
        };
        let mut views = 0;
        for (tw, th) in [(640u32, 480u32), (1024, 768), (1280, 800), (800, 1280)] {
            // Views in points with their pixels to a point. 1334 x 1000 is the one where 480 times
            // the scale is a hair over 1000; 1280 x 800 at one is the window as it opens.
            for (bw, bh, s) in [
                (1280.0f64, 800.0f64, 1.0f64),
                (1334.0, 1000.0, 1.0),
                (667.0, 500.0, 2.0),
                (1300.0, 850.0, 1.0),
                (1728.0, 1117.0, 1.0),
                (1000.5, 700.5, 2.0),
                (333.0, 777.0, 1.0),
            ] {
                let (dw, dh) = (pixels(bw, s), pixels(bh, s));
                let (x, y, w, h, scale) = place(tw, th, bw, bh, s).unwrap();
                if scale * s >= 1.0 && scale * s == (scale * s).floor() {
                    continue;
                }
                views += 1;
                let got = drawn(&mut r, tw, th, dw, dh, true);
                for py in 0..dh {
                    for px in 0..dw {
                        let at = &got[(py as usize * dw as usize + px as usize) * 4..][..4];
                        let click = ((px as f64 + 0.5) / s, ((dh - py) as f64 - 0.5) / s);
                        let sent = guest_pixel(click.0, click.1, (x, y, w, h), tw, th);
                        assert_eq!(
                            at[..3] == [255, 255, 255],
                            sent.is_some(),
                            "{tw}x{th} in {bw}x{bh} at {s}: device ({px}, {py}) is {at:?}, sent {sent:?}"
                        );
                        assert!(at[..3] == [255, 255, 255] || at[..3] == [0, 0, 0]);
                    }
                }
            }
        }
        assert!(views >= 24, "{views}");
    }

    #[test]
    fn the_pointer_is_a_guest_pixel_to_a_pixel_up_to_a_size() {
        assert_eq!(pointer_scale(64, 64, 0.5), 0.5);
        assert_eq!(pointer_scale(64, 64, 4.0), 4.0);
        // A 16 x 16 guest screen filling the window: fifty points to a pixel, and not for the pointer.
        assert_eq!(pointer_scale(64, 64, 50.0), 4.0);
        assert_eq!(pointer_scale(256, 16, 3.0), 1.0);
        assert_eq!(pointer_scale(16, 2, 1000.0), 16.0);
    }

    #[test]
    fn the_colours_are_read_in_the_order_the_frame_has_them() {
        let Ok(mut r) = Renderer::new() else {
            eprintln!("no Metal device: not tried");
            return;
        };
        let colours = [(200u8, 100u8, 40u8), (10, 250, 60)];
        let junk = 0x77; // the byte that is alpha or nothing
        for order in [Order::Bgrx, Order::Rgbx, Order::Xrgb, Order::Xbgr] {
            let mut src = Vec::new();
            for (red, green, blue) in colours {
                src.extend_from_slice(&match order {
                    Order::Bgrx => [blue, green, red, junk],
                    Order::Rgbx => [red, green, blue, junk],
                    Order::Xrgb => [junk, red, green, blue],
                    Order::Xbgr => [junk, blue, green, red],
                });
            }
            let tex = r.make_texture(2, 1, order).unwrap();
            let all = Rect {
                x: 0,
                y: 0,
                w: 2,
                h: 1,
            };
            assert!(unsafe { replace(&tex, src.as_ptr(), src.len(), 8, all) });
            r.texture = Some(tex);
            r.tex_size = (2, 1);
            let target = texture(&r.device, 2, 1, true);
            let cmd = r.queue.commandBuffer().unwrap();
            r.draw(&cmd, &target, (2, 1));
            cmd.commit();
            cmd.waitUntilCompleted();
            let got = read(&target, 2, 1);
            for (i, (red, green, blue)) in colours.into_iter().enumerate() {
                assert_eq!(
                    got[i * 4..][..4],
                    [blue, green, red, 255],
                    "{order:?}, pixel {i}"
                );
            }
        }
    }

    #[test]
    fn a_scanout_set_while_a_texture_is_made_leaves_the_glass_alone() {
        let Ok(mut r) = Renderer::new() else {
            eprintln!("no Metal device: not tried");
            return;
        };
        let (display, _sent) = Display::detached();
        let mut stats = Stats::default();
        let frame = |w: u32, h: u32, v: u8| vec![v; (w * h * 4) as usize];
        display.set_owned(4, 2, Order::Bgrx, frame(4, 2, 0x11));
        assert!(r.upload(&display, &mut stats));
        assert_eq!((r.tex_size, r.serial), ((4, 2), 1));
        // A larger scanout arrives, and while its texture is made the guest sets a third.
        display.set_owned(8, 4, Order::Bgrx, frame(8, 4, 0x22));
        let changed = r.upload_with(&display, &mut stats, |r, w, h, order| {
            assert_eq!((w, h), (8, 4));
            display.set_owned(2, 2, Order::Bgrx, frame(2, 2, 0x33));
            display.dirty.store(false, Ordering::Release);
            r.make_texture(w, h, order)
        });
        assert!(!changed);
        assert!(
            display.dirty.load(Ordering::Acquire),
            "the next frame must look again"
        );
        // What is on the glass is still the first, and so is the size the pointer is placed by.
        assert_eq!((r.tex_size, r.serial), ((4, 2), 1));
        assert_eq!(read(r.texture.as_ref().unwrap(), 4, 2), frame(4, 2, 0x11));
        // The next look shows the third.
        assert!(r.upload(&display, &mut stats));
        assert_eq!((r.tex_size, r.serial), ((2, 2), 3));
        assert_eq!(read(r.texture.as_ref().unwrap(), 2, 2), frame(2, 2, 0x33));
        // A texture that cannot be made takes the picture away, once.
        display.set_owned(8, 4, Order::Bgrx, frame(8, 4, 0x44));
        assert!(r.upload_with(&display, &mut stats, |_, _, _, _| None));
        assert!(r.texture.is_none());
        assert_eq!(r.tex_size, (0, 0));
        assert!(!r.upload_with(&display, &mut stats, |_, _, _, _| None));
        assert!(r.upload(&display, &mut stats));
        assert_eq!((r.tex_size, r.serial), ((8, 4), 4));
    }

    #[test]
    fn a_frame_on_a_surface_is_shown_where_it_is_and_given_back_when_it_is_done_with() {
        use crate::surfaces::tests::{all_are, surface, write};
        use crate::surfaces::Frame;
        let Ok(mut r) = Renderer::new() else {
            eprintln!("no Metal device: not tried");
            return;
        };
        let (display, _sent) = Display::detached();
        let mut stats = Stats::default();
        let (back, given_back) = std::sync::mpsc::channel();
        let given = || given_back.try_iter().collect::<Vec<u32>>();
        let frame = |id: u32, s: &Arc<_>| Frame::new(id, Arc::clone(s), back.clone());
        let picture = |v: u8| vec![v; 16 * 8 * 4];
        let one = Arc::new(surface(16, 8, 0x11));
        let two = Arc::new(surface(16, 8, 0x22));

        display.set_frame(frame(1, &one), 16, 8);
        assert!(r.upload(&display, &mut stats));
        assert_eq!((r.tex_size, r.way), ((16, 8), Way::Surface));
        let shown = r.texture.clone().unwrap();
        assert_eq!(read(&shown, 16, 8), picture(0x11));
        assert_eq!(stats.upload_px, 0);
        // The same frame looked at again is no news.
        assert!(!r.upload(&display, &mut stats));

        // The chip still reads the first when the second takes its place on the glass: the first
        // goes back when the chip is done, and not before.
        let cmd = r.queue.commandBuffer().unwrap();
        super::hold_until_done(&cmd, r.frame.clone().unwrap());
        display.set_frame(frame(2, &two), 16, 8);
        assert!(given().is_empty());
        assert!(r.upload(&display, &mut stats));
        assert_eq!(read(r.texture.as_ref().unwrap(), 16, 8), picture(0x22));
        assert!(given().is_empty());
        cmd.commit();
        cmd.waitUntilCompleted();
        let long = std::time::Duration::from_secs(20);
        assert_eq!(given_back.recv_timeout(long), Ok(1));

        // What is drawn into a surface that comes again is what its texture has, with no other made.
        write(&one, 0x33);
        display.set_frame(frame(1, &one), 16, 8);
        assert!(r.upload(&display, &mut stats));
        assert!(std::ptr::eq(&*shown, &**r.texture.as_ref().unwrap()));
        assert_eq!(read(&shown, 16, 8), picture(0x33));
        assert_eq!(given(), [2]);

        // A plain scanout of the same size is copied, and not into the surface.
        display.set_owned(16, 8, Order::Bgrx, picture(0x44));
        assert!(r.upload(&display, &mut stats));
        assert_eq!(r.way, Way::Messages);
        assert_eq!(read(r.texture.as_ref().unwrap(), 16, 8), picture(0x44));
        assert_eq!(given(), [1]);
        assert!(all_are(&one, 0x33));

        // A size later the textures of surfaces that are gone are gone too.
        drop((one, two));
        let three = Arc::new(surface(32, 8, 0x55));
        display.set_frame(frame(3, &three), 32, 8);
        assert!(r.upload(&display, &mut stats));
        assert_eq!((r.tex_size, r.surfaces.len()), ((32, 8), 1));
        // And a screen that is off lets go of the last.
        display.shared.lock().unwrap().scanout = None;
        assert!(r.upload(&display, &mut stats));
        assert!(r.texture.is_none());
        assert_eq!(given(), [3]);
    }

    #[test]
    fn a_scanout_of_another_machine_is_not_taken_for_the_last_ones_by_its_number() {
        let Ok(mut r) = Renderer::new() else {
            eprintln!("no Metal device: not tried");
            return;
        };
        let mut stats = Stats::default();
        let frame = |w: u32, h: u32, v: u8| vec![v; (w * h * 4) as usize];
        for (w, h, v) in [(4, 2, 0x11), (8, 4, 0x22), (8, 4, 0x33)] {
            let (display, _sent) = Display::detached();
            display.set_owned(w, h, Order::Bgrx, frame(w, h, v));
            assert!(r.upload(&display, &mut stats));
            assert_eq!((r.tex_size, r.serial), ((w, h), 1));
            assert_eq!(read(r.texture.as_ref().unwrap(), w, h), frame(w, h, v));
        }
    }

    // What the scripts stand on when they make an event on one side of a change of hands: an
    // event Core Graphics only makes says 0, and one stamped with the clock's reading in
    // nanoseconds reads back as that many seconds. That a real event is stamped on that clock is
    // not shown here: no test can be handed one.
    #[test]
    fn an_event_a_script_stamps_reads_back_on_the_clock_a_change_of_hands_is_read_from() {
        use objc2_app_kit::NSEvent;
        use objc2_core_foundation::CGPoint;
        use objc2_core_graphics::{CGEvent, CGEventType, CGMouseButton};
        let made = || {
            CGEvent::new_mouse_event(
                None,
                CGEventType::MouseMoved,
                CGPoint::new(0.0, 0.0),
                CGMouseButton::Left,
            )
            .unwrap()
        };
        assert_eq!(NSEvent::eventWithCGEvent(&made()).unwrap().timestamp(), 0.0);
        let cg = made();
        let before = uptime();
        stamp(&cg);
        let after = uptime();
        let stamped = NSEvent::eventWithCGEvent(&cg).unwrap().timestamp();
        assert!(
            before - 1e-6 <= stamped && stamped <= after,
            "stamped between {before} and {after}, reads {stamped}"
        );
    }

    // An event made before a change of hands is told whether or not the events' clock is the
    // one the change was read on. An event here is made at a time on the clock `uptime` reads
    // and taken `wait` later; `apart` is how far ahead of that clock the events' own is.
    #[test]
    fn an_old_event_is_told_whatever_clock_events_are_stamped_on() {
        const TURNED: f64 = 1000.0;
        const PROMPT: f64 = 0.0002;
        // The first event is one taken promptly, long before the change; then the one asked about.
        fn near(a: f64, b: f64) -> bool {
            (a - b).abs() < 1e-9
        }
        fn told(apart: f64, made: f64, wait: f64) -> bool {
            let mut lag = Lag::NONE;
            assert!(!stale_at(&mut lag, 900.0 + apart, 900.0 + PROMPT, TURNED));
            assert!(
                near(lag.least(), PROMPT - apart),
                "apart {apart}: measured {lag:?}"
            );
            stale_at(&mut lag, made + apart, (made + wait).max(TURNED), TURNED)
        }
        for apart in [0.0, -0.5, 0.5, -3.0, 3.0, -86400.0, 86400.0] {
            assert!(
                told(apart, TURNED - 0.010, 0.020),
                "apart {apart}: an old event was not told"
            );
            assert!(
                told(apart, TURNED - 4.9, 5.0),
                "apart {apart}: an event that waited long"
            );
            assert!(
                !told(apart, TURNED + 0.5, 0.001),
                "apart {apart}: a live event was taken for an old one"
            );
            assert!(
                !told(apart, TURNED + 0.001, 0.001),
                "apart {apart}: the first event after the change"
            );
            assert!(
                !told(apart, TURNED - STALE_WITHIN - 0.010, 6.0),
                "apart {apart}: nothing waits that long"
            );
        }
        // On one clock the two times are compared as they are: an event made a tenth of a
        // millisecond before the change is old. On two, one made within the promptest wait of
        // the change is not told, which is the cost of not knowing that wait from the distance.
        assert!(told(0.0, TURNED - 0.0001, 0.001));
        assert!(!told(3.0, TURNED - 0.0001, 0.001));
        assert!(told(3.0, TURNED - 0.0003, 0.001));
        // A wait is not a distance. The promptest event so far waited 10 ms less than the most
        // a wait is taken to be: one clock.
        let mut lag = Lag::NONE;
        assert!(!stale_at(&mut lag, 900.0, 900.0 + LAG_MOST - 0.010, TURNED));
        assert!(stale_at(&mut lag, TURNED - 0.010, TURNED + 0.050, TURNED));
        // It waited 10 ms more than that: taken for a distance, so an event made 10 ms before
        // the change is not told, until an event is taken more promptly.
        let mut lag = Lag::NONE;
        assert!(!stale_at(&mut lag, 900.0, 900.0 + LAG_MOST + 0.010, TURNED));
        assert!(!stale_at(&mut lag, TURNED - 0.010, TURNED + 0.5, TURNED));
        assert!(!stale_at(
            &mut lag,
            TURNED + 0.5,
            TURNED + 0.5 + PROMPT,
            TURNED
        ));
        assert!(near(lag.least(), PROMPT), "measured {lag:?}");
        assert!(stale_at(&mut lag, TURNED - 0.010, TURNED + 0.6, TURNED));
        // The least is kept: a slow event after a prompt one changes nothing.
        let least = lag.least();
        assert!(!stale_at(&mut lag, TURNED + 1.0, TURNED + 3.0, TURNED));
        assert_eq!(lag.least(), least);
        // An event that was only made says 0. It is no old event, and it is not measured: it
        // would be the whole of the clock behind.
        let mut lag = Lag::NONE;
        assert!(!stale_at(&mut lag, 0.0, 3.0, 4.0));
        assert!(!stale_at(&mut lag, 0.0, TURNED + 1.0, TURNED));
        assert_eq!(lag, Lag::NONE);
        assert_eq!(lag_said(f64::INFINITY), "");
        assert_eq!(
            lag_said(0.00025),
            ", an event taken 0.250 ms after it was made at the least"
        );
    }

    // The least is of late. An event stamped ahead of its clock is the least for the span it
    // came in and the one after, and no longer; a time with no events ends no span.
    #[test]
    fn the_least_lag_is_of_late_and_outlasts_a_time_with_no_events() {
        const PROMPT: f64 = 0.0002;
        const AHEAD: f64 = 2.0;
        fn near(a: f64, b: f64) -> bool {
            (a - b).abs() < 1e-9
        }
        // An event made at `made` on the clock `uptime` reads and taken PROMPT later.
        fn prompt(lag: &mut Lag, made: f64, turned: f64) -> bool {
            stale_at(lag, made, made + PROMPT, turned)
        }
        let mut lag = Lag::NONE;
        assert!(!prompt(&mut lag, 100.0, 0.0));
        // One event says a time two seconds ahead of the clock it is taken on.
        assert!(!stale_at(&mut lag, 101.0 + AHEAD, 101.0, 0.0));
        assert!(near(lag.least(), -AHEAD), "measured {lag:?}");
        // What it costs while it is the least: after a change of hands, live events are taken
        // for old ones for as long as it was ahead.
        assert!(prompt(&mut lag, 102.5, 102.0));
        assert!(!prompt(&mut lag, 102.0 + AHEAD + 0.1, 102.0));
        // The span after its own still holds it.
        let next = 100.0 + PROMPT + LAG_SPAN;
        assert!(!prompt(&mut lag, next, 0.0));
        assert!(near(lag.least(), -AHEAD), "measured {lag:?}");
        assert!(prompt(&mut lag, next + 1.5, next + 1.0));
        // The one after that does not: a live event is live again, and an old one is old.
        let third = next + PROMPT + LAG_SPAN;
        assert!(!prompt(&mut lag, third, 0.0));
        assert!(near(lag.least(), PROMPT), "measured {lag:?}");
        assert!(!prompt(&mut lag, third + 1.5, third + 1.0));
        assert!(stale_at(&mut lag, third + 1.99, third + 2.1, third + 2.0));
        // --stats says the least there has been, which is how such an event would be heard of.
        assert!(near(lag.ever, -AHEAD), "measured {lag:?}");

        // A time with no events ends no span. The first event after an hour is an old one that
        // waited 80 ms, more than a wait is taken to be, and it is told by the least before it.
        const TURNED: f64 = 5000.0;
        let mut lag = Lag::NONE;
        assert!(!prompt(&mut lag, 100.0, 0.0));
        assert!(stale_at(&mut lag, TURNED - 0.010, TURNED + 0.070, TURNED));
        assert!(near(lag.least(), PROMPT), "measured {lag:?}");
        // With nothing before it the same event is its own measure: taken for a distance, and
        // not told.
        let mut lag = Lag::NONE;
        assert!(!stale_at(&mut lag, TURNED - 0.010, TURNED + 0.070, TURNED));
        // And a least is forgotten when the span after its own has had nothing as prompt in it:
        // the cost of keeping it of late.
        let mut lag = Lag::NONE;
        assert!(!prompt(&mut lag, 100.0, 0.0));
        assert!(stale_at(&mut lag, TURNED - 0.010, TURNED + 0.070, TURNED));
        let again = TURNED + 2.0 * LAG_SPAN;
        assert!(!stale_at(&mut lag, again - 0.010, again + 0.070, again));
        assert!(near(lag.least(), 0.080), "measured {lag:?}");
    }

    #[test]
    fn a_captured_pointers_motion_is_whole_guest_pixels_and_none_of_it_is_lost() {
        // Two points to a guest pixel: a point at a time is a pixel every other move.
        let mut carry = 0.0;
        let sent: Vec<i32> = (0..5).map(|_| guest_motion(&mut carry, 1.0, 2.0)).collect();
        assert_eq!(sent, [0, 1, 0, 1, 0]);
        // Back the other way, the half that was kept is used up first.
        let back: Vec<i32> = (0..3)
            .map(|_| guest_motion(&mut carry, -1.0, 2.0))
            .collect();
        assert_eq!(back, [0, 0, -1]);
        assert_eq!(carry, 0.0);
        // A picture shown at half its size: a point is two of its pixels.
        assert_eq!(guest_motion(&mut carry, 3.0, 0.5), 6);
        // Many small moves come to what one large move would.
        let mut carry = 0.0;
        let sum: i32 = (0..1000).map(|_| guest_motion(&mut carry, 0.3, 1.7)).sum();
        assert_eq!(sum, 176);
        assert!((sum as f64 + carry - 300.0 / 1.7).abs() < 1e-6);
        // No picture to scale by, and a move that is no number: nothing sent, nothing kept.
        let mut carry = 0.25;
        assert_eq!(guest_motion(&mut carry, 5.0, 0.0), 0);
        assert_eq!(guest_motion(&mut carry, f64::NAN, 1.0), 0);
        assert_eq!(guest_motion(&mut carry, f64::INFINITY, 1.0), 0);
        assert_eq!(guest_motion(&mut carry, 5.0, f64::NAN), 0);
        assert_eq!(carry, 0.25);
        // More than a number holds is the most it holds, and is not carried over.
        assert_eq!(guest_motion(&mut carry, -1e300, 1.0), i32::MIN);
        assert_eq!(carry, 0.0);
    }

    // The pointer a test defines: red, green, blue; white, a clear pixel, and a colour at half
    // strength with its alpha multiplied in. Its hot spot is the clear pixel. B, G, R, A.
    fn pointer() -> Arc<Pointer> {
        let bgra = vec![
            0, 0, 255, 255, 0, 255, 0, 255, 255, 0, 0, 255, // red, green, blue
            255, 255, 255, 255, 30, 20, 10, 0, 20, 50, 100, 128, // white, clear, half
        ];
        Arc::new(Pointer::new(3, 2, 1, 1, bgra).unwrap())
    }

    // The picture's own pixel at (x, y), as `drawn` makes it.
    fn own(x: u32, y: u32) -> [u8; 4] {
        [x as u8, y as u8, 0x80, 255]
    }

    // The half-strength pixel laid over `under`: its colour as it is, and what its alpha leaves of
    // the one below. A blend is allowed to round either way.
    fn half_over(got: &[u8], under: [u8; 4]) {
        for (c, (&g, &u)) in [20u8, 50, 100].iter().zip(got.iter().zip(&under)) {
            let want = *c as f64 + u as f64 * (1.0 - 128.0 / 255.0);
            assert!((g as f64 - want).abs() <= 1.0, "{got:?} over {under:?}");
        }
    }

    #[test]
    fn the_guests_pointer_is_drawn_with_its_hot_spot_on_its_place() {
        let mut r = Renderer::new().unwrap();
        let image = pointer();
        // Nothing is drawn of a pointer until it is asked for, and asking twice is no news.
        assert!(!r.set_pointer(None));
        assert!(r.set_pointer(Some((&image, (5, 4)))));
        assert!(!r.set_pointer(Some((&image, (5, 4)))));
        let px = drawn(&mut r, 16, 8, 16, 8, false);
        let at = |x: u32, y: u32| &px[(y * 16 + x) as usize * 4..][..4];
        assert_eq!(at(4, 3), [0, 0, 255, 255]);
        assert_eq!(at(5, 3), [0, 255, 0, 255]);
        assert_eq!(at(6, 3), [255, 0, 0, 255]);
        assert_eq!(at(4, 4), [255, 255, 255, 255]);
        // The clear pixel, which is the hot spot, shows the picture; so does everything around.
        assert_eq!(at(5, 4), own(5, 4));
        half_over(at(6, 4), own(6, 4));
        for (x, y) in [(3, 3), (7, 3), (3, 4), (7, 4), (4, 2), (5, 5), (6, 5)] {
            assert_eq!(at(x, y), own(x, y), "{x},{y}");
        }
        // Moved: news, and drawn there. At two device pixels to a guest pixel an image pixel
        // covers two by two.
        assert!(r.set_pointer(Some((&image, (9, 2)))));
        let px = drawn(&mut r, 16, 8, 32, 16, false);
        let at = |x: u32, y: u32| &px[(y * 32 + x) as usize * 4..][..4];
        for (x, y) in [(16, 2), (17, 2), (16, 3), (17, 3)] {
            assert_eq!(at(x, y), [0, 0, 255, 255], "{x},{y}");
        }
        assert_eq!(at(18, 2), [0, 255, 0, 255]);
        assert_eq!(at(15, 2), own(7, 1));
        assert_eq!(at(18, 4), own(9, 2));
        assert_eq!(at(16, 6), own(8, 3));
        // In the picture's corner the part of the image that is off the picture is not drawn,
        // and does not come back in on the other side.
        assert!(r.set_pointer(Some((&image, (0, 0)))));
        let px = drawn(&mut r, 16, 8, 16, 8, false);
        let at = |x: u32, y: u32| &px[(y * 16 + x) as usize * 4..][..4];
        assert_eq!(at(0, 0), own(0, 0));
        half_over(at(1, 0), own(1, 0));
        for (x, y) in [(2, 0), (0, 1), (1, 1), (15, 0), (15, 7), (0, 7), (14, 0)] {
            assert_eq!(at(x, y), own(x, y), "{x},{y}");
        }
        // A view taller than the picture has bars, and they are not the guest's to draw on: the
        // image's top row would be in the bar above.
        let px = drawn(&mut r, 16, 8, 16, 12, false);
        let at = |x: u32, y: u32| &px[(y * 16 + x) as usize * 4..][..4];
        for x in 0..16 {
            assert_eq!(at(x, 1)[..3], [0, 0, 0], "{x}");
        }
        assert_eq!(at(0, 2), own(0, 0));
        half_over(at(1, 2), own(1, 0));
        // Given back: news, and the picture is as the guest drew it.
        assert!(r.set_pointer(None));
        let px = drawn(&mut r, 16, 8, 16, 8, false);
        for y in 0..8 {
            for x in 0..16 {
                assert_eq!(px[(y * 16 + x) as usize * 4..][..4], own(x, y), "{x},{y}");
            }
        }
    }

    #[test]
    fn one_message_has_all_that_a_start_has_to_tell() {
        assert_eq!(began(None, None), None);
        for (anew, not_updated) in [
            (Some("the first why"), None),
            (None, Some("the second why")),
            (Some("the first why"), Some("the second why")),
        ] {
            let (what, why) = began(anew, not_updated).unwrap();
            let first = match anew {
                Some(_) => "Thylacine started from the beginning",
                None => "Thylacine could not update your system",
            };
            assert_eq!(what, first);
            for (said, words) in [
                (anew, "not saved is lost"),
                (not_updated, "the version it had"),
            ] {
                assert_eq!(why.contains(words), said.is_some(), "{why}");
                assert!(why.contains(said.unwrap_or_default()), "{why}");
            }
        }
    }

    #[test]
    fn a_wheel_scrolls_a_notch_an_event() {
        let mut acc = 0.0;
        assert_eq!(notches(&mut acc, 1.0, false), 1);
        assert_eq!(notches(&mut acc, 0.1, false), 1);
        assert_eq!(notches(&mut acc, -3.0, false), -1);
        assert_eq!(notches(&mut acc, 0.0, false), 0);
        assert_eq!(acc, 0.0);
    }

    #[test]
    fn a_trackpad_scrolls_a_notch_every_ten_points() {
        let mut acc = 0.0;
        assert_eq!(notches(&mut acc, 4.0, true), 0);
        assert_eq!(notches(&mut acc, 4.0, true), 0);
        assert_eq!(notches(&mut acc, 4.0, true), 1);
        assert_eq!(acc, 2.0);
        assert_eq!(notches(&mut acc, 25.0, true), 2);
        assert_eq!(acc, 7.0);
        // Turning round drops what was owed the other way.
        assert_eq!(notches(&mut acc, -4.0, true), 0);
        assert_eq!(acc, -4.0);
        assert_eq!(notches(&mut acc, -6.0, true), -1);
        assert_eq!(acc, 0.0);
        // A fling is bounded, and is not replayed afterwards.
        assert_eq!(notches(&mut acc, 1000.0, true), 8);
        assert_eq!(acc, 0.0);
        assert_eq!(notches(&mut acc, -1000.0, true), -8);
        assert_eq!(acc, 0.0);
    }
}
