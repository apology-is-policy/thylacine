// The memory of a saved machine, as it lies on the Mac's disk (docs/MAC-RUNNER.md 4.8). The keys of
// an open home are in that memory and nowhere else on the disk in the clear, so QEMU's stream is
// sealed on its way to the file and opened on its way back: the plain one is never in a file.
//
// The file is a line that says what it is and then pieces, each a word (the length of its bytes, and
// in the highest bit whether it is the last), the bytes under AES-256 in counter mode, and an
// HMAC-SHA256 over the piece's number, that word and those bytes. A key seals one stream and never
// another, so the piece's number is all the counter needs to begin with. A piece is given on only
// after its sum was right: a file that was cut, or put together anew, ends the opening.
use std::ffi::c_void;
use std::io::{self, ErrorKind, Read, Write};

const MAGIC: &[u8] = b"thylacine state 1\n";
const PIECE: usize = 1 << 20;
const LAST: u32 = 1 << 31;
const SUM: usize = 32;

/// 32 bytes for the cipher and 32 for the sums.
pub struct Key([u8; 64]);

impl Key {
    pub fn new() -> io::Result<Key> {
        let mut key = [0u8; 64];
        // SAFETY: 64 bytes of this function's own; getentropy gives up to 256 at once.
        match unsafe { libc::getentropy(key.as_mut_ptr().cast(), key.len()) } {
            0 => Ok(Key(key)),
            _ => Err(io::Error::last_os_error()),
        }
    }

    /// None if it has not a key's length.
    pub fn from_bytes(bytes: &[u8]) -> Option<Key> {
        Some(Key(bytes.try_into().ok()?))
    }

    pub fn bytes(&self) -> &[u8] {
        &self.0
    }
}

impl Drop for Key {
    fn drop(&mut self) {
        // SAFETY: 64 bytes that are this value's. memset_s is not left out by a compiler that sees
        // nobody read them again.
        unsafe { libc::memset_s(self.0.as_mut_ptr().cast(), 64, 0, 64) };
    }
}

type Cryptor = *mut c_void;

// CommonCrypto, which is in every macOS program's libSystem.
extern "C" {
    fn CCCryptorCreateWithMode(
        operation: u32,
        mode: u32,
        algorithm: u32,
        padding: u32,
        iv: *const u8,
        key: *const u8,
        key_length: usize,
        tweak: *const u8,
        tweak_length: usize,
        rounds: libc::c_int,
        options: u32,
        cryptor: *mut Cryptor,
    ) -> i32;
    fn CCCryptorUpdate(
        cryptor: Cryptor,
        data: *const u8,
        length: usize,
        out: *mut u8,
        room: usize,
        moved: *mut usize,
    ) -> i32;
    fn CCCryptorRelease(cryptor: Cryptor) -> i32;
    fn CCHmacInit(context: *mut [u32; 96], algorithm: u32, key: *const u8, length: usize);
    fn CCHmacUpdate(context: *mut [u32; 96], data: *const u8, length: usize);
    fn CCHmacFinal(context: *mut [u32; 96], sum: *mut u8);
}

// AES-256 in counter mode over `data`, which is the same either way.
fn cipher(key: &[u8; 32], counter: &[u8; 16], data: &mut [u8]) -> io::Result<()> {
    const ENCRYPT: u32 = 0;
    const CTR: u32 = 4;
    const AES: u32 = 0;
    const NO_PADDING: u32 = 0;
    const BIG_ENDIAN: u32 = 2;
    let bad = |rc: i32| io::Error::other(format!("CommonCrypto answers {rc}"));
    let mut cryptor: Cryptor = std::ptr::null_mut();
    // SAFETY: a key and a counter of the lengths this cipher has, no tweak, and a place for the result.
    let rc = unsafe {
        CCCryptorCreateWithMode(
            ENCRYPT,
            CTR,
            AES,
            NO_PADDING,
            counter.as_ptr(),
            key.as_ptr(),
            key.len(),
            std::ptr::null(),
            0,
            0,
            BIG_ENDIAN,
            &mut cryptor,
        )
    };
    if rc != 0 {
        return Err(bad(rc));
    }
    let mut moved = 0;
    // SAFETY: the cryptor that was just made, released once; it works in place in data's own bytes.
    let rc = unsafe {
        let at = data.as_mut_ptr();
        let rc = CCCryptorUpdate(cryptor, at, data.len(), at, data.len(), &mut moved);
        CCCryptorRelease(cryptor);
        rc
    };
    match rc {
        0 if moved == data.len() => Ok(()),
        _ => Err(bad(rc)),
    }
}

