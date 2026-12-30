//! Host-only visual fixture using the exact production renderer, never a
//! simulated authorization path. Run with --no-default-features on the host.
use lictor::{model::{Model, State}, render};
use std::{fs, io::Write, path::PathBuf};
fn write(path: PathBuf, w: usize, h: usize, pixels: Vec<u32>) {
    let mut file = fs::File::create(path).unwrap();
    write!(file, "P6\n{w} {h}\n255\n").unwrap();
    let rgb: Vec<u8> = pixels.into_iter().flat_map(|p| [(p >> 16) as u8, (p >> 8) as u8, p as u8]).collect();
    file.write_all(&rgb).unwrap();
}
/// usage: render-preview <output directory> [WxH | card-WxH ...]
/// Prefix a size with card- for a pending prompt with the card warning.
/// Each size given is the screen with nothing waiting, at every scale it
/// fits at, as `empty-WxH@K.ppm`: what a screendump of a guest is put beside.
fn main() {
    let out = PathBuf::from(std::env::args().nth(1).expect("output directory"));
    fs::create_dir_all(&out).unwrap();
    for size in std::env::args().skip(2) {
        let card = size.starts_with("card-");
        let size = size.strip_prefix("card-").unwrap_or(&size);
        let (w, h) = size.split_once('x').expect("a size is WxH");
        let (w, h): (usize, usize) = (w.parse().unwrap(), h.parse().unwrap());
        for k in (1..=render::MAX_SCALE).filter(|&k| render::fits_at(w as u32, h as u32, k)) {
            let mut pixels = vec![0; w * h];
            let mut model = Model::default();
            if card {
                model = Model { state: State::Pending, pid: 2471, principal: 1000, stripes: 1,
                    caps: 1 << 13, term_ns: 0, request_deadline_ns: 1, propagating: true,
                    user: b"operator".to_vec(), level: b"imperium".to_vec(), notice: Vec::new() };
            }
            render::render(&mut pixels, w as u32, h as u32, k, None, &model, 0, "US").unwrap();
            if card { render::card_strip(&mut pixels, w as u32, h as u32, k).unwrap(); }
            let kind = if card { "card" } else { "empty" };
            write(out.join(format!("{kind}-{w}x{h}@{k}.ppm")), w, h, pixels);
        }
    }
    for (name, w, h, caps, state) in [
        ("post", 1280, 800, 1 << 13, State::Pending),
        ("dac-chown", 1280, 800, (1 << 7) | (1 << 8), State::Pending),
        ("all-minimum", 800, 720, 0x3f80, State::Pending),
        ("imperium", 1280, 800, 0xa380, State::Pending),
        ("denied", 1280, 800, 1 << 9, State::Denied),
        ("empty", 1280, 800, 0, State::Empty),
    ] {
        let m = if caps == 0 { Model::default() } else { Model {
            state, pid: 2471, principal: 1000, stripes: 1, caps, term_ns: 0,
            request_deadline_ns: 1, propagating: true, user: b"michael".to_vec(),
            level: b"imperium".to_vec(), notice: Vec::new(),
        }};
        // At one pixel to a layout pixel, and the same screen at two.
        for k in 1..=render::MAX_SCALE {
            let (w, h) = (w * k, h * k);
            let mut pixels = vec![0; w * h];
            render::render(&mut pixels, w as u32, h as u32, k, None, &m, 0, "US").unwrap();
            let at = if k == 1 { String::new() } else { format!("@{k}x") };
            write(out.join(format!("{name}{at}.ppm")), w, h, pixels);
        }
    }
}
