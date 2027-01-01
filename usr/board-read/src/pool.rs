//! The first program of a machine that lets Stratum's own server have partition 3 of a card that may be lost, and writes one fixed list of files
//! to it (docs/BOARD-STORAGE-DESIGN.md section 14). No login, no disk of the system's, nothing started from the card, no second try.

pub mod course;
pub mod list;
pub mod work;

#[cfg(test)]
mod tests;
#[cfg(test)]
mod work_tests;
