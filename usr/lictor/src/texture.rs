//! What a virgl resource costs the host, whatever backing its client declared: Mesa
//! declares one page for a texture that it never reads back. An estimate, on the high
//! side: a driver's alignment is not in it, but a texel is rounded up to a power of two,
//! a side of a block format to whole blocks, the samples to a count that GPUs have, and
//! the whole to a page.

const PIPE_BUFFER: u32 = 0;
const PIPE_TEXTURE_3D: u32 = 3;
const PAGE: u64 = 4096;

/// The shape a `ResourceCreate3d` asks for, as the host will read it.
#[derive(Clone, Copy, Debug, Default)]
pub struct Shape {
    pub target: u32, pub format: u32, pub width: u32, pub height: u32, pub depth: u32,
    pub array_size: u32, pub last_level: u32, pub nr_samples: u32,
}

/// Bytes a texel takes, by virgl format number (virglrenderer 1.1.0, `virgl_hw.h`). A
/// format of three channels is stored as four, and an ETC one unpacked, as a GPU without
/// its decoder keeps it. The other block formats take a byte or less. A number that this
/// table does not know takes as much as the largest format a texture may have.
fn texel_bytes(format: u32) -> u64 {
    match format {
        9..=11 | 23 | 64 | 69 | 74 | 82 | 95 | 105..=116 | 127 | 130 | 139 | 143..=148 | 150 |
            168..=169 | 177 | 181 | 201..=203 | 205..=207 | 255..=258 | 279..=306 | 312 | 318 | 322 |
            326 | 348..=370 | 375 | 395..=396 | 405 => 1,
        5..=7 | 12..=16 | 48 | 52 | 56 | 60 | 65 | 70 | 75 | 83 | 91 | 96 | 117..=118 | 120 | 122 |
            133 | 135 | 141..=142 | 149 | 151..=152 | 154..=156 | 158 | 163..=167 | 170..=171 | 178 |
            182 | 185 | 189 | 204 | 208..=211 | 213..=215 | 227..=228 | 242 | 247..=248 | 254 |
            263..=264 | 311 | 313 | 319..=321 | 324..=325 | 327 | 330..=333 | 338..=340 | 376..=378 |
            384 | 394 | 398..=401 | 406..=411 | 420..=424 | 426..=428 => 2,
        1..=4 | 8 | 17..=22 | 28 | 32 | 36 | 40 | 44 | 49 | 53 | 57 | 61 | 66..=68 | 71..=72 |
            76..=77 | 84..=85 | 87 | 92 | 97..=104 | 119 | 121 | 123..=125 | 128..=129 | 131..=132 |
            134 | 136..=137 | 140 | 153 | 157 | 159..=160 | 162 | 172..=176 | 179..=180 | 183..=184 |
            186 | 190 | 193 | 197 | 212 | 216..=219 | 221..=223 | 225..=226 | 229..=233 | 243..=245 |
            249..=250 | 253 | 265..=278 | 308 | 314..=317 | 323 | 328..=329 | 334..=337 | 341..=347 |
            371..=374 | 379..=383 | 385..=393 | 397 | 402..=404 | 425 | 429..=435 | 437..=440 => 4,
        24 | 29 | 33 | 37 | 41 | 45 | 50..=51 | 54..=55 | 58..=59 | 62..=63 | 88 | 93..=94 | 126 |
            138 | 161 | 187..=188 | 191..=192 | 194 | 198 | 220 | 224 | 234..=238 | 246 | 251..=252 |
            418..=419 | 436 | 441..=442 => 8,
        26..=27 | 412..=415 => 32,
        _ => 16,
    }
}

/// Whether a format is stored in blocks, or a pair of texels in one word. Its sides count
/// in fours: a wider block takes no more than the blocks of four in its place.
fn in_blocks(format: u32) -> bool {
    matches!(format, 14..=15 | 105..=118 | 143..=146 | 226..=228 | 255..=258 | 269..=306 | 327 | 348..=370 | 384
        | 394..=396 | 398 | 422 | 426)
}

/// The host memory of a resource, every level, layer and sample of it. Each number is the
/// client's, so nothing here may overflow.
pub fn host_bytes(s: &Shape) -> u64 {
    let texel = if s.target == PIPE_BUFFER { 1 } else { texel_bytes(s.format) };
    let block = if s.target != PIPE_BUFFER && in_blocks(s.format) { 4 } else { 1 };
    // GL may give more samples than were asked for, and V3D has four or none.
    let samples = if s.nr_samples > 1 { u64::from(s.nr_samples).next_power_of_two().max(4) } else { 1 };
    let mut texels = 0u64;
    for level in 0..=s.last_level.min(31) {
        let at = |n: u32| u64::from((n >> level).max(1));
        let side = |n: u32| at(n).next_multiple_of(block);
        let depth = if s.target == PIPE_TEXTURE_3D { at(s.depth) } else { s.depth.max(1).into() };
        texels = texels.saturating_add(side(s.width).saturating_mul(side(s.height)).saturating_mul(depth));
    }
    let copies = u64::from(s.array_size.max(1)).saturating_mul(samples);
    texels.saturating_mul(copies).saturating_mul(texel).saturating_add(PAGE - 1) & !(PAGE - 1)
}