fn sum(key: &[u8; 32], parts: &[&[u8]]) -> [u8; SUM] {
    const SHA256: u32 = 2;
    let mut context = [0u32; 96];
    let mut sum = [0u8; SUM];
    // SAFETY: a CCHmacContext is these 96 words; it is begun, fed and ended here, and a sum by SHA-256
    // has 32 bytes.
    unsafe {
        CCHmacInit(&mut context, SHA256, key.as_ptr(), key.len());
        for part in parts {
            CCHmacUpdate(&mut context, part.as_ptr(), part.len());
        }
        CCHmacFinal(&mut context, sum.as_mut_ptr());
    }
    sum
}

// What is done with each piece, by its number.
struct Pieces<'a> {
    cipher: &'a [u8; 32],
    sums: &'a [u8; 32],
    number: u64,
}

impl Pieces<'_> {
    fn of(key: &Key) -> Pieces<'_> {
        let (cipher, sums) = key.0.split_at(32);
        Pieces {
            cipher: cipher.try_into().expect("half of 64 bytes"),
            sums: sums.try_into().expect("the other half"),
            number: 0,
        }
    }

    // The number in the counter's upper half; the lower one counts a piece's blocks.
    fn cipher(&self, data: &mut [u8]) -> io::Result<()> {
        let mut counter = [0u8; 16];
        counter[..8].copy_from_slice(&self.number.to_be_bytes());
        cipher(self.cipher, &counter, data)
    }

    fn sum(&self, word: u32, sealed: &[u8]) -> [u8; SUM] {
        let (number, word) = (self.number.to_le_bytes(), word.to_le_bytes());
        sum(self.sums, &[&number, &word, sealed])
    }
}

// Fill `buf`, or as much of it as there is before the end.
fn fill(from: &mut impl Read, buf: &mut [u8]) -> io::Result<usize> {
    let mut have = 0;
    while have < buf.len() {
        match from.read(&mut buf[have..]) {
            Ok(0) => break,
            Ok(n) => have += n,
            Err(e) if e.kind() == ErrorKind::Interrupted => {}
            Err(e) => return Err(e),
        }
    }
    Ok(have)
}

/// All of `from`, sealed, to `to`. Returns how many bytes there were.
pub fn seal(from: &mut impl Read, to: &mut impl Write, key: &Key) -> io::Result<u64> {
    let mut pieces = Pieces::of(key);
    let mut buf = vec![0u8; PIECE];
    let mut all = 0;
    to.write_all(MAGIC)?;
    loop {
        // One that is not full is the last; there is one, if an empty one, after a stream of full ones.
        let n = fill(from, &mut buf)?;
        let word = n as u32 | if n < PIECE { LAST } else { 0 };
        let piece = &mut buf[..n];
        pieces.cipher(piece)?;
        to.write_all(&word.to_le_bytes())?;
        to.write_all(piece)?;
        to.write_all(&pieces.sum(word, piece))?;
        pieces.number += 1;
        all += n as u64;
        if n < PIECE {
            return Ok(all);
        }
    }
}

