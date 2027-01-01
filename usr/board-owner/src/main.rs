// /bin/board-owner -- the board's owner (docs/BOARD-STORAGE-DESIGN.md section 11).
//
// Warden-bound ("brcm,bcm2835-mbox", persistent, never started again), and only when a card is to be used. It asks the
// firmware of a Raspberry Pi for the voltage and the clock of the card's slot, over the mailbox that nobody else gets, and vouches
// for them as long as it lives. The controller's page is not in its grant: it cannot touch a card.
//
// Stdout has READY and one SAME for each `?` on stdin, and its end takes the word for the slot back. Descriptor 3 has the
// record (usr/lib/emc1). Sentences go to the console.

#![no_std]
#![no_main]

mod physical;

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    physical::start::<false>()
}
