//! Memory of the program that no allocation asks for, had before it is needed: a touch that a limit
//! refuses ends the program (ARCH 6.5 "Commit"). A program that has to live at its limit calls these
//! while there is room, and lays a ballast for its heap ([`crate::alloc::lay_ballast`]).

use core::hint::black_box;
use core::ptr::addr_of;

use crate::account::{AccountQuery3, ACCOUNT_SELF, CLASS_ALLOC};
use crate::{stack_base, stack_size, t_account_query3_of, t_burrow_commit, t_torpor_wait};

const PAGE: usize = 4096;
const EFAULT: i64 = -14;

extern "C" {
    // usr/scripts/aarch64-userspace.ld: from the first byte of .text to the end of .rodata, and from
    // the page that .data begins to the end of .bss.
    static __thyla_image_start: u8;
    static __thyla_image_end: u8;
    static __thyla_data_start: u8;
    static __thyla_data_end: u8;
}

/// The pages that hold `below` bytes under `sp` and `sp` itself, not deeper than the stack reaches:
/// first address and length. None when `sp` is on another stack than the one at `base`.
fn stack_range(base: usize, size: usize, sp: usize, below: usize) -> Option<(usize, usize)> {
    if base == 0 || sp < base || sp - base >= size {
        return None;
    }
    let from = sp.saturating_sub(below).max(base) & !(PAGE - 1);
    Some((from, (sp & !(PAGE - 1)) + PAGE - from))
}

/// Commit the next `below` bytes of the initial thread's stack, for that thread to call. True: calls
/// may go so much deeper, now and later, and no page of it is refused. False when there is no room for them,
/// and on the stack of a peer thread, whose creator owns it.
#[inline(never)]
pub fn commit_stack(below: usize) -> bool {
    let here = 0u8;
    let sp = black_box(addr_of!(here)) as usize;
    match stack_range(stack_base(), stack_size(), sp, below) {
        Some((from, len)) => unsafe { t_burrow_commit(from as u64, len as u64) == 0 },
        None => false,
    }
}

/// The whole pages from `start`, which begins one, over `end`.
fn pages_over(start: usize, end: usize) -> usize {
    (end - start).div_ceil(PAGE) * PAGE
}

/// The program's variables, .data and .bss, in whole pages.
pub fn data_len() -> usize {
    pages_over(addr_of!(__thyla_data_start) as usize, addr_of!(__thyla_data_end) as usize)
}

/// Commit them: the kernel gives a page of them at its first touch, as it does a stack's. False when
/// there is no room for them.
pub fn commit_data() -> bool {
    let len = data_len();
    len == 0 || unsafe { t_burrow_commit(addr_of!(__thyla_data_start) as u64, len as u64) == 0 }
}

fn image() -> (usize, usize) {
    (addr_of!(__thyla_image_start) as usize, addr_of!(__thyla_image_end) as usize)
}

/// Bytes of the program's code and constants.
pub fn image_len() -> usize {
    let (start, end) = image();
    end - start
}

/// Have each page of the program's code and constants read. They are a file's, which nobody can commit. The
/// system's cache holds them for all who run the file, and this program's account pays for the page tables
/// that they need here (for the pages too when the file is one the cache does not keep). A page that a running
/// program maps stays: true, and no call into code that has not run yet needs memory. False as soon as one
/// is refused. The kernel does the reading (a wait that is over at once), so a refusal is an answer: this
/// program's own touch would end it.
pub fn read_image() -> bool {
    let (start, end) = image();
    (start..end).step_by(PAGE).all(|page| unsafe { t_torpor_wait(page as *const u32, 0, 0) } != EFAULT)
}

/// The bytes that this program's account can still be given.
pub fn room() -> u64 {
    let mut q = AccountQuery3::default();
    if t_account_query3_of(ACCOUNT_SELF, 0, &mut q) == 0 { q.room[CLASS_ALLOC as usize] } else { 0 }
}

/// All of the above, for the initial thread to call: `stack` bytes more of its stack, the variables and
/// the program's own pages. `beside` bytes more are for others to find free: without room for them too
/// nothing is asked for. False then, when a part is refused, and when the program's pages took what is
/// `beside`'s.
pub fn have_own(stack: usize, beside: u64) -> bool {
    room() >= (stack + data_len()) as u64 + beside
        && commit_stack(stack)
        && commit_data()
        && read_image()
        && room() >= beside
}

#[cfg(test)]
mod tests {
    use super::*;

    const BASE: usize = 0x7f80_0000;
    const SIZE: usize = 8 << 20;

    #[test]
    fn a_stack_is_committed_down_from_where_it_is_and_not_past_its_end() {
        let sp = BASE + (3 << 20) + 0x123;
        let (from, len) = stack_range(BASE, SIZE, sp, 1 << 20).unwrap();
        assert_eq!(from, BASE + (2 << 20), "the page that holds the last of the bytes asked for");
        assert_eq!(from + len, BASE + (3 << 20) + PAGE, "with the page that sp is in");
        assert_eq!(stack_range(BASE, SIZE, BASE + 0x1800, 1 << 20), Some((BASE, 0x2000)), "what is left of it");
        assert_eq!(stack_range(BASE, SIZE, sp, 0), Some((BASE + (3 << 20), PAGE)));
        assert_eq!(stack_range(BASE, SIZE, sp, usize::MAX), Some((BASE, (3 << 20) + PAGE)));
    }

    #[test]
    fn variables_are_whole_pages() {
        assert_eq!(pages_over(BASE, BASE), 0, "a program without any");
        assert_eq!((pages_over(BASE, BASE + 1), pages_over(BASE, BASE + PAGE)), (PAGE, PAGE));
        assert_eq!(pages_over(BASE, BASE + PAGE + 1), 2 * PAGE);
    }

    #[test]
    fn another_stack_is_left_alone() {
        assert_eq!(stack_range(0, 0, BASE + 64, 4096), None, "no exec said where the stack is");
        assert_eq!(stack_range(BASE, SIZE, BASE - 1, 4096), None, "a stack that lies below");
        assert_eq!(stack_range(BASE, SIZE, BASE + SIZE, 4096), None, "a peer thread's, above");
        let last = BASE + SIZE - 1;
        assert_eq!(stack_range(BASE, SIZE, last, 0), Some((BASE + SIZE - PAGE, PAGE)));
    }
}
