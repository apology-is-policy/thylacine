// Decoding a picture somewhere it can do no harm (docs/BROWSER-IPC-DESIGN.md 10.1): this
// half runs in the program that wants the pixels, and never parses the picture itself;
// `view-decode` is the other half. Whoever shows a picture calls `decode` here.

use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

use libthyla_rs::err::Error;
use libthyla_rs::handle::Rights;
use libthyla_rs::mycelium::{channel, Accept, Channel, Claimed, Memory};
use libthyla_rs::notes::{self, NoteTarget};
use libthyla_rs::poll::{AsFd, PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::{Child, Command, Stdio};

use crate::{decoder_pages, Answer, Raster, ANSWER_MAX, DECODER_PAGES_LEAST};

/// The decoder, by its absolute path: a spawn resolves a relative name against the working
/// directory, never a search path.
const DECODER: &str = "/bin/view-decode";

/// How long the decoder may take. A decode within a budget takes about a second at most;
/// lantern gives up on `view` itself after 30.
const DECODER_LIMIT_MS: u32 = 20_000;

/// Start the decoder with the picture, to read, and its end of the channel: no root, no
/// capabilities, one thread, and none of the environment, which holds the pane's address.
/// The picture is also its output and its errors, so that anything it prints goes nowhere.
fn start_decoder(picture: &Memory, end: &Channel, max_pixels: u64) -> Result<Child, Error> {
    let input = || -> Result<Stdio, Error> { Ok(Stdio::File(picture.share(Rights::READ)?.into_file())) };
    let start = |pages: u32| -> Result<Child, Error> {
        let end = end.share(Rights::READ | Rights::WRITE)?;
        Command::new(DECODER)
            .arg(format!("{}", max_pixels))
            .no_root()
            .caps(0)
            .env_clear()
            .thread_budget(1)
            .page_budget(pages)
            .stdin(input()?)
            .stdout(input()?)
            .stderr(input()?)
            .inherit_fd(end.as_raw_fd())
            .spawn()
    };
    // A program that may use less than that cannot give it, and is told so in no other way
    // than by a spawn that fails. Never without a budget: a failure can also mean that
    // memory is short.
    let mut pages = decoder_pages(max_pixels);
    loop {
        match start(pages) {
            Err(Error::Io) if pages / 2 >= DECODER_PAGES_LEAST => pages /= 2,
            r => return r,
        }
    }
}

/// Wait for the decoder's answer and copy the raster out. The picture may have taken the
/// decoder over, so everything it says is checked, and the pixels are copied because it
/// can still write them.
fn take_raster(end: &Channel, max_pixels: u64) -> Result<Raster, String> {
    let mut set = PollSet::new();
    set.add(end, PollEvents::READ);
    let ready = set
        .poll(PollTimeout::Millis(DECODER_LIMIT_MS))
        .map_err(|e| format!("cannot wait for the decoder: {}", e))?
        .count();
    if ready == 0 {
        return Err(format!("not decoded within {} seconds", DECODER_LIMIT_MS / 1000));
    }
    let mut buf = [0u8; ANSWER_MAX + 1];
    let n = end.receive(&mut buf).map_err(|e| format!("cannot hear the decoder: {}", e))?;
    if n == 0 {
        return Err(String::from("the decoder stopped without an answer"));
    }
    let (w, h, offer) = match Answer::parse(&buf[..n], max_pixels) {
        Some(Answer::Raster { w, h, offer }) => (w, h, offer),
        Some(Answer::Refused(why)) => return Err(why),
        None => return Err(String::from("the decoder gave no usable answer")),
    };
    let size = w as u64 * h as u64 * 4;
    let claimed = end
        .claim(offer, &[Accept::memory(Rights::READ, size)])
        .map_err(|e| format!("the decoder's pixels were not to be had: {}", e))?;
    let [Claimed::Memory(pixels, there)] = &claimed[..] else {
        return Err(String::from("the decoder gave no pixels"));
    };
    if *there != size {
        return Err(String::from("the decoder gave too few pixels"));
    }
    let mut argb = Vec::with_capacity((size / 4) as usize);
    let mut chunk = vec![0u8; 64 * 1024];
    let mut at = 0;
    while at < size {
        let n = (size - at).min(chunk.len() as u64) as usize;
        pixels.read_at(&mut chunk[..n], at).map_err(|e| format!("cannot read the pixels: {}", e))?;
        argb.extend(chunk[..n].chunks_exact(4).map(|p| u32::from_le_bytes([p[0], p[1], p[2], p[3]])));
        at += n as u64;
    }
    Ok(Raster { w, h, argb })
}

/// Decode a picture of at most `max_pixels`, in a process of its own. `Err` is the reason,
/// in one printable line.
pub fn decode(bytes: Vec<u8>, max_pixels: u64) -> Result<Raster, String> {
    let failed = |e: Error| format!("cannot start the decoder: {}", e);
    let picture = Memory::new(bytes.len() as u64).map_err(failed)?;
    picture.write_at(&bytes, 0).map_err(failed)?;
    drop(bytes);
    let (mine, its) = channel(4096).map_err(failed)?;
    let mut child = start_decoder(&picture, &its, max_pixels).map_err(failed)?;
    // So that a decoder that dies is heard to.
    drop(its);
    drop(picture);
    let r = take_raster(&mine, max_pixels);
    // It has nothing more to say, and one that a picture took over may not want to go.
    let _ = notes::send(NoteTarget::Pid(child.pid()), "kill");
    let _ = child.wait();
    r
}