/// What `seal` made, opened, to `to`. An error means that it is not whole or not this key's; what was
/// given on by then was right as far as it went.
pub fn open(from: &mut impl Read, to: &mut impl Write, key: &Key) -> io::Result<u64> {
    let broken = |what: &str| io::Error::new(ErrorKind::InvalidData, what.to_string());
    let mut magic = [0u8; MAGIC.len()];
    if fill(from, &mut magic)? != magic.len() || magic != MAGIC {
        return Err(broken("this is no saved machine"));
    }
    let mut pieces = Pieces::of(key);
    let mut buf = vec![0u8; PIECE + SUM];
    let mut all = 0;
    loop {
        let mut word = [0u8; 4];
        if fill(from, &mut word)? != word.len() {
            return Err(broken("the saved machine is cut off"));
        }
        let word = u32::from_le_bytes(word);
        let (n, last) = ((word & !LAST) as usize, word & LAST != 0);
        if n > PIECE || (n < PIECE) != last {
            return Err(broken("the saved machine is not as it was written"));
        }
        if fill(from, &mut buf[..n + SUM])? != n + SUM {
            return Err(broken("the saved machine is cut off"));
        }
        let (piece, rest) = buf.split_at_mut(n);
        let right = pieces.sum(word, piece);
        // Every byte is looked at, so that the time says nothing of the first that is wrong.
        let differ = right
            .iter()
            .zip(&rest[..SUM])
            .fold(0, |d, (a, b)| d | (a ^ b));
        if differ != 0 {
            return Err(broken(
                "the saved machine is not as it was written, or has another key",
            ));
        }
        pieces.cipher(piece)?;
        to.write_all(piece)?;
        pieces.number += 1;
        all += n as u64;
        if last {
            return match fill(from, &mut [0u8; 1])? {
                0 => Ok(all),
                _ => Err(broken("there is more behind the saved machine")),
            };
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn hex(s: &str) -> Vec<u8> {
        (0..s.len() / 2)
            .map(|i| u8::from_str_radix(&s[2 * i..2 * i + 2], 16).unwrap())
            .collect()
    }

    fn key(n: u8) -> Key {
        let bytes: Vec<u8> = (0..64).map(|i| i ^ n).collect();
        Key::from_bytes(&bytes).unwrap()
    }

    fn stream(n: usize) -> Vec<u8> {
        (0..n)
            .map(|i| (i as u32).wrapping_mul(2654435761) as u8 ^ (i >> 13) as u8)
            .collect()
    }

    fn sealed(plain: &[u8], k: &Key) -> Vec<u8> {
        let mut out = Vec::new();
        assert_eq!(
            seal(&mut &plain[..], &mut out, k).unwrap(),
            plain.len() as u64
        );
        out
    }

    fn opened(sealed: &[u8], k: &Key) -> Result<Vec<u8>, String> {
        let mut out = Vec::new();
        match open(&mut &sealed[..], &mut out, k) {
            Ok(n) => {
                assert_eq!(n, out.len() as u64);
                Ok(out)
            }
            Err(e) => Err(e.to_string()),
        }
    }

    #[test]
    fn the_cipher_and_the_sum_are_the_ones_they_say_they_are() {
        // NIST SP 800-38A, F.5.5: CTR-AES256.Encrypt.
        let k = hex("603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4");
        let counter = hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
        let mut data = hex(
            "6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51\
             30c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710",
        );
        let (k, counter) = (k.try_into().unwrap(), counter.try_into().unwrap());
        cipher(&k, &counter, &mut data).unwrap();
        let want = "601ec313775789a5b7a7f504bbf3d228f443e3ca4d62b59aca84e990cacaf5c5\
                    2b0930daa23de94ce87017ba2d84988ddfc9c58db67aada613c2dd08457941a6";
        assert_eq!(data, hex(want));
        // RFC 4231, 4.3: a key of 4 bytes. HMAC takes one that is filled up with zeros for the same.
        let mut jefe = [0u8; 32];
        jefe[..4].copy_from_slice(b"Jefe");
        let want = "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843";
        assert_eq!(
            sum(&jefe, &[b"what do ya want ", b"for nothing?"]).to_vec(),
            hex(want)
        );
    }

    #[test]
    fn what_was_sealed_is_opened_whatever_its_length() {
        let k = key(0);
        for n in [
            0,
            1,
            15,
            16,
            PIECE - 1,
            PIECE,
            PIECE + 1,
            2 * PIECE,
            3 * PIECE + 77,
        ] {
            let plain = stream(n);
            let file = sealed(&plain, &k);
            assert_eq!(
                file.len(),
                MAGIC.len() + n + (n / PIECE + 1) * (4 + SUM),
                "{n}"
            );
            assert!(opened(&file, &k).unwrap() == plain, "{n}");
        }
    }

    #[test]
    fn nothing_of_the_memory_is_in_the_file_and_no_two_pieces_look_alike() {
        let plain = vec![0u8; 3 * PIECE];
        let file = sealed(&plain, &key(0));
        let piece = |i: usize| &file[MAGIC.len() + i * (4 + PIECE + SUM) + 4..][..PIECE];
        assert!(piece(0) != piece(1) && piece(1) != piece(2));
        for i in 0..3 {
            assert!(piece(i).chunks(16).all(|c| c != [0u8; 16]));
        }
        // Not two blocks of one piece either.
        assert_ne!(piece(0)[..16], piece(0)[16..32]);
    }

    // The two pieces of one stream, made with OpenSSL's cipher and Python's HMAC. A key that seals two
    // pieces with the same blocks of its stream, moved or not, opens what it sealed all the same.
    #[test]
    fn a_sealed_stream_is_what_others_make_of_it() {
        let file = sealed(&stream(PIECE + 21), &key(0));
        assert_eq!(file.len(), 1048687);
        assert_eq!(
            file[file.len() - SUM - 21..file.len() - SUM],
            hex("d12c377cde9d8d2aac26fbd3a032541cd084ce4cc6")
        );
        assert_eq!(
            crate::install::Sum::of(&file),
            "631e7738a2ae3ffcd0804fcb84d346a8287960884d9b1a44987cb7e397eb412d"
        );
        let blank = sealed(&vec![0u8; 2 * PIECE], &key(0));
        let piece = |i: usize| &blank[MAGIC.len() + i * (4 + PIECE + SUM) + 4..][..PIECE];
        let first: std::collections::HashSet<&[u8]> = piece(0).chunks(16).collect();
        assert_eq!(first.len(), PIECE / 16);
        assert!(piece(1).chunks(16).all(|block| !first.contains(block)));
    }

    #[test]
    fn any_change_of_the_file_is_seen_before_the_piece_is_given_on() {
        let k = key(0);
        let plain = stream(2 * PIECE + 5);
        let file = sealed(&plain, &k);
        let step = 4 + PIECE + SUM;
        let at = |i: usize| MAGIC.len() + i * step;
        // A bit of the line, of each word, of the bytes, of the sum.
        for i in [
            0,
            at(0),
            at(0) + 3,
            at(1) + 2,
            at(1) + 4,
            at(1) + 4 + PIECE,
            at(2) + 6,
            file.len() - 1,
        ] {
            let mut bad = file.clone();
            bad[i] ^= 1;
            assert!(opened(&bad, &k).is_err(), "byte {i}");
        }
        // Cut anywhere, a piece boundary too; more behind it; two pieces that change places; one left out.
        for n in [0, 5, at(0), at(1), at(1) + 9, at(2), file.len() - 1] {
            assert!(opened(&file[..n], &k).is_err(), "cut at {n}");
        }
        assert!(opened(&[&file[..], b"x"].concat(), &k).is_err());
        let (a, b, c) = (&file[at(0)..at(1)], &file[at(1)..at(2)], &file[at(2)..]);
        assert!(opened(&[MAGIC, a, b, c].concat(), &k).is_ok());
        assert!(opened(&[MAGIC, b, a, c].concat(), &k).is_err());
        assert!(opened(&[MAGIC, a, c].concat(), &k).is_err());
        assert!(opened(&[MAGIC, a, a, c].concat(), &k).is_err());
        assert!(opened(&file, &key(1)).unwrap_err().contains("another key"));
        // What went before the bad piece is all that was given on.
        let mut bad = file.clone();
        bad[at(1) + 4] ^= 1;
        let mut out = Vec::new();
        open(&mut &bad[..], &mut out, &k).unwrap_err();
        assert!(out == plain[..PIECE]);
    }

    #[test]
    fn a_reader_that_gives_little_at_a_time_makes_the_same_file() {
        struct Drops<'a>(&'a [u8]);
        impl Read for Drops<'_> {
            fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
                let n = buf.len().min(self.0.len()).min(1021);
                buf[..n].copy_from_slice(&self.0[..n]);
                self.0 = &self.0[n..];
                Ok(n)
            }
        }
        let (k, plain) = (key(0), stream(PIECE + 4321));
        let mut out = Vec::new();
        seal(&mut Drops(&plain), &mut out, &k).unwrap();
        assert!(out == sealed(&plain, &k));
        let mut back = Vec::new();
        open(&mut Drops(&out), &mut back, &k).unwrap();
        assert!(back == plain);
    }

    #[test]
    fn a_key_is_a_new_one_each_time() {
        let (a, b) = (Key::new().unwrap(), Key::new().unwrap());
        assert_ne!(a.bytes(), b.bytes());
        assert!(Key::from_bytes(&a.bytes()[..63]).is_none());
    }
}
