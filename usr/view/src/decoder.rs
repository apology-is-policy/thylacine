// view-decode -- turns one picture into pixels for `view` and `gallery`
// (docs/BROWSER-IPC-DESIGN.md 10.1; confined.rs is their half). A picture can come from
// anywhere, and a decoder it takes over can do what its process can. So this one is born
// with no root, no capabilities and an empty environment, and holds the picture, to read,
// and one end of a channel. Its one argument is the most pixels it may decode. It answers
// with one message, offers the pixels there, and stays until they have been taken.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::format;
use alloc::string::String;
use alloc::vec;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use libthyla_rs::env;
use libthyla_rs::eprintln;
use libthyla_rs::handle::Rights;
use libthyla_rs::mycelium::{Channel, Memory};

use view::{decode, Answer, Raster, READ_CAP, TOO_LONG};

/// The most pixels its starter accepts.
fn max_pixels() -> Option<u64> {
    core::str::from_utf8(env::args().operands().next()?).ok()?.parse().ok()
}

fn picture_raster(picture: &Memory, max_pixels: u64) -> Result<Raster, String> {
    let unread = |e| format!("cannot read: {}", e);
    let size = picture.size().map_err(unread)?;
    if size > READ_CAP as u64 {
        return Err(String::from(TOO_LONG));
    }
    let mut bytes = vec![0u8; size as usize];
    picture.read_at(&mut bytes, 0).map_err(unread)?;
    decode(&bytes, max_pixels)
}

/// The raster in memory of its own, offered to the starter for reading.
fn offer(end: &Channel, r: &Raster) -> libthyla_rs::err::Result<Answer> {
    let pixels = Memory::new(r.argb.len() as u64 * 4)?;
    let mut chunk = vec![0u8; 64 * 1024];
    let mut at = 0;
    for run in r.argb.chunks(chunk.len() / 4) {
        for (to, px) in chunk.chunks_exact_mut(4).zip(run) {
            to.copy_from_slice(&px.to_le_bytes());
        }
        let n = run.len() * 4;
        pixels.write_at(&chunk[..n], at)?;
        at += n as u64;
    }
    // The offer keeps the pixels once this handle is closed.
    let offer = end.offer(&[(&pixels, Rights::READ)])?;
    Ok(Answer::Raster { w: r.w, h: r.h, offer })
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    let by_hand = || -> i64 {
        eprintln!("view-decode: this is a part of view and gallery, which start it themselves");
        1
    };
    let Some(max_pixels) = max_pixels() else {
        return by_hand();
    };
    // SAFETY: `confined::start_decoder` starts this program with the picture as 0, 1 and 2,
    // and its end of the channel as 3; nothing else here closes 0 or 3.
    let (picture, end) = unsafe {
        (Memory::from_raw_fd(0, Rights::READ), Channel::from_raw_fd(3, Rights::READ | Rights::WRITE))
    };
    let answer = match picture_raster(&picture, max_pixels) {
        Ok(r) => offer(&end, &r).unwrap_or_else(|e| Answer::Refused(format!("cannot hand it over: {}", e))),
        Err(why) => Answer::Refused(why),
    };
    if end.send(&answer.pack()).is_err() {
        return by_hand();
    }
    // An offer ends with whoever made it: wait until the starter closes its end or ends this.
    let _ = end.receive(&mut [0u8; 1]);
    0
}