/// Who pays for what a connection makes: its program, by the kernel's tag, so that a
/// second connection gives it no second share. 0 is the compositor's own, which is never
/// refused, so programs whose tag is not known (0 too) pay together as one.
pub fn payer(stripes: u64) -> u64 { if stripes == 0 { u64::MAX } else { stripes } }

#[cfg(test)]
mod tests {
    use super::*;
    const BGRA: u32 = 1;
    fn flat(format: u32, width: u32, height: u32) -> Shape {
        Shape { target: 2, format, width, height, depth: 1, array_size: 1, ..Shape::default() }
    }
    #[test]
    fn a_texture_costs_its_texels_whatever_was_declared() {
        assert_eq!(host_bytes(&flat(BGRA, 4096, 4096)), 64 << 20);
        assert_eq!(host_bytes(&flat(BGRA, 1, 1)), PAGE, "no less than a page");
        assert_eq!(host_bytes(&Shape { nr_samples: 4, ..flat(BGRA, 1024, 1024) }), 16 << 20);
        assert_eq!(host_bytes(&Shape { nr_samples: 1, ..flat(BGRA, 1024, 1024) }), 4 << 20);
        assert_eq!(host_bytes(&Shape { nr_samples: 2, ..flat(BGRA, 1024, 1024) }), 16 << 20, "V3D gives four");
        assert_eq!(host_bytes(&Shape { target: 4, array_size: 6, ..flat(BGRA, 1024, 1024) }), 24 << 20);
        assert_eq!(host_bytes(&Shape { target: PIPE_BUFFER, ..flat(64, 1 << 20, 1) }), 1 << 20);
        assert_eq!(host_bytes(&Shape { target: PIPE_BUFFER, ..flat(31, 1 << 20, 1) }), 1 << 20, "a buffer's width is bytes");
    }
    #[test]
    fn every_level_counts_and_only_a_volume_shrinks_in_depth() {
        // 1024 + 256 + 64 + 16 + 4 KiB, then 1024 + 256 + 64 + 16 + 4 + 1 bytes.
        let full = Shape { last_level: 10, ..flat(64, 1024, 1024) };
        assert_eq!(host_bytes(&full), (1364 + 4) << 10);
        let volume = Shape { target: PIPE_TEXTURE_3D, depth: 64, last_level: 1, ..flat(64, 64, 64) };
        assert_eq!(host_bytes(&volume), (256 + 32) << 10);
        let layers = Shape { target: 7, array_size: 64, last_level: 1, ..flat(64, 64, 64) };
        assert_eq!(host_bytes(&layers), (256 + 64) << 10);
    }
    #[test]
    fn a_block_format_is_charged_by_whole_blocks() {
        const DXT5: u32 = 108;
        assert_eq!(host_bytes(&flat(DXT5, 1024, 1024)), 1 << 20);
        // 4096 blocks of 16 bytes a layer, though a row of texels is one high.
        assert_eq!(host_bytes(&Shape { target: 7, array_size: 2048, ..flat(DXT5, 16384, 1) }), 128 << 20);
        assert_eq!(host_bytes(&Shape { target: 7, array_size: 2048, ..flat(BGRA, 16384, 1) }), 128 << 20, "four bytes, no block");
        assert_eq!(host_bytes(&Shape { target: PIPE_BUFFER, ..flat(DXT5, 4097, 1) }), 2 * PAGE, "a buffer has no blocks");
    }
    #[test]
    fn a_format_takes_what_its_name_says() {
        // DXT5, R8; B5G6R5, NV12; Z24S8, R8G8B8, ETC2_RGB8; R16G16B16A16, Z32S8; R32G32B32A32, R32G32B32.
        for (bytes, formats) in [(1, &[108, 64][..]), (2, &[7, 166]), (4, &[19, 66, 269]), (8, &[94, 126]), (16, &[31, 30])] {
            for &f in formats { assert_eq!(texel_bytes(f), bytes, "format {f}"); }
        }
        for unknown in [0, 73, 259, 443, u32::MAX] { assert_eq!(texel_bytes(unknown), 16, "format {unknown}"); }
    }
    #[test]
    fn no_shape_a_client_writes_overflows() {
        let worst = Shape { target: PIPE_TEXTURE_3D, format: 27, width: u32::MAX, height: u32::MAX, depth: u32::MAX,
            array_size: u32::MAX, last_level: u32::MAX, nr_samples: u32::MAX };
        assert_eq!(host_bytes(&worst), u64::MAX & !(PAGE - 1));
        assert_eq!(host_bytes(&Shape::default()), PAGE);
    }
    #[test]
    fn an_unknown_program_never_pays_as_the_compositor() {
        assert_eq!(payer(7), 7);
        assert_ne!(payer(0), 0);
    }
}
