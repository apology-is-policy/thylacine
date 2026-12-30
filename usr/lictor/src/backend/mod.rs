//! Hardware backends. Normal compositor code will use the broker, not these.
macro_rules! say {
    ($($a:tt)*) => {{
        let mut s = alloc::format!($($a)*);
        s.push('\n');
        crate::backend::diagnostic(&s);
    }};
}
pub mod gpu;
pub mod input;
pub mod intake;
pub mod screen;
pub mod import;
pub mod device;
pub mod server;

/// Ordinary console writes park during SAK. The hardware owner must never
/// block behind its own trusted episode merely to print a GPU diagnostic.
/// No key material is logged. The exclusive phase holds console writes, and so
/// does a serial episode, which freezes every writer but its own.
/// Only the serve thread prints (the input thread never does), and it alone can
/// acknowledge quiescence, so diagnostics in quiescing/restoring cannot race its own
/// next acknowledgement.
pub fn diagnostic(text: &str) {
    let mut status = crate::endpoint::Message::default();
    if crate::endpoint::call(crate::endpoint::STATUS, &mut status).is_ok() && status.phase == 2 { return; }
    let _ = libthyla_rs::t_putstr(text);
}
pub use crate::follow::bootargs;
pub mod seat;
