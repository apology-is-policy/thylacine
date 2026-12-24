// mac-line-probe's pure half: how a result line reaches stdout, host-tested by tools/test-rust.sh.
#![cfg_attr(not(test), no_std)]

extern crate alloc;

use alloc::vec::Vec;

/// Where a line goes; the probe's is stdout, the tests' records each call.
pub trait Sink {
    fn write(&mut self, bytes: &[u8]);
}

/// Says `line` in ONE write: the console keeps a write whole against other programs' writes.
pub fn say_to<S: Sink + ?Sized>(sink: &mut S, line: &str) {
    const PREFIX: &[u8] = b"mac-line-probe: ";
    let mut buf: Vec<u8> = Vec::with_capacity(PREFIX.len() + line.len() + 1);
    buf.extend_from_slice(PREFIX);
    buf.extend_from_slice(line.as_bytes());
    buf.push(b'\n');
    sink.write(&buf);
}

#[cfg(test)]
mod tests {
    use super::*;

    struct Calls(Vec<Vec<u8>>);
    impl Sink for Calls {
        fn write(&mut self, bytes: &[u8]) {
            self.0.push(bytes.to_vec());
        }
    }

    #[test]
    fn a_line_is_one_write() {
        let mut calls = Calls(Vec::new());
        say_to(&mut calls, "hold: connected");
        assert_eq!(calls.0, vec![b"mac-line-probe: hold: connected\n".to_vec()]);
    }

    #[test]
    fn an_empty_line_is_still_one_write() {
        let mut calls = Calls(Vec::new());
        say_to(&mut calls, "");
        assert_eq!(calls.0, vec![b"mac-line-probe: \n".to_vec()]);
    }
}
