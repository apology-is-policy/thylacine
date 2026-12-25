//! The one window of a program that gives its pixels back while it is hidden (TAPESTRY-STORAGE), and
//! asks for them again when there was no memory for them (SHARED-MEMORY-ACCOUNTING section 19). It
//! takes the compositor's offers itself; the program paints when it is told to.

use crate::relief::Answer;
use crate::{Event, TapError, TEV_CONFIGURE};
#[cfg(feature = "guest")]
use crate::{offers, relief::own_room, relief::Relief, EventRing, Surface, SETUP_SQPOLL, TEV_STORAGE};
#[cfg(feature = "guest")]
use libthyla_rs::{t_poll, time::monotonic_ns, TPollFd, T_POLLIN};

/// What a program with one window does next.
#[derive(Debug)]
pub enum Turn {
    /// Paint the whole window, at the size it has now, and present it.
    Paint,
    /// It has no pixels and the user is to be told why. Being shown anew is what makes the
    /// compositor offer them again.
    Dark(TapError),
    /// Any other event of the window.
    Event(Event),
}

/// What follows from the offer `e`, whether the program goes on, and with what. `drawable` is how the
/// window stands after it.
fn follows(e: &Event, took: Result<(), TapError>, answer: Answer, drawable: bool) -> Result<Option<Turn>, TapError> {
    match (took, answer) {
        (Err(TapError::Gone), _) => Err(TapError::Gone),
        (_, Answer::Stale) => Ok(None),
        (Err(why), Answer::Over) if e.kind == TEV_CONFIGURE => Err(why),
        (Err(why), Answer::Over) => Ok(Some(Turn::Dark(why))),
        // A size that was refused leaves the old pixels, which want the paint all the same.
        _ => Ok(drawable.then_some(Turn::Paint)),
    }
}

#[cfg(feature = "guest")]
pub struct Window {
    surf: Surface,
    waits: Relief<Event>,
}

#[cfg(feature = "guest")]
impl Window {
    fn on(ring: &EventRing) -> Result<Surface, TapError> {
        let Some((w, h)) = ring.display_dims() else {
            return Err(ring.verdict(TapError::Protocol));
        };
        // A program of a session is on the session's account: with the last of its room taken here,
        // the kernel would end the session at the next page it touches.
        ring.keep_free(own_room(w, h));
        Surface::open_storage_on(ring, w, h)
    }

    fn new(surf: Surface) -> Window {
        Window { surf, waits: Relief::new() }
    }

    /// `Surface::fullscreen`.
    pub fn fullscreen() -> Result<Window, TapError> {
        Self::on(&EventRing::connect_sqpoll()?).map(Self::new)
    }

    /// `Surface::fullscreen_within`.
    pub fn fullscreen_within(within_ms: u64) -> Result<Window, TapError> {
        Surface::made_within(within_ms, SETUP_SQPOLL, Self::on).map(Self::new)
    }

    /// The window's surface. Its pixels are there from the opening until the first `turn`, and after
    /// each `Turn::Paint` until the next.
    pub fn surface(&mut self) -> &mut Surface {
        &mut self.surf
    }

    /// Waits for what to do next.
    pub fn turn(&mut self) -> Result<Turn, TapError> {
        loop {
            let now = monotonic_ns();
            while self.waits.due(now) {
                let Some((_, e)) = self.waits.look(self.surf.ring.figures(), now) else { break };
                let (took, answer) = self.take(&e);
                self.waits.asked(0, answer, now);
                if let Some(turn) = follows(&e, took, answer, self.surf.is_drawable())? {
                    return Ok(turn);
                }
            }
            if self.waits.tell(now).is_some() {
                return Ok(Turn::Dark(TapError::NoRoom));
            }
            let Some(e) = self.surf.poll_event()? else {
                self.rest()?;
                continue;
            };
            if !matches!(e.kind, TEV_STORAGE | TEV_CONFIGURE) {
                return Ok(Turn::Event(e));
            }
            let (took, answer) = self.take(&e);
            self.waits.came(0, e, answer, now);
            if let Some(turn) = follows(&e, took, answer, self.surf.is_drawable())? {
                return Ok(turn);
            }
        }
    }

    fn take(&mut self, e: &Event) -> (Result<(), TapError>, Answer) {
        let s = &mut self.surf;
        let took = if e.kind == TEV_STORAGE { s.handle_storage(e) } else { s.handle_configure(e) }.map(drop);
        let answer = offers::answer(e, &took, s.is_drawable(), (s.w, s.h), |w, h| s.needs(w, h));
        (took, answer)
    }

    /// Until an event comes, or the account is to be looked at.
    fn rest(&self) -> Result<(), TapError> {
        let ms = match self.waits.deadline() {
            Some(at) => at.saturating_sub(monotonic_ns()).div_ceil(1_000_000).min(i32::MAX as u64) as i32,
            None => -1,
        };
        let mut p = TPollFd { fd: self.surf.ring.poll_fd(), events: T_POLLIN, revents: 0 };
        // SAFETY: one record of this frame's own.
        if unsafe { t_poll(&mut p, 1, ms) } < 0 {
            return Err(self.surf.ring.verdict(TapError::Protocol));
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::format;
    use crate::TEV_STORAGE;

    #[test]
    fn what_follows_from_each_answer() {
        let e = |kind| Event { kind, code: 1, value: 640 << 16 | 400, rune: 0, mods: 0, flags: 0, tick: 0 };
        let (size, pixels) = (e(TEV_CONFIGURE), e(TEV_STORAGE));
        // What the program sees: 'p' to paint, 'd' to say why it is dark, '-' nothing, 'e' its end.
        let seen = |e, took: Result<(), TapError>, answer, drawable| {
            let was = format!("{took:?}");
            match follows(e, took, answer, drawable) {
                Ok(Some(Turn::Paint)) => 'p',
                Ok(Some(Turn::Dark(why))) if was == format!("Err({why:?})") => 'd',
                Ok(None) => '-',
                Err(why) if was == format!("Err({why:?})") => 'e',
                other => panic!("{other:?} of {was}"),
            }
        };
        for (e, took, answer, drawable, want) in [
            (&size, Ok(()), Answer::Done, true, 'p'),
            (&size, Ok(()), Answer::Noted(9), false, '-'), // hidden: only its size changed
            (&size, Err(TapError::Busy), Answer::Stale, true, '-'),
            (&size, Err(TapError::NoRoom), Answer::Refused(9), true, 'p'), // the old size stands
            (&size, Err(TapError::Map), Answer::Refused(9), false, '-'),
            (&size, Err(TapError::Protocol), Answer::Over, true, 'e'),
            (&size, Err(TapError::Gone), Answer::Over, true, 'e'),
            (&pixels, Ok(()), Answer::Done, true, 'p'),
            (&pixels, Ok(()), Answer::Done, false, '-'), // given back
            (&pixels, Err(TapError::Busy), Answer::Stale, false, '-'),
            (&pixels, Err(TapError::NoRoom), Answer::Refused(9), false, '-'),
            (&pixels, Err(TapError::Map), Answer::Over, false, 'd'),
            (&pixels, Err(TapError::Gone), Answer::Over, false, 'e'),
        ] {
            let what = format!("{} {took:?} {drawable}", e.kind);
            assert_eq!(seen(e, took, answer, drawable), want, "{what}");
        }
    }
}
