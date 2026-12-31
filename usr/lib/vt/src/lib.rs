// The VT interpreter: a byte stream in, a cell grid out (AURORA.md section 3
// -- Aurora is the SCREEN-side of the terminal protocol; Kaua is the
// app-side emitter). The subset covers what the tree's emitters produce
// (libutopia's ANSI + truecolor SGR, Kaua's cursor/erase/alt-screen, login's
// plain lines) plus the classic VT100 core; unknown sequences are parsed and
// dropped (never desync). DECSTBM scroll regions, DECOM origin mode, SU/SD,
// wide (double-width) glyphs, and italic/dim/blink/strike SGR are honored
// (KT-1a); full wide/attr RENDERING is the consumer's (KT-1c/1d).
//
// Colors are the Bonfire palette (docs/UTOPIA-VISUAL.md section 1): default
// bg/fg + the role-derived ANSI-16 map below. SGR 38;2 truecolor passes
// through exactly (libutopia emits it), 38;5 maps via the xterm-256 cube.
//
// A shared crate since H-2a (HALCYON.md section 13.4): aurora hosts one Vt
// per surface; halcyond hosts one per raw-VT pane plus the transcript's
// inline SGR-subset interpreter. Pure no_std + alloc -- the parser is host-
// tested (cargo test -p vt --target aarch64-apple-darwin); the pixel side
// (render.rs, the atlas blit) stays with each consumer.

#![no_std]

extern crate alloc;

use alloc::collections::VecDeque;
use alloc::string::String;
use alloc::vec::Vec;

mod compose;

// Bonfire (UTOPIA-VISUAL.md section 1). The 16-color map derives from the
// section-1.4 role table (slate=blue, sage=cyan, sand=yellow, moss/fen=green,
// dusk=magenta, cinnabar=red); the bright tier lifts each role toward fg
// (brights are not pinned by scripture -- these are Aurora's derivation,
// documented here).
pub const BG: u32 = 0xFF0E_0C0C;
pub const FG: u32 = 0xFFE4_DDD8;
const ANSI: [u32; 16] = [
    0xFF2A_1F1C, // 0 black   (gutter -- visible against bg)
    0xFFC0_6050, // 1 red     (cinnabar)
    0xFF6A_9A6A, // 2 green   (fen)
    0xFFC8_A882, // 3 yellow  (sand)
    0xFF8A_9AC8, // 4 blue    (slate)
    0xFFA8_98C8, // 5 magenta (dusk)
    0xFF8A_B8A8, // 6 cyan    (sage)
    0xFFC8_BDB8, // 7 white   (fg_dim)
    0xFF5A_4E48, // 8 bright black (fg_subtle)
    0xFFE0_7840, // 9 bright red   (ember -- the fire)
    0xFFB8_D098, // 10 bright green (moss)
    0xFFE0_C090, // 11 bright yellow
    0xFFA0_B0E0, // 12 bright blue
    0xFFC0_B0E0, // 13 bright magenta
    0xFFA0_D0C0, // 14 bright cyan
    0xFFE4_DDD8, // 15 bright white (fg)
];

// The palette as runtime state (AURORA-CONFIG.md section 3.6: `theme` is an
// aurora-local setting the OSD live-applies -- no gate, no compositor
// involvement). Cells bake RESOLVED colors at write time, so a theme switch
// remaps existing cells by exact old->new color match (set_theme); truecolor
// SGR passes through a switch untouched, by design.
/// Remap one resolved colour from `old`'s palette entries to `new`'s: the
/// default fg/bg and the ANSI sixteen move, everything else (a truecolor
/// value that is not an entry -- even one that coincidentally equals one)
/// passes through. The SINGLE definition of a live theme change's cell
/// remap (HALCYON-INSTRUMENT 9.4): `Vt::set_palette` here and halcyond's
/// retained-history remap both call it, so the seam and the scrollback
/// beside it can never disagree on what an old colour becomes.
pub fn remap_color(old: Palette, new: Palette, c: u32) -> u32 {
    if c == old.fg {
        return new.fg;
    }
    if c == old.bg {
        return new.bg;
    }
    for i in 0..16 {
        if c == old.ansi[i] {
            return new.ansi[i];
        }
    }
    c
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Palette {
    pub bg: u32,
    pub fg: u32,
    pub ansi: [u32; 16],
}

pub const BONFIRE: Palette = Palette {
    bg: BG,
    fg: FG,
    ansi: ANSI,
};

// Parchment: the light counterpart (warm paper + ink; the ANSI tier darkened
// for contrast on a light field). Values are Aurora's derivation, like the
// Bonfire brights above.
// Slot-uniqueness note (the set_theme exact-match remap): within a palette,
// no two slots may share a value EXCEPT ansi[15] == fg (deliberate + present
// in every theme, so the alias maps consistently across any switch). A
// one-sided alias (a slot aliasing fg in one theme but not another) would
// mis-slot cells on the round-trip -- ansi[0] below is deliberately distinct
// from fg for exactly that reason.
pub const PARCHMENT: Palette = Palette {
    bg: 0xFFF1_EAE0,
    fg: 0xFF2B_2320,
    ansi: [
        0xFF3A_332E, // 0 black (distinct from fg -- see the slot-uniqueness note)
        0xFF9C_3A28, // 1 red
        0xFF3F_6B3F, // 2 green
        0xFF8A_6520, // 3 yellow (dark gold)
        0xFF3A_4E86, // 4 blue
        0xFF6A_4E86, // 5 magenta
        0xFF2F_6E62, // 6 cyan
        0xFF6B_5F58, // 7 white (dim ink)
        0xFF9A_8C82, // 8 bright black
        0xFFB4_472E, // 9 bright red
        0xFF4E_8046, // 10 bright green
        0xFFA0_7828, // 11 bright yellow
        0xFF4A_62A8, // 12 bright blue
        0xFF7E_5EA0, // 13 bright magenta
        0xFF3A_8578, // 14 bright cyan
        0xFF2B_2320, // 15 bright white (= fg)
    ],
};

// Spinifex: green phosphor over near-black (the Tasmanian-bushland name),
// hues kept distinguishable (errors must still read red).
const SPINIFEX: Palette = Palette {
    bg: 0xFF0A_0F0A,
    fg: 0xFF9F_D89A,
    ansi: [
        0xFF1E_2A1E, // 0 black
        0xFFC8_6850, // 1 red
        0xFF5F_A85F, // 2 green
        0xFFB8_B070, // 3 yellow
        0xFF7F_A0A8, // 4 blue (steel)
        0xFF9A_98B8, // 5 magenta (lavender-sage)
        0xFF78_B8A0, // 6 cyan
        0xFF8F_BF8A, // 7 white (dim phosphor)
        0xFF4A_5A48, // 8 bright black
        0xFFE0_7850, // 9 bright red
        0xFF88_D080, // 10 bright green
        0xFFD0_C878, // 11 bright yellow
        0xFF98_C0C8, // 12 bright blue
        0xFFB8_B0D8, // 13 bright magenta
        0xFF98_D8C0, // 14 bright cyan
        0xFF9F_D89A, // 15 bright white (= fg)
    ],
};

pub static THEMES: [(&str, Palette); 3] = [
    ("bonfire", BONFIRE),
    ("parchment", PARCHMENT),
    ("spinifex", SPINIFEX),
];

/// The 18 colours as `RRGGBB,RRGGBB,...` -- bg, fg, then ansi[0..16].
///
/// A per-tile kaua-term must stamp cells in the COMPOSITOR's theme, because
/// the seam ships resolved RGB (HALCYON.md 14.3): the palette is applied at
/// the producer and cannot be re-mapped downstream. This pair is how the
/// compositor says which -- 14.6's tier precedent (`--beacon`) applied to the
/// palette, so a Halcyon theme reaches the terminal core by being PASSED
/// rather than by being duplicated inside it. A theme's colours are the
/// compositor's to own; this crate only renders them.
///
/// The alpha byte is dropped: a spec is opaque by construction, so a decoder
/// re-adds 0xFF and `from_spec(to_spec(p)) == p` holds for any opaque `p`.
pub fn palette_to_spec(p: &Palette) -> String {
    let mut s = String::new();
    let mut put = |c: u32| {
        if !s.is_empty() {
            s.push(',');
        }
        for shift in [16, 8, 0] {
            let byte = (c >> shift) as u8;
            for nib in [byte >> 4, byte & 0xF] {
                s.push(char::from_digit(nib as u32, 16).unwrap_or('0'));
            }
        }
    };
    put(p.bg);
    put(p.fg);
    for c in p.ansi {
        put(c);
    }
    s
}

/// The inverse of `palette_to_spec`. `None` on any deviation -- a wrong count,
/// a short or long field, a non-hex digit. Total on arbitrary input (a spec
/// arrives as argv, so a malformed one must fail, never panic); the caller
/// decides what a failure means, and both callers treat it as loud.
pub fn palette_from_spec(s: &str) -> Option<Palette> {
    let mut vals = [0u32; 18];
    let mut n = 0usize;
    for field in s.split(',') {
        if n == 18 || field.len() != 6 {
            return None;
        }
        let mut v = 0u32;
        for ch in field.chars() {
            v = (v << 4) | ch.to_digit(16)?;
        }
        vals[n] = 0xFF00_0000 | v;
        n += 1;
    }
    if n != 18 {
        return None;
    }
    let mut ansi = [0u32; 16];
    ansi.copy_from_slice(&vals[2..]);
    Some(Palette {
        bg: vals[0],
        fg: vals[1],
        ansi,
    })
}

/// The OSC body cap for every selector but Beacon's: a title, a cwd
/// report, an aurora setting -- a short string each (the consumer caps a
/// retained title at the same 256).
pub const OSC_MAX: usize = 256;
/// The OSC body cap once the selector reads `1936;` (a Beacon frame): the
/// frame maximum Beacon's own parser accepts (`beacon::wire::FRAME_MAX`,
/// pinned equal by a halcyond test -- vt has no dependency to name it). At
/// the title cap a `mark k=cmd` of a long command line or an `obj` with a
/// long ref was discarded at the terminator, so a tile's transcript never
/// saw it while the console path (its own scanner) did.
pub const OSC_BEACON_MAX: usize = 2048;

/// The body cap for what is accumulating: Beacon's from the moment the
/// selector is complete, the short one otherwise (and until then -- five
/// bytes is inside both).
#[inline]
fn osc_body_cap(buf: &[u8]) -> usize {
    if buf.starts_with(b"1936;") {
        OSC_BEACON_MAX
    } else {
        OSC_MAX
    }
}

pub const ATTR_REVERSE: u8 = 1 << 0;
pub const ATTR_UNDERLINE: u8 = 1 << 1;
pub const ATTR_BOLD: u8 = 1 << 2;
pub const ATTR_ITALIC: u8 = 1 << 3;
pub const ATTR_DIM: u8 = 1 << 4;
pub const ATTR_BLINK: u8 = 1 << 5;
pub const ATTR_STRIKE: u8 = 1 << 6;

/// Cell geometry, not an SGR pen attr: the parser sets it on the LEFT half of
/// a double-width glyph so a consumer draws it two cells wide and skips the
/// next (blank) continuation cell. It lives above the SGR pen bits (which the
/// SgrPen owns, 0..=6) so the pen never sets it. On a space, which is never
/// wide, it marks the cell at a row's end that such a glyph did not fit and
/// so left over (`Cell::left_over`).
pub const ATTR_WIDE: u8 = 1 << 7;

// Cell display width (a wcwidth over Unicode scalars -- the parser decodes
// UTF-8 before put_char, so this sees full code points). 0 = combining /
// zero-width, 2 = East Asian Wide/Fullwidth + emoji, else 1. A hostile-input
// surface: total over every char, never panics. Ranges follow Markus Kuhn's
// reference wcwidth (the de-facto terminal standard) plus the supplementary
// emoji planes; obscure combining marks outside the table fall back to width 1
// -- a minor rendering imperfection, never a misaccounting of the common case.
fn in_ranges(cp: u32, table: &[(u32, u32)]) -> bool {
    let (mut lo, mut hi) = (0usize, table.len());
    while lo < hi {
        let mid = (lo + hi) / 2;
        let (a, b) = table[mid];
        if cp < a {
            hi = mid;
        } else if cp > b {
            lo = mid + 1;
        } else {
            return true;
        }
    }
    false
}

fn is_wide(cp: u32) -> bool {
    cp >= 0x1100
        && (cp <= 0x115F // Hangul Jamo (leading)
            || cp == 0x2329
            || cp == 0x232A
            || ((0x2E80..=0xA4CF).contains(&cp) && cp != 0x303F) // CJK radicals..Yi
            || (0xAC00..=0xD7A3).contains(&cp) // Hangul Syllables
            || (0xF900..=0xFAFF).contains(&cp) // CJK Compat Ideographs
            || (0xFE10..=0xFE19).contains(&cp) // Vertical forms
            || (0xFE30..=0xFE6F).contains(&cp) // CJK Compat Forms
            || (0xFF00..=0xFF60).contains(&cp) // Fullwidth forms
            || (0xFFE0..=0xFFE6).contains(&cp) // Fullwidth signs
            || (0x1F300..=0x1FAFF).contains(&cp) // emoji pictographs
            || (0x20000..=0x3FFFD).contains(&cp)) // CJK Ext B..G
}

/// Whether `c` is a mark that is drawn over the letter before it, and has no cell of its own.
pub fn is_combining(c: char) -> bool {
    in_ranges(c as u32, COMBINING)
}

/// Whether cell `i` of a line has no character of its own: the second column
/// of a double-width glyph, or the one such a glyph left over.
pub fn no_text(line: &[Cell], i: usize) -> bool {
    let wide = |c: &Cell| c.attrs & ATTR_WIDE != 0 && !c.left_over();
    line[i].left_over() || line[i].ch == ' ' && i > 0 && wide(&line[i - 1])
}

/// The one character that is `letter` with `mark` over it, where there is one. A cell
/// holds one character, so a mark without is lost.
pub fn composed(letter: char, mark: char) -> Option<char> {
    compose::compose(letter, mark)
}

pub fn char_width(c: char) -> usize {
    let cp = c as u32;
    if cp == 0 || is_combining(c) {
        return 0;
    }
    if is_wide(cp) {
        return 2;
    }
    1
}

/// The cells that `s` takes, for whoever puts something behind it in a column.
pub fn str_width(s: &str) -> usize {
    s.chars().map(char_width).sum()
}

// Sorted, non-overlapping inclusive nonspacing-mark ranges (Kuhn's combining
// table, BMP-complete + the high-value supplementary marks + variation
// selectors). The sort/non-overlap invariant that in_ranges' binary search
// relies on is asserted by combining_table_is_sorted.
const COMBINING: &[(u32, u32)] = &[
    (0x0300, 0x036F),
    (0x0483, 0x0489),
    (0x0591, 0x05BD),
    (0x05BF, 0x05BF),
    (0x05C1, 0x05C2),
    (0x05C4, 0x05C5),
    (0x05C7, 0x05C7),
    (0x0610, 0x061A),
    (0x064B, 0x065F),
    (0x0670, 0x0670),
    (0x06D6, 0x06DC),
    (0x06DF, 0x06E4),
    (0x06E7, 0x06E8),
    (0x06EA, 0x06ED),
    (0x0711, 0x0711),
    (0x0730, 0x074A),
    (0x07A6, 0x07B0),
    (0x07EB, 0x07F3),
    (0x0816, 0x0819),
    (0x081B, 0x0823),
    (0x0825, 0x0827),
    (0x0829, 0x082D),
    (0x0859, 0x085B),
    (0x08E3, 0x0902),
    (0x093A, 0x093A),
    (0x093C, 0x093C),
    (0x0941, 0x0948),
    (0x094D, 0x094D),
    (0x0951, 0x0957),
    (0x0962, 0x0963),
    (0x0981, 0x0981),
    (0x09BC, 0x09BC),
    (0x09C1, 0x09C4),
    (0x09CD, 0x09CD),
    (0x09E2, 0x09E3),
    (0x0A01, 0x0A02),
    (0x0A3C, 0x0A3C),
    (0x0A41, 0x0A42),
    (0x0A47, 0x0A48),
    (0x0A4B, 0x0A4D),
    (0x0A70, 0x0A71),
    (0x0A75, 0x0A75),
    (0x0A81, 0x0A82),
    (0x0ABC, 0x0ABC),
    (0x0AC1, 0x0AC5),
    (0x0AC7, 0x0AC8),
    (0x0ACD, 0x0ACD),
    (0x0AE2, 0x0AE3),
    (0x0B01, 0x0B01),
    (0x0B3C, 0x0B3C),
    (0x0B3F, 0x0B3F),
    (0x0B41, 0x0B44),
    (0x0B4D, 0x0B4D),
    (0x0B56, 0x0B56),
    (0x0B62, 0x0B63),
    (0x0B82, 0x0B82),
    (0x0BC0, 0x0BC0),
    (0x0BCD, 0x0BCD),
    (0x0C00, 0x0C00),
    (0x0C3E, 0x0C40),
    (0x0C46, 0x0C48),
    (0x0C4A, 0x0C4D),
    (0x0C55, 0x0C56),
    (0x0C62, 0x0C63),
    (0x0C81, 0x0C81),
    (0x0CBC, 0x0CBC),
    (0x0CBF, 0x0CBF),
    (0x0CC6, 0x0CC6),
    (0x0CCC, 0x0CCD),
    (0x0CE2, 0x0CE3),
    (0x0D01, 0x0D01),
    (0x0D41, 0x0D44),
    (0x0D4D, 0x0D4D),
    (0x0D62, 0x0D63),
    (0x0DCA, 0x0DCA),
    (0x0DD2, 0x0DD4),
    (0x0DD6, 0x0DD6),
    (0x0E31, 0x0E31),
    (0x0E34, 0x0E3A),
    (0x0E47, 0x0E4E),
    (0x0EB1, 0x0EB1),
    (0x0EB4, 0x0EB9),
    (0x0EBB, 0x0EBC),
    (0x0EC8, 0x0ECD),
    (0x0F18, 0x0F19),
    (0x0F35, 0x0F35),
    (0x0F37, 0x0F37),
    (0x0F39, 0x0F39),
    (0x0F71, 0x0F7E),
    (0x0F80, 0x0F84),
    (0x0F86, 0x0F87),
    (0x0F8D, 0x0F97),
    (0x0F99, 0x0FBC),
    (0x0FC6, 0x0FC6),
    (0x102D, 0x1030),
    (0x1032, 0x1037),
    (0x1039, 0x103A),
    (0x103D, 0x103E),
    (0x1058, 0x1059),
    (0x105E, 0x1060),
    (0x1071, 0x1074),
    (0x1082, 0x1082),
    (0x1085, 0x1086),
    (0x108D, 0x108D),
    (0x109D, 0x109D),
    (0x1160, 0x11FF), // Hangul vowels and finals, which join the leading consonant
    (0x135D, 0x135F),
    (0x1712, 0x1714),
    (0x1732, 0x1734),
    (0x1752, 0x1753),
    (0x1772, 0x1773),
    (0x17B4, 0x17B5),
    (0x17B7, 0x17BD),
    (0x17C6, 0x17C6),
    (0x17C9, 0x17D3),
    (0x17DD, 0x17DD),
    (0x180B, 0x180D),
    (0x1885, 0x1886),
    (0x18A9, 0x18A9),
    (0x1920, 0x1922),
    (0x1927, 0x1928),
    (0x1932, 0x1932),
    (0x1939, 0x193B),
    (0x1A17, 0x1A18),
    (0x1A1B, 0x1A1B),
    (0x1A56, 0x1A56),
    (0x1A58, 0x1A5E),
    (0x1A60, 0x1A60),
    (0x1A62, 0x1A62),
    (0x1A65, 0x1A6C),
    (0x1A73, 0x1A7C),
    (0x1A7F, 0x1A7F),
    (0x1AB0, 0x1ABE),
    (0x1B00, 0x1B03),
    (0x1B34, 0x1B34),
    (0x1B36, 0x1B3A),
    (0x1B3C, 0x1B3C),
    (0x1B42, 0x1B42),
    (0x1B6B, 0x1B73),
    (0x1B80, 0x1B81),
    (0x1BA2, 0x1BA5),
    (0x1BA8, 0x1BA9),
    (0x1BAB, 0x1BAD),
    (0x1BE6, 0x1BE6),
    (0x1BE8, 0x1BE9),
    (0x1BED, 0x1BED),
    (0x1BEF, 0x1BF1),
    (0x1C2C, 0x1C33),
    (0x1C36, 0x1C37),
    (0x1CD0, 0x1CD2),
    (0x1CD4, 0x1CE0),
    (0x1CE2, 0x1CE8),
    (0x1CED, 0x1CED),
    (0x1CF4, 0x1CF4),
    (0x1CF8, 0x1CF9),
    (0x1DC0, 0x1DFF),
    (0x20D0, 0x20F0),
    (0x2CEF, 0x2CF1),
    (0x2D7F, 0x2D7F),
    (0x2DE0, 0x2DFF),
    (0x302A, 0x302D),
    (0x3099, 0x309A),
    (0xA66F, 0xA672),
    (0xA674, 0xA67D),
    (0xA69E, 0xA69F),
    (0xA6F0, 0xA6F1),
    (0xA802, 0xA802),
    (0xA806, 0xA806),
    (0xA80B, 0xA80B),
    (0xA825, 0xA826),
    (0xA8C4, 0xA8C5),
    (0xA8E0, 0xA8F1),
    (0xA926, 0xA92D),
    (0xA947, 0xA951),
    (0xA980, 0xA982),
    (0xA9B3, 0xA9B3),
    (0xA9B6, 0xA9B9),
    (0xA9BC, 0xA9BC),
    (0xAA29, 0xAA2E),
    (0xAA31, 0xAA32),
    (0xAA35, 0xAA36),
    (0xAA43, 0xAA43),
    (0xAA4C, 0xAA4C),
    (0xAAB0, 0xAAB0),
    (0xAAB2, 0xAAB4),
    (0xAAB7, 0xAAB8),
    (0xAABE, 0xAABF),
    (0xAAC1, 0xAAC1),
    (0xAAEC, 0xAAED),
    (0xAAF6, 0xAAF6),
    (0xABE5, 0xABE5),
    (0xABE8, 0xABE8),
    (0xABED, 0xABED),
    (0xFB1E, 0xFB1E),
    (0xFE00, 0xFE0F),
    (0xFE20, 0xFE2F),
    (0x101FD, 0x101FD),
    (0x102E0, 0x102E0),
    (0x10376, 0x1037A),
    (0x10A01, 0x10A03),
    (0x10A05, 0x10A06),
    (0x10A0C, 0x10A0F),
    (0x10A38, 0x10A3A),
    (0x10A3F, 0x10A3F),
    (0x10AE5, 0x10AE6),
    (0x11001, 0x11001),
    (0x11038, 0x11046),
    (0x1107F, 0x11081),
    (0x110B3, 0x110B6),
    (0x110B9, 0x110BA),
    (0x11100, 0x11102),
    (0x11127, 0x1112B),
    (0x1112D, 0x11134),
    (0x11173, 0x11173),
    (0x11180, 0x11181),
    (0x111B6, 0x111BE),
    (0x116AB, 0x116AB),
    (0x116AD, 0x116AD),
    (0x116B0, 0x116B5),
    (0x116B7, 0x116B7),
    (0x16AF0, 0x16AF4),
    (0x16B30, 0x16B36),
    (0x16F8F, 0x16F92),
    (0x1D167, 0x1D169),
    (0x1D17B, 0x1D182),
    (0x1D185, 0x1D18B),
    (0x1D1AA, 0x1D1AD),
    (0x1D242, 0x1D244),
    (0x1DA00, 0x1DA36),
    (0x1DA3B, 0x1DA6C),
    (0x1DA75, 0x1DA75),
    (0x1DA84, 0x1DA84),
    (0x1DA9B, 0x1DA9F),
    (0x1DAA1, 0x1DAAF),
    (0xE0100, 0xE01EF),
];

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Cell {
    pub ch: char,
    pub fg: u32,
    pub bg: u32,
    pub attrs: u8,
    /// H-4d: the serial of the last Beacon frame (OSC 1936) the parser
    /// forwarded before this cell was written -- 0 = none. A consumer that
    /// parses the forwarded frames in order maps the serial to the span
    /// state after that frame (obj / em / hdr), so a cell knows its
    /// presentation without the parser ever reading a Beacon body (R5:
    /// one parser, in the consumer). Blanks (erase / scroll fill) carry 0.
    pub span: u32,
}

impl Cell {
    fn blank(fg: u32, bg: u32) -> Cell {
        Cell {
            ch: ' ',
            fg,
            bg,
            attrs: 0,
            span: 0,
        }
    }

    fn as_left_over(self, span: u32) -> Cell {
        Cell { attrs: ATTR_WIDE, span, ..self }
    }

    /// The cell at a row's end that a double-width glyph did not fit. It
    /// shows as a blank and is no text: nobody printed a space there.
    pub fn left_over(&self) -> bool {
        self.ch == ' ' && self.attrs & ATTR_WIDE != 0
    }
}

/// A boundary event emitted DURING feed, in VT-stream order, when the parser
/// is in event-capture mode (`set_capture_events(true)`; off by default so the
/// console renderer sees byte-identical behavior). The kaua-term (KT-1) drains
/// these via `feed_until` to build the ordered seam record stream: a boundary
/// delimits a Beacon zone, so a consumer flushes its pending cell-diff at each
/// one. When capture is OFF the parser pushes nothing and the enum is inert.
#[derive(Clone, Debug, PartialEq)]
pub enum Boundary {
    /// A normal-mode, full-screen (top margin at row 0) scroll pushed this row
    /// off the top of the screen -> the transcript. Carries the row's cells as
    /// they were before the scroll, AND the row's soft-wrap flag: true iff the
    /// row ended by AUTOWRAP (its content continues into what is now the top
    /// row), so a consumer can rejoin a soft-wrapped logical line. A DECSTBM
    /// region scroll (top margin != 0) discards its top line like xterm and
    /// emits nothing.
    Scroll(Vec<Cell>, bool),
    /// BEL (0x07) in ground state.
    Bell,
    /// The NORMAL screen was cleared: ED 2 or ED 3 (one arm; DECSED is ED
    /// here, no cell being protected) or RIS -- never ED 0 or ED 1, whatever
    /// they cover. The rows it erased through the last one with text were
    /// pushed first as `Scroll`s (the erased screen moves into the consumer's
    /// history, HALCYON 14.13), so this arrives after them and after the
    /// blank. Never on the alt screen.
    ScreenErased,
    /// Row 0 of the NORMAL screen stopped continuing the row that scrolled
    /// off above it (it restarted as a line of its own). Pushed on that edge
    /// only, so the consumer ends the fragment it holds before the next row
    /// leaves -- two rows coalesced into one scroll would otherwise glue.
    TopRestart,
    /// DEC private mode 2026, synchronized output, changed: true when the
    /// program opened a frame (`CSI ? 2026 h`), false when it closed one
    /// (`CSI ? 2026 l`, or a RIS). Pushed on a CHANGE only, so a repeated set
    /// opens nothing new; the consumer shows the frame once it closes.
    Sync(bool),
    /// A non-7770 OSC terminated: the raw payload bytes between the OSC
    /// introducer and the terminator (e.g. `b"0;title"` or `b"1936;v1;..."`).
    /// The consumer routes by the leading numeric code; vt stays agnostic of
    /// title/Beacon semantics. The 7770 aurora-config channel is consumed
    /// in-parser (settings_req) and never surfaces here. `serial` is the
    /// span serial this frame advanced to (a Beacon frame, code 1936) or 0
    /// (any other OSC): the cells written after it carry that serial
    /// (`Cell.span`), so the consumer maps them to the span state after
    /// feeding THIS frame.
    Osc { serial: u32, body: Vec<u8> },
    /// Entered the alt screen. Carries the OUTGOING main buffer AND its cursor
    /// `(cx, cy)` (the swap has already happened, so `cells` is the fresh blank
    /// alt and the live cursor is homed) -- the consumer flushes the main's
    /// final diff with THIS cursor (so a later alt-leave restores it correctly),
    /// emits the mode switch, then resets its shadow to the now-blank alt.
    AltEnter(Vec<Cell>, (usize, usize)),
    /// Left the alt screen. Carries the RESTORED main screen as it stood at
    /// the leave -- cells, soft-wrap flags, cursor `(cx, cy)` and top flag --
    /// because the byte that left can go on to change them (RIS leaves, then
    /// erases). The alt live grid is discarded; the consumer resets its
    /// shadow to this and resumes normal-mode diffing.
    AltLeave {
        cells: Vec<Cell>,
        wrapped: Vec<bool>,
        cursor: (usize, usize),
        top_continues: bool,
    },
}

/// The main screen re-cut at a new geometry: what `reflow` returns.
#[derive(Clone, Debug, PartialEq)]
pub struct Reflowed {
    /// `ncols * nrows`, row-major.
    pub cells: Vec<Cell>,
    /// Per row: true iff the row is a non-final row of a logical line (it
    /// is full and its line continues on the next row).
    pub wrapped: Vec<bool>,
    /// `(cx, cy)`; `cx == ncols` is the deferred-wrap state (the cursor past
    /// the last column of a row it filled exactly).
    pub cursor: (usize, usize),
    /// The rows the cursor anchor pushed off the top, in screen order, each
    /// `ncols` cells with its wrap flag -- history for a consumer that keeps
    /// one, exactly like a scroll's.
    pub scrolled: Vec<(Vec<Cell>, bool)>,
    /// Whether the (off-screen) row above row 0 continues into row 0.
    pub top_continues: bool,
}

/// Re-cut the main screen at `ncols` x `nrows`, preserving every cell of
/// every logical line. A soft-wrapped grid row is half of ONE logical line
/// that the grid broke at `cols` (`wrapped[y]`), so a column change must
/// re-wrap the line at the new width -- cropping a row and keeping its
/// wrap flag hands a consumer that rejoins rows a line with its middle cut
/// out. A hard-wrapped row (an explicit LF) stays a line of its own. The
/// result is what writing each line's cells through `put_char` at the new
/// width would leave: rows fill to `ncols`, a double-width glyph moves
/// whole to the next row (the cell it leaves over is marked, so the next
/// width drops it: `Cell::left_over`), a final row's trailing
/// never-written padding is dropped and re-padded. The cursor keeps its
/// logical cell (the deferred-wrap state included; a cursor parked on a
/// final row's padding keeps its distance past the content, clamped to
/// the row). Cursor-anchored like a scroll: when the re-cut content no
/// longer fits, the window slides down just enough to keep the cursor's
/// line to its end, which lies below the cursor after a carriage return or
/// in a command line under edit, but never past the cursor's own row. The
/// rows it slides past are returned as `scrolled` (a consumer's history);
/// rows below the window are dropped.
/// No history reflow -- the consumer's transcript owns history and
/// re-wraps it itself. Shared by `Vt::resize` and halcyond's grid mirror,
/// which must agree with the producer cell for cell.
#[allow(clippy::too_many_arguments)]
pub fn reflow(
    cells: &[Cell],
    wrapped: &[bool],
    cols: usize,
    rows: usize,
    cursor: (usize, usize),
    top_continues: bool,
    ncols: usize,
    nrows: usize,
    blank: Cell,
) -> Reflowed {
    let (mut to, mut flags, mut scrolled) = (Vec::new(), Vec::new(), Vec::new());
    let old = Grid { cells, wrapped, cols, rows };
    let (cursor, top_continues) =
        old.reflow_to(cursor, top_continues, (ncols, nrows), blank, &mut to, &mut flags, &mut |row, w| scrolled.push((row.to_vec(), w)));
    Reflowed { cells: to, wrapped: flags, cursor, scrolled, top_continues }
}

/// Where `Grid::recut` lays its rows, from the first to the last.
trait Rows {
    fn cell(&mut self, row: usize, col: usize, c: Cell);
    /// `row` is whole; `wrapped`: its line goes on in the next.
    fn end(&mut self, row: usize, wrapped: bool);
}

/// Nowhere: how many rows there are, and where the cursor comes to lie.
impl Rows for () {
    fn cell(&mut self, _: usize, _: usize, _: Cell) {}
    fn end(&mut self, _: usize, _: bool) {}
}

/// The rows from `first` on, as many as `flags` has; those before it go to `gone`, which reads them out of
/// the window's own first row, for nothing else is in it yet.
struct Window<'a> {
    cells: &'a mut [Cell],
    flags: &'a mut [bool],
    cols: usize,
    first: usize,
    last_gone: bool,
    gone: &'a mut dyn FnMut(&[Cell], bool),
}

impl Rows for Window<'_> {
    fn cell(&mut self, row: usize, col: usize, c: Cell) {
        let at = row.saturating_sub(self.first);
        if at < self.flags.len() {
            self.cells[at * self.cols + col] = c;
        }
    }
    fn end(&mut self, row: usize, wrapped: bool) {
        if row < self.first {
            (self.gone)(&self.cells[..self.cols], wrapped);
            self.last_gone = wrapped;
        } else if row - self.first < self.flags.len() {
            self.flags[row - self.first] = wrapped;
        }
    }
}

/// A screen to be cut anew.
struct Grid<'a> {
    cells: &'a [Cell],
    wrapped: &'a [bool],
    cols: usize,
    rows: usize,
}

impl Grid<'_> {
    /// `reflow` into `to` and `flags`: they need no memory where their capacity is enough, and nothing else does.
    /// The new cursor and top flag.
    #[allow(clippy::too_many_arguments)]
    fn reflow_to(
        &self,
        cursor: (usize, usize),
        top_continues: bool,
        (ncols, nrows): (usize, usize),
        blank: Cell,
        to: &mut Vec<Cell>,
        flags: &mut Vec<bool>,
        gone: &mut dyn FnMut(&[Cell], bool),
    ) -> ((usize, usize), bool) {
        debug_assert!(ncols >= 1 && nrows >= 1, "a grid has at least one cell");
        refill(to, ncols * nrows, blank);
        refill(flags, nrows, false);
        let ((row, col), end) = self.recut(cursor, ncols, blank, &mut ());
        let first = (end + 1).saturating_sub(nrows).min(row);
        let mut w = Window { cells: to, flags, cols: ncols, first, last_gone: top_continues, gone };
        self.recut(cursor, ncols, blank, &mut w);
        ((col, row - first), w.last_gone)
    }

    /// Every logical line cut at `ncols`: the row and column where the cursor comes to lie, and the last row of
    /// its line.
    fn recut(&self, (cx, cy): (usize, usize), ncols: usize, blank: Cell, to: &mut impl Rows) -> ((usize, usize), usize) {
        let (cols, rows) = (self.cols, self.rows);
        // Never-written padding: a blank in the default ink with no pen and no
        // span (a typed space in a tagged tile carries its serial; an SGR bg
        // alone does not make a cell content).
        let is_pad = |c: &Cell| c.ch == ' ' && c.attrs == 0 && c.span == 0 && c.fg == blank.fg;
        // A wide glyph's continuation half: the blank put_char writes after it.
        let is_cont = |c: &Cell| c.ch == ' ';
        let (mut row, mut cur, mut end) = (0, (0, 0), 0);
        let mut r = 0;
        while r < rows {
            let mut r_end = r;
            while r_end + 1 < rows && self.wrapped.get(r_end).copied().unwrap_or(false) {
                r_end += 1;
            }
            let line = &self.cells[r * cols..(r_end + 1) * cols];
            let cur_o = (cy >= r && cy <= r_end).then(|| (cy - r) * cols + cx);
            // Only the final row carries padding: a wrapped row filled to its
            // last column, or to the cell a wide glyph left over there.
            let mut len = line.len();
            while len > (r_end - r) * cols && is_pad(&line[len - 1]) && !no_text(line, len - 1) {
                len -= 1;
            }
            let (mut i, mut col) = (0, 0);
            while i < len {
                let c = line[i];
                if c.left_over() {
                    // The old width's. The new one leaves its own.
                    if cur_o == Some(i) {
                        cur = (row, col);
                    }
                    i += 1;
                    continue;
                }
                let has_cont = i + 1 < len && is_cont(&line[i + 1]);
                let marked = c.attrs & ATTR_WIDE != 0;
                // One put into a single column was not marked, and gets its second
                // one here; one whose second column was written over does not.
                let w = if ncols >= 2 && if marked { has_cont } else { char_width(c.ch) == 2 } { 2 } else { 1 };
                if col + w > ncols {
                    (col..ncols).for_each(|k| to.cell(row, k, blank.as_left_over(c.span)));
                    to.end(row, true);
                    (row, col) = (row + 1, 0);
                }
                let read = if marked && has_cont { 2 } else { 1 };
                if let Some(o) = cur_o.filter(|o| (i..i + read).contains(o)) {
                    cur = (row, col + (o - i).min(w - 1));
                }
                let half = Cell { attrs: c.attrs & !ATTR_WIDE, ..c };
                let first = match w {
                    2 => Cell { attrs: c.attrs | ATTR_WIDE, ..c },
                    // A grid of one column has no wide glyph.
                    _ if ncols < 2 => half,
                    _ => c,
                };
                to.cell(row, col, first);
                if w == 2 {
                    to.cell(row, col + 1, if marked { line[i + 1] } else { Cell { ch: ' ', ..half } });
                }
                (i, col) = (i + read, col + w);
            }
            if let Some(o) = cur_o.filter(|&o| o >= len) {
                cur = (row, if o == len { col } else { (col + (o - len)).min(ncols - 1) });
            }
            (col..ncols).for_each(|c| to.cell(row, c, blank));
            to.end(row, false);
            if cur_o.is_some() {
                end = row;
            }
            row += 1;
            r = r_end + 1;
        }
        (cur, end)
    }
}

/// `n` times `x` in `v`, in the memory it has where that is enough.
fn refill<T: Clone>(v: &mut Vec<T>, n: usize, x: T) {
    v.clear();
    v.resize(n, x);
}

/// The alt screen at a new geometry: a top-left crop shifted down by
/// `shift` rows (the cursor anchor when it is the active screen, 0 when it
/// is not). A fullscreen TUI repaints itself on its own `tty:winch`, so
/// nothing of it is worth re-cutting.
#[allow(clippy::too_many_arguments)]
fn crop(
    cells: &[Cell],
    wrapped: &[bool],
    cols: usize,
    rows: usize,
    shift: usize,
    ncols: usize,
    nrows: usize,
    blank: Cell,
    out: &mut Vec<Cell>,
    out_wrapped: &mut Vec<bool>,
) {
    let ccols = cols.min(ncols);
    refill(out, ncols * nrows, blank);
    refill(out_wrapped, nrows, false);
    for r in 0..nrows {
        let or = r + shift;
        if or >= rows {
            break;
        }
        out_wrapped[r] = wrapped.get(or).copied().unwrap_or(false);
        out[r * ncols..r * ncols + ccols].copy_from_slice(&cells[or * cols..or * cols + ccols]);
    }
}

/// The SGR pen: the fg/bg/attrs state one `CSI ... m` sequence mutates.
/// Extracted from the grid interpreter at H-2a+1 so halcyond's transcript
/// drives the SAME machinery per block (HALCYON.md §13.4(b) -- one SGR
/// implementation, two consumers; the grid's `sgr()` is now a thin shim
/// over this). Behavior notes that are load-bearing and easy to lose:
/// BOLD promotes a base-tier ANSI FG to the bright tier at application
/// time (so `1;31` and `31;1` differ exactly as before); bg never
/// promotes; truecolor passes through untouched; an empty parameter list
/// is the full reset (`CSI m`).
#[derive(Clone, Copy)]
pub struct SgrPen {
    pub fg: u32,
    pub bg: u32,
    pub attrs: u8,
}

impl SgrPen {
    pub fn new(pal: &Palette) -> SgrPen {
        SgrPen {
            fg: pal.fg,
            bg: pal.bg,
            attrs: 0,
        }
    }

    /// Apply one SGR parameter list (the numbers between `CSI` and `m`).
    pub fn apply(&mut self, pal: &Palette, params: &[u32]) {
        if params.is_empty() {
            self.fg = pal.fg;
            self.bg = pal.bg;
            self.attrs = 0;
            return;
        }
        let mut i = 0;
        while i < params.len() {
            let v = params[i];
            match v {
                0 => {
                    self.fg = pal.fg;
                    self.bg = pal.bg;
                    self.attrs = 0;
                }
                1 => self.attrs |= ATTR_BOLD,
                2 => self.attrs |= ATTR_DIM,
                3 => self.attrs |= ATTR_ITALIC,
                4 => self.attrs |= ATTR_UNDERLINE,
                5 | 6 => self.attrs |= ATTR_BLINK, // 6 (rapid) folded into blink
                7 => self.attrs |= ATTR_REVERSE,
                9 => self.attrs |= ATTR_STRIKE,
                22 => self.attrs &= !(ATTR_BOLD | ATTR_DIM), // 22 clears both
                23 => self.attrs &= !ATTR_ITALIC,
                24 => self.attrs &= !ATTR_UNDERLINE,
                25 => self.attrs &= !ATTR_BLINK,
                27 => self.attrs &= !ATTR_REVERSE,
                29 => self.attrs &= !ATTR_STRIKE,
                30..=37 => self.fg = self.ansi_fg(pal, (v - 30) as usize),
                39 => self.fg = pal.fg,
                40..=47 => self.bg = pal.ansi[(v - 40) as usize],
                49 => self.bg = pal.bg,
                90..=97 => self.fg = pal.ansi[(v - 90 + 8) as usize],
                100..=107 => self.bg = pal.ansi[(v - 100 + 8) as usize],
                38 | 48 => {
                    let (color, used) = extended_color(pal, params, i);
                    if let Some(c) = color {
                        if v == 38 {
                            self.fg = c;
                        } else {
                            self.bg = c;
                        }
                    }
                    i += used;
                }
                _ => {}
            }
            i += 1;
        }
    }

    fn ansi_fg(&self, pal: &Palette, idx: usize) -> u32 {
        // BOLD promotes the base tier to the bright tier (the classic
        // bold-as-bright terminal convention; we bake one weight).
        if self.attrs & ATTR_BOLD != 0 {
            pal.ansi[idx + 8]
        } else {
            pal.ansi[idx]
        }
    }
}

/// SGR 38/48 extended color at params[i]: `;2;r;g;b` or `;5;n`.
/// Returns (color, extra params consumed).
fn extended_color(pal: &Palette, params: &[u32], i: usize) -> (Option<u32>, usize) {
    if i + 1 >= params.len() {
        return (None, 0);
    }
    match params[i + 1] {
        2 => {
            if i + 4 < params.len() {
                let r = params[i + 2].min(255);
                let g = params[i + 3].min(255);
                let b = params[i + 4].min(255);
                (Some(0xFF00_0000 | (r << 16) | (g << 8) | b), 4)
            } else {
                (None, params.len() - i - 1)
            }
        }
        5 => {
            if i + 2 < params.len() {
                (Some(xterm256(pal, params[i + 2] as u8)), 2)
            } else {
                (None, 1)
            }
        }
        _ => (None, 1),
    }
}

enum State {
    Ground,
    Esc,
    EscCharset, // ESC ( / ESC ) -- swallow one designator byte
    Csi,
    Osc,
    OscEsc, // saw ESC inside OSC (ST = ESC \)
}

const MAX_PARAMS: usize = 16;

// Append `n` in decimal (the CPR reply formatter; no core::fmt in the byte
// machine's hot path).
fn push_dec(out: &mut Vec<u8>, n: usize) {
    let mut buf = [0u8; 20]; // max usize decimal digits
    let mut i = buf.len();
    let mut v = n.max(1); // rows/cols are 1-based and nonzero
    while v > 0 {
        i -= 1;
        buf[i] = b'0' + (v % 10) as u8;
        v /= 10;
    }
    out.extend_from_slice(&buf[i..]);
}

// Append `n` in decimal, zero included (DECRQM's mode number).
fn push_u32(out: &mut Vec<u8>, n: u32) {
    let mut buf = [0u8; 10];
    let mut i = buf.len();
    let mut v = n;
    loop {
        i -= 1;
        buf[i] = b'0' + (v % 10) as u8;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    out.extend_from_slice(&buf[i..]);
}

/// How long a renderer may hold a synchronized frame's paint (HALCYON 14.3).
pub const SYNC_HOLD_NS: u64 = 150_000_000;

/// A renderer's hold on one surface's paint while a program's synchronized
/// frame (DEC mode 2026) is open. The bound runs from the first paint it
/// defers and survives a close and a reopen, so no due paint waits longer
/// than `SYNC_HOLD_NS`. A timeout abandons the frame, and a clock that reads
/// 0 (`monotonic_ns` failing soft) or runs backwards never holds.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct FrameHold {
    open: bool,
    // When the oldest paint not yet shown was first deferred; 0 = none.
    since: u64,
    held: u32,
    expired: bool,
    // The hold ended while the frame was open, before its program closed it.
    cut: bool,
}

/// What `FrameHold::painted` reports about the paint just made.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Held {
    /// It had not been held.
    No,
    /// It had been held this many times, until the program closed its frame:
    /// the paint shows the frame whole.
    UntilClose(u32),
    /// It had been held this many times, and the frame was still open when
    /// the paint was made: the surface was reconfigured, the program ended,
    /// or the paint did not wait for the close.
    Cut(u32),
    /// It had been held this many times, until the bound ran out and the
    /// frame was abandoned.
    UntilTimeout(u32),
}

impl FrameHold {
    /// The program opened a frame. Reopening moves no deadline.
    pub fn open(&mut self) {
        self.open = true;
    }

    /// The program closed its frame.
    pub fn close(&mut self) {
        self.open = false;
    }

    /// The hold ends without the frame's close: the surface was reconfigured
    /// or the program ended.
    pub fn cut(&mut self) {
        self.cut |= self.open;
        self.open = false;
    }

    /// Whether the paint due at `now` waits for the frame to close.
    pub fn holds(&mut self, now: u64) -> bool {
        if !self.open || now == 0 {
            return false;
        }
        if self.since == 0 {
            self.since = now;
        }
        if now < self.since || now - self.since >= SYNC_HOLD_NS {
            self.open = false;
            self.expired = true;
            return false;
        }
        self.held = self.held.saturating_add(1);
        true
    }

    /// A paint is being held: `holds` deferred one and the frame is open.
    /// The renderer waits for input or `due_ms` then, never spins.
    pub fn waiting(&self) -> bool {
        self.open && self.since != 0
    }

    /// The surface was painted; the next paint deferred starts a new bound.
    /// Only a frame its program closed is reported shown whole.
    pub fn painted(&mut self) -> Held {
        let held = match self.held {
            0 => Held::No,
            n if self.expired => Held::UntilTimeout(n),
            n if self.cut || self.open => Held::Cut(n),
            n => Held::UntilClose(n),
        };
        self.since = 0;
        self.held = 0;
        self.expired = false;
        self.cut = false;
        held
    }

    /// Milliseconds until a held paint is due whatever the frame does,
    /// rounded up so a wakeup never lands before the deadline; None while
    /// nothing is held.
    pub fn due_ms(&self, now: u64) -> Option<i32> {
        if !self.waiting() {
            return None;
        }
        if now == 0 || now < self.since {
            return Some(0);
        }
        let left = self.since.saturating_add(SYNC_HOLD_NS).saturating_sub(now);
        Some(left.div_ceil(1_000_000) as i32)
    }
}

pub struct Vt {
    pub cols: usize,
    pub rows: usize,
    pub pal: Palette, // the live theme (set_theme remaps; main reads pal.bg for fills)
    pub cells: Vec<Cell>,
    alt_cells: Vec<Cell>, // the inactive buffer (alt-screen swap)
    pub on_alt: bool,
    pub cx: usize,
    pub cy: usize,
    pub cursor_visible: bool,
    fg: u32,
    bg: u32,
    attrs: u8,
    /// H-4d: the current span serial (see `Cell.span`) + the counter.
    span: u32,
    span_serial: u32,
    /// The cell of the last character printed, as long as nothing has moved the
    /// cursor or changed the screen since: where a mark that follows belongs.
    last: Option<usize>,
    state: State,
    params: [u32; MAX_PARAMS],
    nparams: usize,
    cur_param: u32,
    param_seen: bool,
    // The CSI's private marker (`?` `<` `=` `>`; 0 = none) and its one
    // intermediate byte (0 = none, 0xFF = more than one). A marked or
    // intermediate sequence reaches only a handler that expects its marks:
    // `CSI ? u` is not `CSI u`, and `CSI > c` never prints its `c`.
    csi_marker: u8,
    csi_inter: u8,
    // A malformed sequence (a marker after a parameter, a parameter after an
    // intermediate): consumed through its final byte, then ignored whole.
    csi_bad: bool,
    // The showing screen's saved cursor (DECSC, CSI s). Each screen has its own, as
    // xterm's have: what a program saves on the alt screen must not become the place
    // the main screen's cursor returns to.
    saved: (usize, usize),
    // The main screen's cursor and autowrap while the alt screen shows (the implicit
    // DECSC of 1049); without meaning otherwise.
    main_saved: ((usize, usize), bool),
    // DECSTBM scroll region [scroll_top, scroll_bot], 0-based inclusive; default
    // full screen. LF at the bottom margin, RI at the top, and SU/SD scroll only
    // this band; xterm resets it to full on resize. aurora never sets DECSTBM, so
    // the full-screen default preserves its behavior (the shared-crate contract).
    scroll_top: usize,
    scroll_bot: usize,
    // DECOM (?6): when set, CUP/VPA rows are origin-relative + region-clamped
    // (see origin_row); default off (absolute). Relative moves (CUU/CUD/CUF/CUB)
    // are NOT confined to the band -- a full-DECOM refinement, deferred.
    origin: bool,
    // DECAWM (?7). Default SET (autowrap on -- the VT default). Kaua's
    // Terminal::enter emits ?7l so it can paint the bottom-right cell
    // scroll-free; ignoring it made every last-cell paint arm the deferred
    // wrap, and the next glyph run line-fed at the bottom row -- a full
    // screen SCROLL per status repaint, each leaving a stale modeline
    // behind (the nora artifact cascade, #37).
    wrap: bool,
    // DECAWM's slot in the DECSC/DECRC saved-cursor state (DEC STD-070:
    // ESC 7 saves position AND autowrap; ESC 8 restores both), which the
    // alt-screen switch (1049 = implicit DECSC on enter / DECRC on leave)
    // also carries -- so a TUI's ?7l inside the alt screen cannot leak a
    // wrap-off main screen (xterm parity; the G-5 F5 close). CSI s/u
    // (SCOSC) stays position-only, deliberately.
    saved_wrap: bool,
    // Bytes the terminal must ANSWER (CPR etc.). vt.rs stays a pure byte
    // machine: the main loop drains this into the consfeed fd, exactly a
    // real terminal answering on the keyboard wire. Kaua's size handshake
    // (SAVE + park-far + [6n + RESTORE) needs the reply or every Kaua app
    // falls back to 80x24 inside the real grid (#37).
    pub reply: Vec<u8>,
    // cfg-2b: the in-band settings channel (AURORA-CONFIG.md section 3.2) --
    // `OSC 7770;aurora;<key>;<value>` (BEL or ST terminated) lands here as a
    // `key value` line for the main loop to apply (the same grammar as the
    // config file, so config::parse serves both transports; a `reset` verb
    // re-seeds from the system file). SESSION-SCOPED by scripture: the main
    // loop never persists an OSC-applied setting. The xterm dynamic-colors
    // threat model applies (any console writer can emit it): cosmetic-only,
    // non-persistent, user-recoverable via F10 -- the channel must NEVER
    // gain a persisting or authority-bearing key. Bounded: payload cap 256,
    // queue cap 16 (drop beyond); a non-7770 OSC (titles) is swallowed as
    // before.
    pub settings_req: Vec<String>,
    osc_buf: Vec<u8>,
    osc_over: bool,
    // UTF-8 assembly (the prompt glyphs are multi-byte).
    utf_acc: u32,
    utf_rem: u8,
    pub dirty: Vec<bool>, // per-row damage
    // Per-row soft-wrap: wrapped[y] == true iff row y ended by AUTOWRAP (the
    // cursor hit the right margin and the next glyph wrapped to y+1), so a
    // consumer can rejoin y and y+1 into one logical line. Set ONLY in
    // `put_char` (never on an explicit LF/IND); cleared when a col-0 glyph
    // restarts the row, the row is blanked/erased, or the screen is erased from
    // the start of the row below it; mirrors `cells` on every
    // scroll / resize / IL / DL. `alt_wrapped` isolates the alt buffer so an
    // alt-screen autowrap never corrupts the main buffer's flags (and keeps
    // the vec length == rows across the alt swap).
    wrapped: Vec<bool>,
    alt_wrapped: Vec<bool>,
    // The MAIN screen's flag for the row above row 0: true iff the row that
    // last scrolled off the top ended by autowrap and row 0 still holds its
    // continuation -- `wrapped[-1]`, the one flag the per-row vector cannot
    // carry. Set by the full-screen scroll that pushes a wrapped row off;
    // cleared when row 0 restarts as a line of its own (a glyph at column
    // 0, an erase reaching its first cell, IL/DL at row 0, a scroll-down,
    // RIS); re-derived by a resize. A consumer holding the scrolled-off
    // fragment joins it to row 0 only while this is set, and finalizes it
    // the moment it clears. Alt-screen operations never touch it (the alt
    // has no history).
    top_continues: bool,
    // KT-1 event capture. Off by default: the console renderer (aurora) never
    // sets it, so the leaf handlers push nothing and every path is byte- and
    // allocation-identical to before. The kaua-term sets it and drains
    // `pending` via feed_until to build the ordered seam record stream.
    capture_events: bool,
    // Boundaries queued by the current byte, drained one per feed_until return.
    // A single byte can queue several (a bulk SU scroll pushes up to `rows`
    // rows off the top -- bounded by scroll_region_up's n.min(band)), but no
    // more rows than the screen has, and `EVENTS` beside them.
    pending: VecDeque<Due>,
    // The cells of the rows in `pending`, one after the other, and how many of them have been handed out.
    gone: Vec<Cell>,
    gone_at: usize,
    // What the last boundary with cells carried them in, once the consumer has given it back; a resize
    // cuts the screens anew into it and `spare_flags`.
    spare: Vec<Cell>,
    spare_flags: Vec<bool>,
    // KT-1.3 DECCKM (?1, application cursor keys), set by the app's OUTPUT stream
    // and read by the kaua-term's DOWN-channel key re-encoder to emit SS3 arrows
    // instead of CSI. It only steers key encoding, never the cell grid, so the
    // console renderer (which does not re-encode keys) ignores it. Application
    // keypad (DECKPAM/DECKPNM) is deferred with its keycodes -- the shared
    // KeyEvent model has no keypad keys yet, so there is nothing to re-encode.
    app_cursor: bool,
    // DEC private mode 2026, synchronized output: a program has opened a
    // frame and not yet closed it. The parser keeps applying everything as
    // usual; only the renderer waits (a consumer reads `sync_output`, or the
    // `Boundary::Sync` events under capture).
    sync: bool,
    // Frames opened so far, wrapping (see `sync_frames`).
    sync_frames: u32,
}

/// A boundary that waits for the consumer.
#[derive(Clone, Debug)]
enum Due {
    /// A `Scroll`: so many cells of `gone`, and the wrap flag.
    Row(usize, bool),
    Event(Boundary),
}

/// More than one byte queues beside rows: a reset on the alt screen leaves it, restarts the top, erases, and
/// closes a frame.
const EVENTS: usize = 8;

/// The memory of a terminal under capture, had before it needs it. With it neither output nor a resize
/// within its size asks for more than small blocks that are soon given back.
#[derive(Default)]
pub struct Room {
    screens: [Vec<Cell>; 4],
    flags: [Vec<bool>; 4],
    pending: VecDeque<Due>,
}

impl Room {
    /// For every size of at most `cells` cells in at most `rows` rows. None, and nothing is held, when the
    /// system refuses a part.
    pub fn take(cells: usize, rows: usize) -> Option<Room> {
        let mut room = Room::default();
        for v in &mut room.screens {
            v.try_reserve_exact(cells).ok()?;
        }
        for v in &mut room.flags {
            v.try_reserve_exact(rows).ok()?;
        }
        room.pending.try_reserve_exact(rows + EVENTS).ok()?;
        Some(room)
    }
}

impl Vt {
    pub fn new(cols: usize, rows: usize) -> Vt {
        Vt::with_palette(cols, rows, BONFIRE)
    }

    /// Like `new`, but the screen is born in `pal` (its default fg/bg + ANSI).
    /// A per-tile kaua-term uses this with the palette its HOST declared
    /// (`palette_from_spec` over `--palette`) so its cells carry the
    /// COMPOSITOR's theme (HALCYON.md 14.6/14.12) -- the seam ships resolved
    /// RGB, so the palette is applied at the producer, not re-mapped downstream.
    pub fn with_palette(cols: usize, rows: usize, pal: Palette) -> Vt {
        Vt::in_room(cols, rows, pal, Room::default())
    }

    /// Like `with_palette`, in memory that is there already.
    pub fn in_room(cols: usize, rows: usize, pal: Palette, room: Room) -> Vt {
        // The parser assumes cols >= 1 && rows >= 1 (scroll_bot = rows-1, cursor
        // clamps, cy*cols+cx indexing). resize() guards this; new() must too, so
        // compositor-supplied zero geometry cannot underflow at birth (F2). A
        // shared crate -- kaua-term constructs a Vt per tile.
        let cols = cols.max(1);
        let rows = rows.max(1);
        let Room { screens: [mut cells, mut alt_cells, spare, gone], flags: [mut wrapped, mut alt_wrapped, mut dirty, spare_flags], pending } = room;
        for screen in [&mut cells, &mut alt_cells] {
            refill(screen, cols * rows, Cell::blank(pal.fg, pal.bg));
        }
        refill(&mut wrapped, rows, false);
        refill(&mut alt_wrapped, rows, false);
        refill(&mut dirty, rows, true);
        Vt {
            cols,
            rows,
            pal,
            cells,
            alt_cells,
            on_alt: false,
            cx: 0,
            cy: 0,
            cursor_visible: true,
            fg: pal.fg,
            bg: pal.bg,
            attrs: 0,
            span: 0,
            span_serial: 0,
            last: None,
            state: State::Ground,
            params: [0; MAX_PARAMS],
            nparams: 0,
            cur_param: 0,
            param_seen: false,
            csi_marker: 0,
            csi_inter: 0,
            csi_bad: false,
            saved: (0, 0),
            main_saved: ((0, 0), true),
            scroll_top: 0,
            scroll_bot: rows - 1,
            origin: false,
            wrap: true,
            saved_wrap: true,
            reply: Vec::new(),
            settings_req: Vec::new(),
            osc_buf: Vec::new(),
            osc_over: false,
            utf_acc: 0,
            utf_rem: 0,
            dirty,
            wrapped,
            alt_wrapped,
            top_continues: false,
            capture_events: false,
            pending,
            gone,
            gone_at: 0,
            spare,
            spare_flags,
            app_cursor: false,
            sync: false,
            sync_frames: 0,
        }
    }

    /// Whether `row` of the visible grid shows `word` in adjacent cells. A painter's
    /// bytes need not spell what it leaves on the screen: it sends no cell the last
    /// frame already had.
    pub fn row_holds(&self, row: usize, word: &str) -> bool {
        let len = word.chars().count();
        if row >= self.rows || len == 0 {
            return false;
        }
        self.cells[row * self.cols..(row + 1) * self.cols]
            .windows(len)
            .any(|cells| cells.iter().map(|c| c.ch).eq(word.chars()))
    }

    /// DECCKM (?1): application cursor-key mode. When set, the kaua-term's key
    /// re-encoder emits SS3 (`ESC O A`) for the arrows/Home/End instead of CSI
    /// (`ESC [ A`) -- what full-screen apps (vim, less) expect.
    pub fn app_cursor(&self) -> bool {
        self.app_cursor
    }

    /// DEC private mode 2026: a program has opened a synchronized frame and
    /// not closed it yet, so the grid may be half drawn. A renderer defers
    /// its paint while this holds, and bounds the wait itself.
    pub fn sync_output(&self) -> bool {
        self.sync
    }

    /// How many synchronized frames have opened, wrapping. A renderer that
    /// reads `sync_output` once per pass compares it to tell a new frame
    /// from one still open that it has already given up on.
    pub fn sync_frames(&self) -> u32 {
        self.sync_frames
    }

    /// Enable/disable boundary-event capture (KT-1). The console renderer
    /// leaves it off (the default); the kaua-term turns it on so feed_until
    /// yields the ordered seam boundaries. Toggling clears any queued events.
    pub fn set_capture_events(&mut self, on: bool) {
        self.capture_events = on;
        self.pending.clear();
    }

    /// The consumer is through with the cells of a boundary: the next one is handed out in their memory.
    pub fn give_back(&mut self, cells: Vec<Cell>) {
        self.spare = cells;
    }

    /// Move into `room`, which is at least as large as what this terminal has: it may be given larger sizes then.
    pub fn move_to(&mut self, room: Room) {
        fn to<T: Clone>(old: &mut Vec<T>, mut new: Vec<T>) {
            new.extend_from_slice(old);
            *old = new;
        }
        let Room { screens: [cells, alt_cells, spare, gone], flags: [wrapped, alt_wrapped, dirty, spare_flags], mut pending } = room;
        to(&mut self.cells, cells);
        to(&mut self.alt_cells, alt_cells);
        to(&mut self.gone, gone);
        to(&mut self.wrapped, wrapped);
        to(&mut self.alt_wrapped, alt_wrapped);
        to(&mut self.dirty, dirty);
        (self.spare, self.spare_flags) = (spare, spare_flags);
        pending.append(&mut self.pending);
        self.pending = pending;
    }

    fn push(&mut self, b: Boundary) {
        self.pending.push_back(Due::Event(b));
    }

    /// The oldest boundary that waits. A row's cells are read out of `gone` only now.
    fn next_pending(&mut self) -> Option<Boundary> {
        match self.pending.pop_front()? {
            Due::Event(b) => Some(b),
            Due::Row(len, wrapped) => {
                let mut row = core::mem::take(&mut self.spare);
                row.clear();
                row.extend_from_slice(&self.gone[self.gone_at..self.gone_at + len]);
                self.gone_at += len;
                Some(Boundary::Scroll(row, wrapped))
            }
        }
    }

    /// Nothing waits, so nobody reads the rows any more.
    fn forget_gone(&mut self) {
        self.gone.clear();
        self.gone_at = 0;
    }

    /// Row `r` leaves the screen for the consumer's history.
    fn push_row(&mut self, r: usize, wrapped: bool) {
        self.gone.extend_from_slice(&self.cells[r * self.cols..(r + 1) * self.cols]);
        self.pending.push_back(Due::Row(self.cols, wrapped));
    }

    /// The ACTIVE buffer's per-row soft-wrap flags (`wrapped[y]` == the flag
    /// documented on the field: row y ended by autowrap). Alt-swapped, so this
    /// is the alt buffer's flags on the alt screen and the main's on the normal
    /// screen. The KT-1 consumer carries this on the live-screen CellDiff (PL-4)
    /// so halcyond can rejoin soft-wrapped grid rows into logical lines the same
    /// way it rejoins scrolled-off rows (PL-3).
    pub fn wrapped(&self) -> &[bool] {
        &self.wrapped
    }

    /// Whether the row that last scrolled off the top continues into row 0
    /// (see the field). Always false on the alt screen, which has no
    /// history to continue from.
    pub fn top_continues(&self) -> bool {
        !self.on_alt && self.top_continues
    }

    /// The MAIN screen's flag whichever screen shows -- for the producer's
    /// last main-screen diff at alt-enter (the swap has already happened).
    pub fn main_top_continues(&self) -> bool {
        self.top_continues
    }

    /// The MAIN screen's wrap flags whichever screen shows -- for the same
    /// diff: on the alt screen the main's sit in the swapped-away buffer.
    pub fn main_wrapped(&self) -> &[bool] {
        if self.on_alt {
            &self.alt_wrapped
        } else {
            &self.wrapped
        }
    }

    /// Row 0 restarted as a line of its own (main screen only): the row
    /// above it, if a consumer still holds it, is complete as it stands.
    fn restart_top(&mut self) {
        if !self.on_alt {
            if self.top_continues && self.capture_events {
                self.push(Boundary::TopRestart);
            }
            self.top_continues = false;
        }
    }

    /// The screen erased from the cursor's row on, its first cell included: a
    /// line of its own begins here, whatever the row above ran into it. A
    /// shell's prompt relies on it. It goes round the edge with blanks after a
    /// command that stopped in the middle of a row; those that stay behind
    /// the text are cells that nothing was written to.
    fn restart_row(&mut self) {
        if self.cy == 0 {
            self.restart_top();
            return;
        }
        let above = self.cy - 1;
        if !self.wrapped[above] {
            return;
        }
        self.wrapped[above] = false;
        let blank = Cell::blank(self.pal.fg, self.pal.bg);
        let row = &mut self.cells[above * self.cols..(above + 1) * self.cols];
        for i in (0..row.len()).rev() {
            let half = i > 0 && row[i - 1].attrs & ATTR_WIDE != 0;
            if half || (Cell { span: 0, ..row[i] }) != blank {
                break;
            }
            row[i] = blank;
        }
        self.mark(above);
    }

    /// Resumable feed for the event-capture consumer (KT-1). Processes bytes
    /// from `*pos` and returns at the first boundary event (having advanced
    /// `*pos` past its triggering byte and applied its cell effect), or None at
    /// end-of-slice. Parser state persists in self, so a chunk split across
    /// calls resumes correctly. With capture off this consumes the whole slice
    /// and returns None (behaving like feed). The consumer flushes a pending
    /// cell-diff before acting on each returned boundary (the Beacon-zone
    /// ordering the seam requires).
    pub fn feed_until(&mut self, bytes: &[u8], pos: &mut usize) -> Option<Boundary> {
        loop {
            if let Some(b) = self.next_pending() {
                return Some(b);
            }
            self.forget_gone();
            let b = *bytes.get(*pos)?;
            *pos += 1;
            self.byte(b);
        }
    }

    /// #55 (AURORA.md section 4): the reweave grid resize. Content-preserving
    /// and CURSOR-ANCHORED. The MAIN screen REFLOWS (`reflow`): every logical
    /// line is re-cut at the new width, so a column change never crops a
    /// soft-wrapped row (and never hands a consumer that rejoins rows a line
    /// with its middle cut out); on a shrink the window slides down just
    /// enough to keep the cursor's line (the prompt), and the rows it slides
    /// past are scrolled off, not lost -- under capture each becomes a
    /// Scroll boundary so a consumer's scrollback keeps them (xterm's
    /// behaviour on a shrink), whichever screen is showing. The main screen
    /// is reflowed whether or not it is the active one, so a resize under a
    /// fullscreen TUI returns a whole main screen at alt-leave. The ALT
    /// buffer is cropped (cursor-anchored while it is showing, top-left
    /// otherwise) -- a fullscreen TUI repaints itself on its own tty:winch.
    /// No history reflow: the consumer's transcript owns history. Every row
    /// is marked dirty.
    pub fn resize(&mut self, ncols: usize, nrows: usize) {
        if self.pending.is_empty() {
            self.forget_gone();
        }
        let (mut gone, mut pending) = (core::mem::take(&mut self.gone), core::mem::take(&mut self.pending));
        self.resize_into(ncols, nrows, &mut |row, w| {
            gone.extend_from_slice(row);
            pending.push_back(Due::Row(row.len(), w));
        });
        (self.gone, self.pending) = (gone, pending);
    }

    /// `resize`, which hands `gone` each row that leaves for the history instead of queueing it. Within the
    /// size of the room this terminal is in it needs no memory.
    pub fn resize_into(&mut self, ncols: usize, nrows: usize, gone: &mut dyn FnMut(&[Cell], bool)) {
        if (ncols == self.cols && nrows == self.rows) || ncols == 0 || nrows == 0 {
            return;
        }
        self.last = None;
        let blank = Cell::blank(self.pal.fg, self.pal.bg);
        let capture = self.capture_events;
        let (mut to, mut flags) = (core::mem::take(&mut self.spare), core::mem::take(&mut self.spare_flags));
        // Each screen is cut into the spare memory, and what it leaves is the next one's.
        let (main, main_wrapped, main_cursor) = if self.on_alt {
            (&mut self.alt_cells, &mut self.alt_wrapped, self.main_saved.0)
        } else {
            (&mut self.cells, &mut self.wrapped, (self.cx, self.cy))
        };
        let old = Grid { cells: main, wrapped: main_wrapped, cols: self.cols, rows: self.rows };
        let (cursor, top_continues) =
            old.reflow_to(main_cursor, self.top_continues, (ncols, nrows), blank, &mut to, &mut flags, &mut |row, w| {
                if capture {
                    gone(row, w);
                }
            });
        core::mem::swap(main, &mut to);
        core::mem::swap(main_wrapped, &mut flags);
        let (alt, alt_wrapped, alt_shift) = if self.on_alt {
            (&mut self.cells, &mut self.wrapped, (self.cy + 1).saturating_sub(nrows))
        } else {
            (&mut self.alt_cells, &mut self.alt_wrapped, 0)
        };
        crop(alt, alt_wrapped, self.cols, self.rows, alt_shift, ncols, nrows, blank, &mut to, &mut flags);
        core::mem::swap(alt, &mut to);
        core::mem::swap(alt_wrapped, &mut flags);
        if capture {
            (self.spare, self.spare_flags) = (to, flags);
        }
        if self.on_alt {
            // The main cursor, restored at alt-leave (which clamps).
            self.main_saved.0 = cursor;
            self.cy = self.cy.saturating_sub(alt_shift).min(nrows - 1);
            self.cx = self.cx.min(ncols - 1);
        } else {
            (self.cx, self.cy) = cursor;
        }
        // DECSC's slot clamps (xterm): a saved position is not a cell.
        self.saved = (self.saved.0.min(ncols - 1), self.saved.1.min(nrows - 1));
        self.top_continues = top_continues;
        self.cols = ncols;
        self.rows = nrows;
        // DECSTBM resets to the full screen on resize (xterm parity).
        self.scroll_top = 0;
        self.scroll_bot = nrows - 1;
        refill(&mut self.dirty, nrows, true);
    }

    #[inline]
    fn mark(&mut self, row: usize) {
        if row < self.rows {
            self.dirty[row] = true;
        }
    }

    fn mark_all(&mut self) {
        for d in self.dirty.iter_mut() {
            *d = true;
        }
    }

    pub fn feed(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.byte(b);
        }
        // feed() does not surface the event stream; drop anything capture mode
        // queued so it cannot leak into a later feed_until (aurora never sets
        // capture, so this is a no-op on the console path).
        if !self.pending.is_empty() {
            self.pending.clear();
            self.forget_gone();
        }
    }

    fn byte(&mut self, b: u8) {
        match self.state {
            State::Ground => self.ground(b),
            State::Esc => self.esc(b),
            State::EscCharset => self.state = State::Ground,
            State::Csi => self.csi(b),
            State::Osc => {
                if b == 0x07 {
                    self.osc_end();
                    self.state = State::Ground;
                } else if b == 0x1B {
                    self.state = State::OscEsc;
                } else if self.osc_buf.len() < osc_body_cap(&self.osc_buf) {
                    self.osc_buf.push(b);
                } else {
                    self.osc_over = true; // oversize: discard at terminator
                }
            }
            State::OscEsc => {
                // ST is ESC \; anything else stays in the OSC swallow (the
                // stray ESC is dropped from the payload -- a valid 7770
                // payload never contains one).
                if b == b'\\' {
                    self.osc_end();
                    self.state = State::Ground;
                } else {
                    self.state = State::Osc;
                }
            }
        }
    }

    fn ground(&mut self, b: u8) {
        // UTF-8 continuation assembly first.
        if self.utf_rem > 0 {
            if b & 0xC0 == 0x80 {
                self.utf_acc = (self.utf_acc << 6) | (b & 0x3F) as u32;
                self.utf_rem -= 1;
                if self.utf_rem == 0 {
                    let ch = char::from_u32(self.utf_acc).unwrap_or('\u{FFFD}');
                    self.put_char(ch);
                }
                return;
            }
            // Malformed sequence: drop the accumulator, reprocess this byte.
            self.utf_rem = 0;
        }
        match b {
            0x1B => self.state = State::Esc,
            0x00..=0x1F | 0x7F => self.execute(b),
            0x20..=0x7E => self.put_char(b as char),
            0xC0..=0xDF => {
                self.utf_acc = (b & 0x1F) as u32;
                self.utf_rem = 1;
            }
            0xE0..=0xEF => {
                self.utf_acc = (b & 0x0F) as u32;
                self.utf_rem = 2;
            }
            0xF0..=0xF7 => {
                self.utf_acc = (b & 0x07) as u32;
                self.utf_rem = 3;
            }
            _ => {} // stray continuation byte
        }
    }

    /// A C0 control or DEL, executed in place -- in ground state and inside a
    /// CSI alike (DEC STD-070), so a control never cuts a sequence short and
    /// spills its tail as text. ESC is the caller's.
    fn execute(&mut self, b: u8) {
        self.last = None;
        match b {
            b'\n' => self.line_feed(),
            b'\r' => {
                self.cx = 0;
            }
            0x08 => {
                if self.cx > 0 {
                    self.cx -= 1;
                }
            }
            b'\t' => {
                let next = (self.cx / 8 + 1) * 8;
                self.cx = next.min(self.cols - 1);
            }
            0x07 => {
                if self.capture_events {
                    self.push(Boundary::Bell);
                }
            } // BEL
            _ => {} // other C0 + DEL: drop
        }
    }

    fn esc(&mut self, b: u8) {
        self.state = State::Ground;
        if b != b'[' && b != b']' {
            self.last = None;
        }
        match b {
            b'[' => {
                self.nparams = 0;
                self.cur_param = 0;
                self.param_seen = false;
                self.csi_marker = 0;
                self.csi_inter = 0;
                self.csi_bad = false;
                self.state = State::Csi;
            }
            b']' => {
                self.osc_buf.clear();
                self.osc_over = false;
                self.state = State::Osc;
            }
            b'(' | b')' => self.state = State::EscCharset,
            b'7' => {
                // DECSC: position + autowrap (DEC STD-070; G-5 F5).
                self.saved = (self.cx, self.cy);
                self.saved_wrap = self.wrap;
            }
            b'8' => {
                self.cx = self.saved.0.min(self.cols - 1);
                self.cy = self.saved.1.min(self.rows - 1);
                self.wrap = self.saved_wrap;
            }
            b'D' => self.line_feed(),
            b'M' => {
                // Reverse index: up, scrolling the region down at the top margin.
                if self.cy == self.scroll_top {
                    self.scroll_down();
                } else if self.cy > 0 {
                    self.cy -= 1;
                }
            }
            b'c' => {
                // RIS full reset. It returns to the main screen first, as
                // xterm, kitty and VTE do, so a reset rescues a screen a
                // crashed TUI left on the alt buffer (no in-tree tool sends
                // RIS yet), and the erase below then acts on the main screen.
                self.alt_screen(false);
                self.fg = self.pal.fg;
                self.bg = self.pal.bg;
                self.attrs = 0;
                self.cx = 0;
                self.cy = 0;
                self.scroll_top = 0;
                self.scroll_bot = self.rows - 1;
                self.origin = false;
                self.cursor_visible = true;
                self.app_cursor = false;
                // The power-on modes: autowrap on, no saved cursor.
                self.wrap = true;
                self.saved = (0, 0);
                self.saved_wrap = true;
                // A reset erases the screen like ED 2; unlike xterm's RIS it
                // never drops history, which is not the program's to drop.
                self.screen_to_history();
                let (fg, bg) = (self.pal.fg, self.bg);
                for c in self.cells.iter_mut() {
                    *c = Cell::blank(fg, bg);
                }
                for w in self.wrapped.iter_mut() {
                    *w = false;
                }
                self.restart_top();
                self.mark_all();
                self.note_screen_erased();
                // Last, so the reset's own erase is inside the frame it closes.
                self.set_sync(false);
            }
            _ => {}
        }
    }

    fn csi(&mut self, b: u8) {
        match b {
            // A parameter after an intermediate is out of order (ECMA-48
            // 5.4): the sequence is spoiled, not cut short.
            b'0'..=b'9' | b';' | b':' if self.csi_inter != 0 => self.csi_bad = true,
            b'0'..=b'9' => {
                self.cur_param = self
                    .cur_param
                    .saturating_mul(10)
                    .saturating_add((b - b'0') as u32);
                self.param_seen = true;
            }
            b';' => {
                self.push_param();
            }
            b':' => {
                // Sub-parameter separator (SGR 38:2:: form) -- treat like ';'
                // (adequate for the tree's emitters, which use ';').
                self.push_param();
            }
            // A private marker leads the parameter string (ECMA-48 5.4.1);
            // one anywhere else spoils the sequence.
            b'<'..=b'?' => {
                if self.csi_marker == 0
                    && self.nparams == 0
                    && !self.param_seen
                    && self.csi_inter == 0
                {
                    self.csi_marker = b;
                } else {
                    self.csi_bad = true;
                }
            }
            b' '..=b'/' => {
                self.csi_inter = if self.csi_inter == 0 { b } else { 0xFF };
            }
            0x40..=0x7E => {
                self.push_param();
                self.dispatch_csi(b);
                self.state = State::Ground;
            }
            // ESC abandons the sequence and begins the next; CAN and SUB
            // cancel it. Any other control runs in place.
            0x1B => self.state = State::Esc,
            0x18 | 0x1A => self.state = State::Ground,
            0x00..=0x1F | 0x7F => self.execute(b),
            _ => self.state = State::Ground, // a byte past 0x7F: malformed, abort
        }
    }

    fn push_param(&mut self) {
        if self.nparams < MAX_PARAMS {
            self.params[self.nparams] = if self.param_seen { self.cur_param } else { 0 };
            self.nparams += 1;
        }
        self.cur_param = 0;
        self.param_seen = false;
    }

    fn p(&self, i: usize, default: u32) -> u32 {
        if i < self.nparams && self.params[i] != 0 {
            self.params[i]
        } else {
            default
        }
    }

    fn dispatch_csi(&mut self, fin: u8) {
        if fin != b'm' {
            self.last = None;
        }
        if self.csi_bad {
            return;
        }
        match (self.csi_marker, self.csi_inter) {
            (0, 0) => self.dispatch_plain(fin),
            (b'?', 0) => self.dispatch_dec(fin),
            // DECRQM: CSI Ps $ p asks after an ANSI mode, CSI ? Ps $ p a DEC one.
            (0 | b'?', b'$') if fin == b'p' => self.report_mode(self.csi_marker == b'?'),
            // Every other marked or intermediate sequence -- CSI > c (DA2),
            // CSI > 4 ; 1 m (modifyOtherKeys), CSI ? u (the kitty keyboard
            // query), CSI Ps SP q (DECSCUSR), CSI ? Ps S (the sixel queries)
            // -- is not implemented: it is ignored whole, and never runs the
            // handler of the plain sequence with the same final byte.
            _ => {}
        }
    }

    /// The DEC private (`CSI ?`) sequences this parser implements.
    fn dispatch_dec(&mut self, fin: u8) {
        match fin {
            b'h' | b'l' => self.mode_set(fin == b'h'),
            // DECSED / DECSEL: no cell is ever protected, so they are ED / EL.
            b'J' => self.erase_display(self.p(0, 0)),
            b'K' => self.erase_line(self.p(0, 0)),
            // DECXCPR, answered as the plain CPR it has always been.
            b'n' => self.device_status(),
            _ => {}
        }
    }

    /// The row `n` above the cursor's. It ends at the scroll region's top margin, or
    /// at the screen's edge for a cursor that stands above it (xterm).
    fn rows_up(&self, n: usize) -> usize {
        let end = if self.cy < self.scroll_top { 0 } else { self.scroll_top };
        self.cy.saturating_sub(n).max(end)
    }

    fn rows_down(&self, n: usize) -> usize {
        let end = if self.cy > self.scroll_bot { self.rows - 1 } else { self.scroll_bot };
        (self.cy + n).min(end)
    }

    fn dispatch_plain(&mut self, fin: u8) {
        match fin {
            b'A' => self.cy = self.rows_up(self.p(0, 1) as usize),
            b'B' => self.cy = self.rows_down(self.p(0, 1) as usize),
            b'C' => self.cx = (self.cx + self.p(0, 1) as usize).min(self.cols - 1),
            b'D' => self.cx = self.cx.saturating_sub(self.p(0, 1) as usize),
            // The next and the previous line, from their first column.
            b'E' => (self.cx, self.cy) = (0, self.rows_down(self.p(0, 1) as usize)),
            b'F' => (self.cx, self.cy) = (0, self.rows_up(self.p(0, 1) as usize)),
            b'G' => self.cx = (self.p(0, 1) as usize - 1).min(self.cols - 1),
            b'd' => self.cy = self.origin_row(self.p(0, 1) as usize - 1),
            b'H' | b'f' => {
                self.cy = self.origin_row(self.p(0, 1) as usize - 1);
                self.cx = (self.p(1, 1) as usize - 1).min(self.cols - 1);
            }
            b'J' => self.erase_display(self.p(0, 0)),
            b'K' => self.erase_line(self.p(0, 0)),
            b'L' => self.insert_lines(self.p(0, 1) as usize),
            b'M' => self.delete_lines(self.p(0, 1) as usize),
            b'@' => self.insert_chars(self.p(0, 1) as usize),
            b'P' => self.delete_chars(self.p(0, 1) as usize),
            b'X' => self.erase_chars(self.p(0, 1) as usize),
            b'S' => self.scroll_region_up(self.p(0, 1) as usize),
            // CSI T with 0/1 params is SD; the 5-param form is xterm highlight
            // mouse tracking (unimplemented) -- don't read it as a giant scroll.
            b'T' if self.nparams <= 1 => self.scroll_region_down(self.p(0, 1) as usize),
            b'm' => self.sgr(),
            // SM / RM set ANSI modes (IRM, LNM): none is implemented.
            b's' => self.saved = (self.cx, self.cy),
            b'u' => {
                self.cx = self.saved.0.min(self.cols - 1);
                self.cy = self.saved.1.min(self.rows - 1);
            }
            b'r' => {
                // DECSTBM: set the scroll region [top, bot] (1-based params;
                // empty -> full screen). A malformed region (top >= bot, or out
                // of range) resets to full (xterm). Homes the cursor (origin-aware).
                let top = (self.p(0, 1).max(1) as usize) - 1;
                let bot = (self.p(1, self.rows as u32) as usize) - 1;
                if top < bot && bot < self.rows {
                    self.scroll_top = top;
                    self.scroll_bot = bot;
                } else {
                    self.scroll_top = 0;
                    self.scroll_bot = self.rows - 1;
                }
                self.cx = 0;
                self.cy = if self.origin { self.scroll_top } else { 0 };
            }
            b'n' => self.device_status(),
            _ => {}
        }
    }

    // DSR. 6 = CPR: answer with the cursor position -- kaua's size
    // handshake (SAVE + park-far + [6n + RESTORE) reads the parked
    // report to learn the real grid; an unanswered request strands
    // every Kaua app at its 80x24 fallback. The reply goes out via
    // `reply` (the main loop writes it into the consfeed fd -- the
    // keyboard wire, like any terminal).
    fn device_status(&mut self) {
        if self.p(0, 0) != 6 {
            return;
        }
        let row = self.cy + 1;
        let col = self.cx.min(self.cols - 1) + 1;
        self.reply.extend_from_slice(b"\x1b[");
        push_dec(&mut self.reply, row);
        self.reply.push(b';');
        push_dec(&mut self.reply, col);
        self.reply.push(b'R');
    }

    /// DECSET / DECRST: `CSI ? Pm h` / `CSI ? Pm l`.
    fn mode_set(&mut self, set: bool) {
        for i in 0..self.nparams {
            match self.params[i] {
                1 => self.app_cursor = set, // DECCKM (application cursor keys)
                6 => {
                    // DECOM origin mode. Set/reset homes the cursor to the
                    // (origin-relative) top-left (xterm / DEC STD-070).
                    self.origin = set;
                    self.cx = 0;
                    self.cy = if set { self.scroll_top } else { 0 };
                }
                7 => self.wrap = set, // DECAWM (kaua paints the last cell under ?7l)
                25 => self.cursor_visible = set,
                47 | 1047 | 1049 => self.alt_screen(set),
                2026 => self.set_sync(set),
                _ => {}
            }
        }
    }

    // Only a change is an event: a second `h` inside an open frame opens
    // nothing, and an `l` with none open closes nothing.
    fn set_sync(&mut self, on: bool) {
        if self.sync == on {
            return;
        }
        self.sync = on;
        if on {
            self.sync_frames = self.sync_frames.wrapping_add(1);
        }
        if self.capture_events {
            self.push(Boundary::Sync(on));
        }
    }

    /// DECRQM's answer, `CSI [?] Ps ; Pm $ y`: Pm 1 = set, 2 = reset, 0 = a
    /// mode this parser does not implement (every ANSI mode).
    fn report_mode(&mut self, dec: bool) {
        let mode = self.p(0, 0);
        let flag = |on: bool| -> u8 {
            if on {
                1
            } else {
                2
            }
        };
        let pm: u8 = if !dec {
            0
        } else {
            match mode {
                1 => flag(self.app_cursor),
                6 => flag(self.origin),
                7 => flag(self.wrap),
                25 => flag(self.cursor_visible),
                47 | 1047 | 1049 => flag(self.on_alt),
                2026 => flag(self.sync),
                _ => 0,
            }
        };
        self.reply.extend_from_slice(b"\x1b[");
        if dec {
            self.reply.push(b'?');
        }
        push_u32(&mut self.reply, mode);
        self.reply.push(b';');
        self.reply.push(b'0' + pm);
        self.reply.extend_from_slice(b"$y");
    }

    fn alt_screen(&mut self, enter: bool) {
        if enter == self.on_alt {
            return;
        }
        core::mem::swap(&mut self.cells, &mut self.alt_cells);
        core::mem::swap(&mut self.wrapped, &mut self.alt_wrapped);
        self.on_alt = enter;
        if enter {
            // A fresh alt screen (1049 semantics: implicit DECSC, so
            // autowrap saves with the cursor): clear + home.
            let (fg, bg) = (self.pal.fg, self.bg);
            for c in self.cells.iter_mut() {
                *c = Cell::blank(fg, bg);
            }
            for w in self.wrapped.iter_mut() {
                *w = false;
            }
            self.main_saved = ((self.cx, self.cy), self.wrap);
            self.saved = (0, 0);
            self.saved_wrap = true;
            self.cx = 0;
            self.cy = 0;
        } else {
            // Implicit DECRC: a TUI's ?7l inside the alt screen must not
            // leak a wrap-off main screen (G-5 F5). The main screen's slot holds
            // what 1049 saved in it, as in xterm.
            (self.saved, self.saved_wrap) = self.main_saved;
            self.cx = self.saved.0.min(self.cols - 1);
            self.cy = self.saved.1.min(self.rows - 1);
            self.wrap = self.saved_wrap;
        }
        if self.capture_events {
            // After the swap: on enter the outgoing main sits in alt_cells (cells
            // is the freshly-blanked alt); on leave the restored main is in cells.
            // The consumer flushes its pending diff against the carried buffer,
            // then resets its shadow (blank alt on enter / restored main on leave).
            let mut copy = core::mem::take(&mut self.spare);
            copy.clear();
            copy.extend_from_slice(if enter { &self.alt_cells } else { &self.cells });
            self.push(if enter {
                Boundary::AltEnter(copy, self.main_saved.0)
            } else {
                Boundary::AltLeave {
                    cells: copy,
                    wrapped: self.wrapped.clone(),
                    cursor: (self.cx, self.cy),
                    top_continues: self.top_continues,
                }
            });
        }
        self.mark_all();
    }

    fn sgr(&mut self) {
        // The shim over the extracted SgrPen (one SGR machinery, two
        // consumers -- see SgrPen). Copy-in/apply/copy-out keeps the grid's
        // field layout untouched.
        let mut pen = SgrPen {
            fg: self.fg,
            bg: self.bg,
            attrs: self.attrs,
        };
        pen.apply(&self.pal, &self.params[..self.nparams]);
        self.fg = pen.fg;
        self.bg = pen.bg;
        self.attrs = pen.attrs;
    }

    fn put_char(&mut self, ch: char) {
        let w = char_width(ch);
        if w == 0 {
            // No column of its own, no advance. A cell holds one character, so
            // the mark stays where there is one for it and what it follows,
            // and is lost where there is none.
            if let Some(i) = self.last {
                if let Some(both) = compose::compose(self.cells[i].ch, ch) {
                    self.cells[i].ch = both;
                    self.mark(i / self.cols);
                }
            }
            return;
        }
        // A double-width glyph in a terminal too narrow to ever hold one shows
        // single-width: the margin-wrap below assumes wrapping creates room
        // (true only for cols >= 2); without this the continuation write runs
        // off the row (F1 P0), and cx would exceed cols (ICH/DCH/ECH underflow).
        let w = if w == 2 && self.cols < 2 { 1 } else { w };
        // Resolve a deferred wrap left pending by the previous glyph.
        let mut autowrapped = false;
        if self.cx >= self.cols {
            if self.wrap {
                // This row filled and the next glyph wraps: mark it soft-wrapped
                // BEFORE line_feed (which cannot tell autowrap from an explicit
                // LF), while cy is still the leaving row.
                self.wrapped[self.cy] = true;
                self.cx = 0;
                self.line_feed();
                autowrapped = true;
            } else {
                // DECAWM reset: the cursor sticks at the right margin; each
                // new glyph overwrites the last column (the VT100 rule).
                self.cx = self.cols - 1;
            }
        }
        // A double-width glyph never straddles the right margin: with autowrap
        // it moves whole to the next line; without, it degrades to a single-
        // width paint clamped into the last cell.
        if w == 2 && self.cx + 1 >= self.cols {
            if self.wrap {
                let idx = self.cy * self.cols + self.cx;
                self.cells[idx] = Cell::blank(self.pal.fg, self.bg).as_left_over(self.span);
                self.mark(self.cy);
                self.wrapped[self.cy] = true;
                self.cx = 0;
                self.line_feed();
                autowrapped = true;
            } else {
                let (cx, cy) = (self.cols - 1, self.cy);
                self.write_cell(cx, cy, ch, self.attrs);
                self.cx = self.cols - 1;
                self.last = Some(cy * self.cols + cx);
                return;
            }
        }
        let (cx, cy) = (self.cx, self.cy);
        // A glyph at column 0 restarts this row's logical line: clear any
        // soft-wrap flag it carried (re-set below if this row fills + wraps).
        // A glyph this call's autowrap put there is the continuation instead:
        // on a one-row screen that row is row 0, and it continues the row the
        // wrap just scrolled off.
        if cx == 0 {
            self.wrapped[cy] = false;
            if cy == 0 && !autowrapped {
                self.restart_top();
            }
        }
        let attrs = if w == 2 {
            self.attrs | ATTR_WIDE
        } else {
            self.attrs
        };
        self.write_cell(cx, cy, ch, attrs);
        if w == 2 {
            // The continuation (right half): a blank carrying the pen (so
            // reverse video / bg covers both cells), NOT marked wide.
            self.write_cell(cx + 1, cy, ' ', self.attrs);
        }
        self.last = Some(cy * self.cols + cx);
        self.cx += w;
    }

    fn write_cell(&mut self, cx: usize, cy: usize, ch: char, attrs: u8) {
        let idx = cy * self.cols + cx;
        self.cells[idx] = Cell {
            ch,
            fg: if attrs & ATTR_BOLD != 0 && self.fg == self.pal.fg {
                // Bold default-fg stays fg (no brighter tier exists).
                self.pal.fg
            } else {
                self.fg
            },
            bg: self.bg,
            attrs,
            span: self.span,
        };
        self.mark(cy);
    }

    // Map a 0-based CUP/VPA row through DECOM: origin-relative + region-clamped
    // when set, absolute (clamped to the screen) when reset.
    fn origin_row(&self, row: usize) -> usize {
        if self.origin {
            (self.scroll_top + row).min(self.scroll_bot)
        } else {
            row.min(self.rows - 1)
        }
    }

    fn line_feed(&mut self) {
        if self.cy == self.scroll_bot {
            self.scroll_up();
        } else if self.cy + 1 < self.rows {
            self.cy += 1;
        }
    }

    fn scroll_up(&mut self) {
        let cols = self.cols;
        let (top, bot) = (self.scroll_top, self.scroll_bot);
        // A full-screen scroll in normal mode pushes the top row into the
        // transcript (xterm scrollback). Capture it before the shift overwrites
        // it. A DECSTBM region (top != 0) discards its top line, and the alt
        // screen has no scrollback -- neither surfaces a Scroll boundary.
        if self.capture_events && !self.on_alt && top == 0 {
            self.push_row(0, self.wrapped[0]);
        }
        // The leaving row's continuation (if any) is now row 0.
        if !self.on_alt && top == 0 {
            self.top_continues = self.wrapped[0];
        }
        // Shift rows (top+1..=bot) up one within the band; blank row `bot`.
        self.cells
            .copy_within((top + 1) * cols..(bot + 1) * cols, top * cols);
        self.wrapped.copy_within((top + 1)..(bot + 1), top);
        self.wrapped[bot] = false;
        let (fg, bg) = (self.pal.fg, self.bg);
        for c in self.cells[bot * cols..(bot + 1) * cols].iter_mut() {
            *c = Cell::blank(fg, bg);
        }
        self.mark_all();
    }

    fn scroll_down(&mut self) {
        let cols = self.cols;
        let (top, bot) = (self.scroll_top, self.scroll_bot);
        if top == 0 {
            self.restart_top();
        }
        // Shift rows (top..bot) down one within the band; blank row `top`.
        self.cells
            .copy_within(top * cols..bot * cols, (top + 1) * cols);
        self.wrapped.copy_within(top..bot, top + 1);
        self.wrapped[top] = false;
        let (fg, bg) = (self.pal.fg, self.bg);
        for c in self.cells[top * cols..(top + 1) * cols].iter_mut() {
            *c = Cell::blank(fg, bg);
        }
        self.mark_all();
    }

    // SU (CSI S) / SD (CSI T): scroll the band by n lines, cursor unmoved.
    // n is clamped to the band height -- scrolling by >= the region height
    // just clears it, and the clamp bounds the cost against a hostile count.
    fn scroll_region_up(&mut self, n: usize) {
        let band = self.scroll_bot - self.scroll_top + 1;
        for _ in 0..n.min(band) {
            self.scroll_up();
        }
    }

    fn scroll_region_down(&mut self, n: usize) {
        let band = self.scroll_bot - self.scroll_top + 1;
        for _ in 0..n.min(band) {
            self.scroll_down();
        }
    }

    fn erase_display(&mut self, mode: u32) {
        // ECMA-48 defines 0-2 and xterm adds 3; xterm ignores the rest.
        if mode > 3 {
            return;
        }
        let (fg, bg) = (self.pal.fg, self.bg);
        // Clamp cx: put_char leaves the cursor in the deferred-wrap state
        // cx == cols (past the last column) after a line that exactly fills
        // the width. Mode 1's inclusive `..=cur` bound would then form
        // cur == cells.len() -> `[..=len]` is out of range (a panic ->
        // renderer abort, reachable from any console writer). The clamp
        // erases through the last column of the current row (the cursor is
        // logically ON the last column at the wrap point). Holotype G-4 F1.
        let cx = self.cx.min(self.cols - 1);
        let cur = self.cy * self.cols + cx;
        // A clear is ED 2 or ED 3 only. ED 0 from a prompt's top is a line
        // editor's redraw primitive (ut redraws every keystroke with
        // `\r ESC[J`), so after a clear left the prompt at the top-left, an
        // ED 0 read by its effect would file every keystroke into history.
        let whole = mode >= 2;
        if whole {
            self.screen_to_history();
        }
        // An erase that reaches a row's first cell restarts that row. ED 1 and
        // the clears reach row 0's, and take the marks of the rows below it.
        if mode != 0 {
            self.restart_top();
        } else if cx == 0 {
            self.restart_row();
        }
        match mode {
            0 => {
                for c in self.cells[cur..].iter_mut() {
                    *c = Cell::blank(fg, bg);
                }
                // cy..rows are erased through their last column (cy's tail
                // included), so none ends by autowrap any more.
                for r in self.cy..self.rows {
                    self.mark(r);
                    self.wrapped[r] = false;
                }
            }
            1 => {
                for c in self.cells[..=cur].iter_mut() {
                    *c = Cell::blank(fg, bg);
                }
                for r in 0..=self.cy {
                    self.mark(r);
                }
                // Rows strictly above cy are fully cleared; row cy keeps its
                // tail (and thus its wrap status) under a start->cursor erase.
                for r in 0..self.cy {
                    self.wrapped[r] = false;
                }
            }
            _ => {
                for c in self.cells.iter_mut() {
                    *c = Cell::blank(fg, bg);
                }
                self.mark_all();
                for w in self.wrapped.iter_mut() {
                    *w = false;
                }
            }
        }
        if whole {
            self.note_screen_erased();
        }
    }

    /// Before a whole-screen erase of the normal screen (capture only): every
    /// row through the last one with text leaves as a `Scroll`, so what the
    /// erase removes moves into the consumer's history instead of vanishing
    /// -- a clear keeps what it erases (HALCYON 14.13).
    /// Nothing continues the last of them once the screen is blank.
    fn screen_to_history(&mut self) {
        if !self.capture_events || self.on_alt {
            return;
        }
        let cols = self.cols;
        let Some(last) = (0..self.rows).rev().find(|&r| {
            self.cells[r * cols..(r + 1) * cols]
                .iter()
                .any(|c| c.ch != ' ')
        }) else {
            return;
        };
        for r in 0..=last {
            let w = r < last && self.wrapped[r];
            self.push_row(r, w);
        }
    }

    /// After the blank that `screen_to_history` preceded.
    fn note_screen_erased(&mut self) {
        if self.capture_events && !self.on_alt {
            self.push(Boundary::ScreenErased);
        }
    }

    fn erase_line(&mut self, mode: u32) {
        let (fg, bg) = (self.pal.fg, self.bg);
        let row = self.cy * self.cols;
        // Clamp cx (the deferred-wrap cx == cols state): mode 1's `cx + 1`
        // would form b == cols + 1 -> `cells[row .. row + cols + 1]` overruns
        // the row by one (the same F1 OOB as erase_display). Mode 0's `a = cx`
        // is already safe (an empty slice when cx == cols), but clamp it too
        // for consistency. Holotype G-4 F1.
        let cx = self.cx.min(self.cols - 1);
        let (a, b) = match mode {
            0 => (cx, self.cols),
            1 => (0, cx + 1),
            _ => (0, self.cols),
        };
        if self.cy == 0 && a == 0 {
            self.restart_top();
        }
        for c in self.cells[row + a..row + b].iter_mut() {
            *c = Cell::blank(fg, bg);
        }
        // An erase reaching the last column ends the row's autowrap.
        if b == self.cols {
            self.wrapped[self.cy] = false;
        }
        self.mark(self.cy);
    }

    fn insert_lines(&mut self, n: usize) {
        // xterm: IL is confined to the scroll region and is a no-op when the
        // cursor is outside it (F3). Lines within [cy, scroll_bot] shift down;
        // content pushed past scroll_bot is discarded.
        if self.cy < self.scroll_top || self.cy > self.scroll_bot {
            return;
        }
        let n = n.min(self.scroll_bot + 1 - self.cy);
        if n == 0 {
            return;
        }
        if self.cy == 0 {
            self.restart_top();
        }
        let cols = self.cols;
        let start = self.cy * cols;
        let end = (self.scroll_bot + 1) * cols;
        self.cells
            .copy_within(start..end - n * cols, start + n * cols);
        self.wrapped
            .copy_within(self.cy..(self.scroll_bot + 1 - n), self.cy + n);
        for r in self.cy..self.cy + n {
            self.wrapped[r] = false;
        }
        let (fg, bg) = (self.pal.fg, self.bg);
        for c in self.cells[start..start + n * cols].iter_mut() {
            *c = Cell::blank(fg, bg);
        }
        for r in self.cy..=self.scroll_bot {
            self.mark(r);
        }
    }

    fn delete_lines(&mut self, n: usize) {
        // xterm: DL is confined to the scroll region and is a no-op when the
        // cursor is outside it (F3). Lines within [cy, scroll_bot] shift up; the
        // vacated bottom of the region is blanked.
        if self.cy < self.scroll_top || self.cy > self.scroll_bot {
            return;
        }
        let n = n.min(self.scroll_bot + 1 - self.cy);
        if n == 0 {
            return;
        }
        if self.cy == 0 {
            self.restart_top();
        }
        let cols = self.cols;
        let start = self.cy * cols;
        let end = (self.scroll_bot + 1) * cols;
        self.cells.copy_within(start + n * cols..end, start);
        self.wrapped
            .copy_within((self.cy + n)..(self.scroll_bot + 1), self.cy);
        for r in (self.scroll_bot + 1 - n)..(self.scroll_bot + 1) {
            self.wrapped[r] = false;
        }
        let (fg, bg) = (self.pal.fg, self.bg);
        for c in self.cells[end - n * cols..end].iter_mut() {
            *c = Cell::blank(fg, bg);
        }
        for r in self.cy..=self.scroll_bot {
            self.mark(r);
        }
    }

    fn insert_chars(&mut self, n: usize) {
        let n = n.min(self.cols - self.cx);
        if n == 0 {
            return;
        }
        let row = self.cy * self.cols;
        let (a, b) = (row + self.cx, row + self.cols);
        self.cells.copy_within(a..b - n, a + n);
        let (fg, bg) = (self.pal.fg, self.bg);
        for c in self.cells[a..a + n].iter_mut() {
            *c = Cell::blank(fg, bg);
        }
        self.mark(self.cy);
    }

    fn delete_chars(&mut self, n: usize) {
        let n = n.min(self.cols - self.cx);
        if n == 0 {
            return;
        }
        let row = self.cy * self.cols;
        let (a, b) = (row + self.cx, row + self.cols);
        self.cells.copy_within(a + n..b, a);
        let (fg, bg) = (self.pal.fg, self.bg);
        for c in self.cells[b - n..b].iter_mut() {
            *c = Cell::blank(fg, bg);
        }
        self.mark(self.cy);
    }

    fn erase_chars(&mut self, n: usize) {
        let n = n.min(self.cols - self.cx);
        let row = self.cy * self.cols;
        let (fg, bg) = (self.pal.fg, self.bg);
        for c in self.cells[row + self.cx..row + self.cx + n].iter_mut() {
            *c = Cell::blank(fg, bg);
        }
        self.mark(self.cy);
    }

    /// The OSC terminator: dispatch the buffered payload. Only the cfg-2b
    /// settings channel (`7770;aurora;<key>;<value>`) produces anything --
    /// every other OSC (titles etc.) is swallowed exactly as before. The
    /// key/value land as a `key value` line (the config-file grammar) so one
    /// fail-soft parser serves both transports.
    ///
    /// cfg-3 F1 (the OSC-laundering close): a CONTROL byte (< 0x20) in the
    /// key or value is REJECTED. This is the receiving-end twin of
    /// `aurora-push`'s own `b < 0x20` sender filter -- the raw
    /// `/dev/consdrain` channel carries every session byte, and WITHOUT this
    /// guard an embedded NEWLINE laundered a second statement past the
    /// single-token allowlist: `config::parse` re-splits its value on
    /// `.lines()`, so `theme spinifex\nmode 640 480` set the compositor
    /// tier (`mode`) from a session, which a later OSD save would then
    /// persist into the SYSTEM config + push through the gated startup path.
    /// A settings value is a single printable token; the `;` reject stays
    /// (no valid setting carries the field separator).
    fn osc_end(&mut self) {
        let over = self.osc_over;
        self.osc_over = false;
        if over {
            self.osc_buf.clear();
            return;
        }
        let mut is_config = false;
        if let Ok(s) = core::str::from_utf8(&self.osc_buf) {
            if let Some(rest) = s.strip_prefix("7770;aurora;") {
                is_config = true;
                if let Some((k, v)) = rest.split_once(';') {
                    let clean =
                        |t: &str| !t.is_empty() && !t.bytes().any(|b| b < 0x20 || b == b';');
                    if clean(k)
                        && !v.contains(';')
                        && !v.bytes().any(|b| b < 0x20)
                        && self.settings_req.len() < 16
                    {
                        let mut line = String::with_capacity(k.len() + 1 + v.len());
                        line.push_str(k);
                        line.push(' ');
                        line.push_str(v);
                        self.settings_req.push(line);
                    }
                }
            }
        }
        // KT-1: forward every non-config OSC raw (titles = 0/2, Beacon = 1936,
        // ...) as a boundary; the consumer routes by leading code. The 7770
        // aurora-config channel is consumed above and never surfaced.
        if self.capture_events && !is_config {
            // H-4d: a Beacon frame advances the span serial; every cell
            // written from here to the next frame carries it (`Cell.span`).
            // A numeric OSC selector, as for titles -- the body is never
            // read (R5). The serial skips 0 on wrap (0 = no frame yet).
            let serial = if self.osc_buf.starts_with(b"1936;") {
                self.span_serial = self.span_serial.wrapping_add(1);
                if self.span_serial == 0 {
                    self.span_serial = 1;
                }
                self.span = self.span_serial;
                self.span_serial
            } else {
                0
            };
            self.push(Boundary::Osc {
                serial,
                body: self.osc_buf.clone(),
            });
        }
        self.osc_buf.clear();
    }

    /// Switch the live theme (the OSD's Appearance/theme setting). Cells bake
    /// resolved colors at write time, so existing content retints by EXACT
    /// old->new color match across both screens + the current SGR state;
    /// truecolor (and any color no longer matching the old palette) passes
    /// through untouched, by design. Slot order matters where a palette
    /// aliases colors (Bonfire ansi[15] == fg): fg/bg win over the ansi scan,
    /// so aliased cells follow the default-fg role -- benign either way (a
    /// theme keeps ansi[15] ~= fg). Marks every row dirty; the caller owns
    /// the margins refill (pal.bg changed).
    pub fn set_theme(&mut self, idx: usize) {
        self.set_palette(THEMES[idx % THEMES.len()].1);
    }

    /// Re-theme the live screen in place (HALCYON-INSTRUMENT 9.4, I-7):
    /// every cell whose ink or ground is an entry of the OLD palette (the
    /// default pair, the ANSI sixteen) takes the same entry of the new one,
    /// the pen's defaults follow, and every cell is marked so the next diff
    /// ships the remap. A truecolor value that happens to equal an old
    /// entry is remapped with it: cells hold resolved colours, not the SGR
    /// index that produced them, so the two are indistinguishable here.
    /// Same palette: nothing.
    pub fn set_palette(&mut self, new: Palette) {
        let old = self.pal;
        if new == old {
            return;
        }
        let map = |c: u32| remap_color(old, new, c);
        for c in self.cells.iter_mut().chain(self.alt_cells.iter_mut()) {
            c.fg = map(c.fg);
            c.bg = map(c.bg);
        }
        self.fg = map(self.fg);
        self.bg = map(self.bg);
        self.pal = new;
        self.mark_all();
    }
}

/// xterm-256 palette: 0-15 the live ANSI map, 16-231 the 6x6x6 cube, 232-255
/// the grayscale ramp.
fn xterm256(pal: &Palette, n: u8) -> u32 {
    match n {
        0..=15 => pal.ansi[n as usize],
        16..=231 => {
            let v = n - 16;
            let steps = [0u32, 95, 135, 175, 215, 255];
            let r = steps[(v / 36) as usize];
            let g = steps[((v / 6) % 6) as usize];
            let b = steps[(v % 6) as usize];
            0xFF00_0000 | (r << 16) | (g << 8) | b
        }
        _ => {
            let g = 8 + 10 * (n - 232) as u32;
            0xFF00_0000 | (g << 16) | (g << 8) | g
        }
    }
}

#[cfg(test)]
mod tests {
    use alloc::vec;

    #[test]
    fn a_row_holds_a_word_only_in_adjacent_cells() {
        use super::*;
        let mut vt = Vt::new(10, 2);
        vt.feed(b"\x1b[2;1Hcopi\x1b[2;6Hd");
        assert!(!vt.row_holds(1, "copied"), "a hole in it");
        vt.feed(b"\x1b[2;5He");
        assert!(vt.row_holds(1, "copied"));
        assert!(!vt.row_holds(0, "copied"), "another row");
        assert!(!vt.row_holds(2, "copied"), "past the grid");
        assert!(!vt.row_holds(1, ""), "no word");
        assert!(!vt.row_holds(1, "copied and more"), "wider than the row");
    }

    /// I-7: `set_palette` remaps every cell and the pen by the old
    /// palette's entries and leaves every other colour alone.
    #[test]
    fn set_palette_remaps_cells_and_pen_in_place() {
        use super::*;
        let old = Palette { bg: 0xFF00_0001, fg: 0xFF00_0002, ansi: [0xFF00_0010; 16] };
        let mut old = old;
        for (i, a) in old.ansi.iter_mut().enumerate() {
            *a = 0xFF00_0010 + i as u32;
        }
        let mut vt = Vt::with_palette(4, 2, old);
        // Red (SGR 31) then a truecolor ink no entry holds, then a reset.
        vt.feed(b"\x1b[31mA\x1b[38;2;9;9;9mB\x1b[0mC");
        let new = Palette { bg: 0xFF00_0101, fg: 0xFF00_0102, ansi: [0xFF00_0110; 16] };
        let mut new = new;
        for (i, a) in new.ansi.iter_mut().enumerate() {
            *a = 0xFF00_0110 + i as u32;
        }
        vt.set_palette(new);
        assert_eq!(vt.pal, new);
        assert_eq!(vt.cells[0].fg, new.ansi[1], "red follows the new ansi[1]");
        assert_eq!(vt.cells[0].bg, new.bg, "its ground is the new default");
        assert_eq!(vt.cells[1].fg, 0xFF09_0909, "a truecolor ink outside the palette stays");
        assert_eq!(vt.cells[2].fg, new.fg, "the reset ink is the new default");
        assert_eq!(vt.cells[3].fg, new.fg, "a blank cell follows too");
        assert_eq!(vt.cells[3].bg, new.bg);
        // The pen: the next byte is written in the new defaults.
        vt.feed(b"D");
        assert_eq!(vt.cells[3].ch, 'D');
        assert_eq!(vt.cells[3].fg, new.fg);
        // Idempotent on the same palette.
        vt.set_palette(new);
        assert_eq!(vt.cells[0].fg, new.ansi[1]);
    }

    use super::*;

    // The VT parser is `no_std`+alloc but pure logic -- these host tests
    // (cargo test, std available) drive the byte stream directly. The atlas
    // blit (render.rs) needs a framebuffer + the baked atlas, so it stays
    // proven by the in-guest ls-gfx E2E; the parser is proven here.

    fn feed(vt: &mut Vt, s: &[u8]) {
        vt.feed(s);
    }

    #[test]
    fn the_next_and_the_previous_line_begin_at_the_first_column() {
        let mut vt = Vt::new(10, 6);
        for (seq, at) in [
            (&b"\x1b[4;6H"[..], (5, 3)),
            (b"\x1b[F", (0, 2)),
            (b"\x1b[3C\x1b[2E", (0, 4)),
            (b"\x1b[3C\x1b[E", (0, 5)),
            (b"\x1b[3C\x1b[9E", (0, 5)),
            (b"\x1b[3C\x1b[3F", (0, 2)),
            (b"\x1b[3C\x1b[9F", (0, 0)),
        ] {
            feed(&mut vt, seq);
            assert_eq!((vt.cx, vt.cy), at, "{:?}", core::str::from_utf8(seq));
        }
    }

    #[test]
    fn a_move_by_rows_ends_at_the_margin_that_it_comes_to() {
        // Rows 3 to 6 of 8 scroll. From inside, from above and from below them.
        for (from, up, down) in [(4, 3, 6), (3, 3, 6), (6, 3, 6), (1, 1, 6), (2, 1, 6), (8, 3, 8), (7, 3, 8)] {
            for (seq, to, col) in [("A", up, 5), ("F", up, 1), ("B", down, 5), ("E", down, 1)] {
                let mut vt = Vt::new(10, 8);
                feed(&mut vt, alloc::format!("\x1b[3;6r\x1b[{from};5H\x1b[9{seq}").as_bytes());
                assert_eq!((vt.cy + 1, vt.cx + 1), (to, col), "9{seq} from row {from}");
            }
        }
        // One row at a time it goes as far, and no further.
        let mut vt = Vt::new(10, 8);
        feed(&mut vt, b"\x1b[3;6r\x1b[5;1H\x1b[B\x1b[B\x1b[E");
        assert_eq!(vt.cy, 5);
        feed(&mut vt, b"\x1b[2A\x1b[A\x1b[F");
        assert_eq!(vt.cy, 2);
        // The whole screen again: its edges.
        feed(&mut vt, b"\x1b[r\x1b[5;1H\x1b[9A");
        assert_eq!(vt.cy, 0);
        feed(&mut vt, b"\x1b[9B");
        assert_eq!(vt.cy, 7);
    }

    // The seam format the compositor uses to TELL a producer its theme
    // (HALCYON-THEME 3.1). Round-trip over every shipped palette: a spec that
    // did not decode to what it encoded would silently re-theme a tile.
    #[test]
    fn a_palette_round_trips_through_its_spec() {
        for (name, pal) in THEMES.iter() {
            let spec = palette_to_spec(pal);
            assert_eq!(spec.len(), 18 * 6 + 17, "{name}: 18 fields, 17 commas");
            assert_eq!(
                palette_from_spec(&spec),
                Some(*pal),
                "{name} did not survive the round trip"
            );
        }
    }

    // Total on malformed input: a spec arrives as argv, so every deviation
    // must be a clean None rather than a panic or a half-read palette. The
    // POSITIVE control one variable away proves the refusals are the format's
    // and not a decoder that refuses everything.
    #[test]
    fn a_malformed_spec_is_refused_not_guessed() {
        let good = palette_to_spec(&BONFIRE);
        assert!(palette_from_spec(&good).is_some(), "the control must pass");
        assert_eq!(palette_from_spec(""), None, "empty");
        let short = &good[..good.len() - 1];
        assert_eq!(palette_from_spec(short), None, "short field");
        let seventeen = &good[..good.len() - 7];
        assert_eq!(palette_from_spec(seventeen), None, "17 fields");
        let mut extra = good.clone();
        extra.push_str(",000000");
        assert_eq!(palette_from_spec(&extra), None, "19 fields");
        let mut bad_digit = good.clone();
        bad_digit.replace_range(0..1, "g");
        assert_eq!(palette_from_spec(&bad_digit), None, "non-hex digit");
        assert_eq!(palette_from_spec("112233,,"), None, "empty field");
        // A 7-char field: the length check and the digit check are separate
        // refusals, and this one is all-hex so only the length can catch it.
        let long_field: String = core::iter::repeat("aabbccd")
            .take(18)
            .collect::<Vec<_>>()
            .join(",");
        assert_eq!(palette_from_spec(&long_field), None, "7-char fields");
    }

    // The alpha byte is not part of the wire; a decoded palette is opaque, so
    // a cell born from a spec composites like one born from a const.
    #[test]
    fn a_decoded_palette_is_opaque() {
        let p = palette_from_spec(&palette_to_spec(&PARCHMENT)).unwrap();
        assert_eq!(p.bg >> 24, 0xFF);
        assert_eq!(p.fg >> 24, 0xFF);
        for c in p.ansi {
            assert_eq!(c >> 24, 0xFF, "every ansi slot opaque");
        }
    }

    // Holotype G-4 F1: the deferred-wrap-at-last-row + ESC[1J / ESC[1K case
    // that overran the cell grid (cx == cols -> the mode-1 inclusive bound
    // formed cells[..=len]). A pre-fix build PANICS here; post-fix it erases
    // cleanly. Reachable from any console writer, so this is the regression.
    #[test]
    fn erase_mode1_at_deferred_wrap_last_row_no_oob() {
        let mut vt = Vt::new(8, 4); // cols=8, rows=4
                                    // Move to the last row, then fill the row exactly to the width so the
                                    // cursor lands in the deferred-wrap state cx == cols.
        feed(&mut vt, b"\x1b[4;1H"); // CUP row 4 col 1 -> cy=3, cx=0
        feed(&mut vt, b"abcdefgh"); // 8 chars fill the row; cx now == cols (8)
        assert_eq!(vt.cy, 3);
        assert_eq!(vt.cx, vt.cols); // the deferred-wrap state
                                    // ESC[1J (erase from start of display to cursor inclusive) MUST NOT
                                    // panic. Pre-fix: cur = 3*8 + 8 = 32 == cells.len() -> cells[..=32] OOB.
        feed(&mut vt, b"\x1b[1J");
        // ESC[1K (erase from start of line to cursor inclusive) -- the sibling.
        feed(&mut vt, b"\x1b[4;1H");
        feed(&mut vt, b"abcdefgh");
        feed(&mut vt, b"\x1b[1K");
        // Survived without a panic; the grid is intact (the row was cleared).
        assert_eq!(vt.cells.len(), 32);
    }

    // A ~10-digit CSI numeric parameter: the accumulator's multiply
    // saturates but a plain `+ digit` add overflows u32 -> panic under the
    // shipped overflow-checks profile -> the console (aurora AND halcyond,
    // which share this scanner) dies. One untrusted escape sequence.
    #[test]
    fn csi_param_overflow_does_not_panic() {
        let mut vt = Vt::new(8, 2);
        feed(&mut vt, b"\x1b[9999999999mX"); // huge SGR param, then a printable
        assert_eq!(vt.cells[0].ch, 'X'); // absorbed; the text after survives
    }

    // The classic full-width type-past-the-edge deferred wrap: writing cols+1
    // printables wraps to the next row rather than OOB-ing.
    #[test]
    fn deferred_wrap_writes_next_row() {
        let mut vt = Vt::new(4, 3);
        feed(&mut vt, b"abcd"); // exactly fills row 0; cx == 4 (== cols)
        assert_eq!(vt.cy, 0);
        assert_eq!(vt.cx, vt.cols);
        feed(&mut vt, b"e"); // the wrap: cy -> 1, then write 'e' at (1,0)
        assert_eq!(vt.cy, 1);
        assert_eq!(vt.cx, 1);
        assert_eq!(vt.cells[0].ch, 'a');
        assert_eq!(vt.cells[4].ch, 'e'); // row 1, col 0
    }

    // A malformed / truncated escape sequence must never panic or desync
    // the ground state.
    #[test]
    fn malformed_escapes_do_not_panic() {
        let mut vt = Vt::new(10, 4);
        feed(&mut vt, b"\x1b[999;999H"); // way-out-of-range CUP -> clamped
        assert!(vt.cx < vt.cols && vt.cy < vt.rows);
        feed(&mut vt, b"\x1b["); // truncated CSI
        feed(&mut vt, b"\x1b[38;2;300;400;500m"); // out-of-range truecolor
        feed(&mut vt, b"\x1b]0;title-with-no-terminator"); // unterminated OSC
        feed(&mut vt, b"\xff\xfe"); // stray UTF-8 continuation bytes
        feed(&mut vt, b"x"); // ground state still works
                             // No panic reaching here is the assertion.
    }

    // Alt-screen enter/leave swaps a fresh buffer and restores dims + cursor.
    #[test]
    fn alt_screen_swap_preserves_dims() {
        let mut vt = Vt::new(6, 3);
        feed(&mut vt, b"main");
        feed(&mut vt, b"\x1b[?1049h"); // enter alt: clear + home
        assert_eq!(vt.cx, 0);
        assert_eq!(vt.cells.len(), 18);
        feed(&mut vt, b"alt");
        feed(&mut vt, b"\x1b[?1049l"); // leave: restore
        assert_eq!(vt.cells.len(), 18);
        assert_eq!(vt.cells[0].ch, 'm'); // the main buffer is back
    }

    // A program on the alt screen saves the cursor for itself (a size question, a menu).
    // The main screen's cursor comes back where 1049 left it, also through a resize, which
    // has to keep the main screen's own cursor row in view.
    #[test]
    fn a_cursor_saved_on_the_alt_screen_is_not_the_main_screens() {
        for save in [&b"\x1b[s"[..], &b"\x1b7"[..]] {
            let mut vt = Vt::new(10, 8);
            vt.capture_events = true;
            feed(&mut vt, b"one\r\ntwo\r\nab");
            feed(&mut vt, b"\x1b[?1049h\x1b[?7l\x1b[8;5H");
            feed(&mut vt, save);
            let scrolled = |vt: &mut Vt| {
                core::mem::take(&mut vt.pending).iter().any(|b| matches!(b, Due::Row(..)))
            };
            for rows in [6, 4] {
                vt.resize(10, rows);
                assert!(!scrolled(&mut vt), "three rows fit in {rows}: none goes to the history");
                feed(&mut vt, alloc::format!("\x1b[{rows};5H").as_bytes());
                feed(&mut vt, save);
            }
            feed(&mut vt, b"\x1b[?1049l");
            assert_eq!((vt.cx, vt.cy), (2, 2), "behind the main screen's own text");
            assert!(vt.wrap);
            assert_eq!(vt.cells[0].ch, 'o');
        }
    }

    // Nothing saved on this alt screen yet: a restore goes home, and not to where another
    // screen's cursor was.
    #[test]
    fn a_restore_on_a_fresh_alt_screen_goes_home() {
        let mut vt = Vt::new(10, 8);
        feed(&mut vt, b"one\r\ntwo\x1b[?1049h\x1b[3;3H\x1b[u");
        assert_eq!((vt.cx, vt.cy), (0, 0));
        feed(&mut vt, b"\x1b[3;3H\x1b[s\x1b[?1049l\x1b[?1049h\x1b[5;5H\x1b[u");
        assert_eq!((vt.cx, vt.cy), (0, 0), "nor to what the last program saved");
    }

    // G-5 F5: DECAWM rides the DECSC/DECRC saved-cursor state (DEC
    // STD-070), and the alt-screen switch is an implicit DECSC/DECRC --
    // so a TUI that sets ?7l inside the alt screen (every Kaua app) must
    // NOT leak a wrap-off main screen when it leaves, even if it never
    // emits ?7h itself (the crash-exit shape ut's RESTORE_SCREEN also
    // covers; this makes the terminal correct WITHOUT the backstop).
    #[test]
    fn alt_screen_leave_restores_autowrap() {
        let mut vt = Vt::new(6, 3);
        assert!(vt.wrap);
        feed(&mut vt, b"\x1b[?1049h\x1b[?7l"); // enter alt, wrap off
        assert!(!vt.wrap);
        feed(&mut vt, b"\x1b[?1049l"); // leave WITHOUT ?7h
        assert!(vt.wrap); // the implicit DECRC restored autowrap
                          // The explicit DECSC/DECRC pair carries it too.
        feed(&mut vt, b"\x1b7\x1b[?7l");
        assert!(!vt.wrap);
        feed(&mut vt, b"\x1b8");
        assert!(vt.wrap);
    }

    // #37: DECAWM (?7l) must make the bottom-right cell paintable WITHOUT a
    // scroll. Kaua disables autowrap at enter precisely for this; the
    // pre-fix parser ignored ?7, so painting the last cell armed the
    // deferred wrap and the NEXT glyph line-fed at the bottom row -- a
    // whole-screen scroll per status repaint (the nora artifact cascade).
    #[test]
    fn autowrap_off_bottom_right_paint_does_not_scroll() {
        let mut vt = Vt::new(8, 4);
        feed(&mut vt, b"\x1b[1;1Htop"); // sentinel on row 0
        feed(&mut vt, b"\x1b[?7l"); // kaua's DISABLE_AUTOWRAP
        feed(&mut vt, b"\x1b[4;1Habcdefgh"); // the bottom row THROUGH the last cell
        feed(&mut vt, b"XY"); // more glyphs, no move between: must NOT scroll
        assert_eq!(vt.cells[0].ch, 't', "row 0 intact -- no scroll happened");
        assert_eq!(vt.cy, 3);
        assert_eq!(vt.cx, vt.cols, "sticks at the margin (pending state kept)");
        // The last cell holds the final overprint (VT100 no-autowrap rule).
        assert_eq!(vt.cells[3 * 8 + 7].ch, 'Y');
        // Re-enable: the same sequence wraps + scrolls again (the default).
        feed(&mut vt, b"\x1b[?7h");
        feed(&mut vt, b"\x1b[4;1Habcdefgh");
        feed(&mut vt, b"Z");
        assert_ne!(vt.cells[0].ch, 't', "wrap-on at the bottom row scrolls");
    }

    // cfg-2b: the OSC settings channel -- 7770;aurora payloads land as
    // `key value` lines (BEL and ST both terminate); titles and malformed
    // payloads are swallowed; oversize discards.
    #[test]
    fn osc_settings_channel() {
        let mut vt = Vt::new(10, 4);
        feed(&mut vt, b"\x1b]7770;aurora;theme;parchment\x07"); // BEL
        feed(&mut vt, b"\x1b]7770;aurora;cursor-blink;off\x1b\\"); // ST
        assert_eq!(vt.settings_req.len(), 2);
        assert_eq!(vt.settings_req[0], "theme parchment");
        assert_eq!(vt.settings_req[1], "cursor-blink off");
        vt.settings_req.clear();
        feed(&mut vt, b"\x1b]0;a window title\x07"); // a normal OSC: swallowed
        feed(&mut vt, b"\x1b]7770;aurora;noval\x07"); // no value: ignored
        feed(&mut vt, b"\x1b]7770;aurora;k;v;extra\x07"); // ';' in value: ignored
        assert!(vt.settings_req.is_empty());
        // cfg-3 F1: a CONTROL byte in the value is REJECTED -- an embedded
        // newline was the laundering vector (config::parse re-splits the
        // value on .lines(), so `theme spinifex\nmode 640 480` slipped the
        // compositor-tier `mode` past the single-token allowlist). The
        // whole crafted OSC is dropped; nothing reaches settings_req.
        feed(
            &mut vt,
            b"\x1b]7770;aurora;theme;spinifex\nmode 640 480\x07",
        );
        feed(&mut vt, b"\x1b]7770;aurora;theme\x01;evil\x07"); // control in key
        feed(&mut vt, b"\x1b]7770;aurora;theme;a\rb\x07"); // CR in value
        assert!(
            vt.settings_req.is_empty(),
            "a control byte in an OSC settings key/value must be rejected"
        );
        // Oversize discards; the parser stays in sync after it.
        let mut big = Vec::from(&b"\x1b]7770;aurora;theme;"[..]);
        big.extend(core::iter::repeat(b'x').take(300));
        big.push(0x07);
        feed(&mut vt, &big);
        assert!(vt.settings_req.is_empty());
        feed(&mut vt, b"ok"); // ground state intact
        assert_eq!(vt.cells[0].ch, 'o');
    }

    // The OSD theme switch: exact-match retint across both screens + the SGR
    // state; truecolor survives untouched; a round-trip restores the original
    // colors exactly (the remap is a bijection over the palette slots).
    #[test]
    fn set_theme_remaps_exact_and_spares_truecolor() {
        let mut vt = Vt::new(8, 2);
        feed(&mut vt, b"\x1b[31mrr"); // ansi red (slot 1)
        feed(&mut vt, b"\x1b[38;2;1;2;3mt"); // truecolor
        feed(&mut vt, b"\x1b[0mp"); // default fg
        let (red0, tc, fg0) = (vt.cells[0].fg, vt.cells[2].fg, vt.cells[3].fg);
        assert_eq!(red0, BONFIRE.ansi[1]);
        assert_eq!(fg0, BONFIRE.fg);
        vt.set_theme(1); // parchment
        assert_eq!(vt.cells[0].fg, THEMES[1].1.ansi[1], "ansi slot follows");
        assert_eq!(vt.cells[2].fg, tc, "truecolor untouched");
        assert_eq!(vt.cells[3].fg, THEMES[1].1.fg, "default fg follows");
        assert_eq!(vt.cells[4].bg, THEMES[1].1.bg, "blank bg follows");
        assert!(vt.dirty.iter().all(|d| *d), "theme switch dirties all rows");
        vt.set_theme(0); // round-trip
        assert_eq!(vt.cells[0].fg, red0);
        assert_eq!(vt.cells[3].fg, fg0);
    }

    // #37: DSR 6 (CPR) must be ANSWERED -- kaua's size handshake parks the
    // cursor far and reads the report; an unanswered request strands every
    // Kaua app at its 80x24 fallback inside the real grid.
    #[test]
    fn cpr_reports_the_parked_cursor() {
        let mut vt = Vt::new(128, 36);
        feed(&mut vt, b"\x1b[9999;9999H"); // park far: clamps to (36, 128)
        feed(&mut vt, b"\x1b[6n");
        assert_eq!(vt.reply.as_slice(), b"\x1b[36;128R");
        vt.reply.clear();
        feed(&mut vt, b"\x1b[2;5H\x1b[6n");
        assert_eq!(vt.reply.as_slice(), b"\x1b[2;5R");
    }

    // --- KT-1a-1: DECSTBM scroll regions + DECOM origin mode ---

    #[test]
    fn decstbm_confines_scroll() {
        let mut vt = Vt::new(4, 5);
        feed(
            &mut vt,
            b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2\x1b[4;1H3\x1b[5;1H4",
        );
        feed(&mut vt, b"\x1b[2;4r"); // region 1-based 2;4 -> 0-based [1,3], homes (0,0)
        feed(&mut vt, b"\x1b[4;1H\n"); // cursor to the bottom margin (row 3), LF scrolls the band
        assert_eq!(vt.cells[0].ch, '0'); // row 0: outside the region, untouched
        assert_eq!(vt.cells[16].ch, '4'); // row 4: outside, untouched
        assert_eq!(vt.cells[4].ch, '2'); // row 1 <- old row 2
        assert_eq!(vt.cells[8].ch, '3'); // row 2 <- old row 3
        assert_eq!(vt.cells[12].ch, ' '); // row 3 blanked
    }

    #[test]
    fn decstbm_malformed_resets_full() {
        let mut vt = Vt::new(2, 4);
        feed(&mut vt, b"\x1b[9;99r"); // top=8 out of range -> reset to full [0,3]
        feed(&mut vt, b"\x1b[1;1Ha\x1b[4;1H\n"); // 'a' at (0,0), LF at the last row -> full scroll
        assert_eq!(vt.cells[0].ch, ' '); // 'a' scrolled off the top (proves the region is full)
    }

    #[test]
    fn origin_mode_cup_is_region_relative() {
        let mut vt = Vt::new(4, 6);
        feed(&mut vt, b"\x1b[3;5r"); // region 0-based [2,4]
        feed(&mut vt, b"\x1b[?6h"); // DECOM on (homes to scroll_top = 2)
        feed(&mut vt, b"\x1b[1;1HX"); // origin CUP 1;1 -> row scroll_top(2)
        assert_eq!(vt.cells[8].ch, 'X');
        feed(&mut vt, b"\x1b[99;1HY"); // origin CUP row 99 -> clamped to scroll_bot(4)
        assert_eq!(vt.cells[16].ch, 'Y');
        feed(&mut vt, b"\x1b[?6l\x1b[1;1HZ"); // DECOM off -> absolute, homes (0,0)
        assert_eq!(vt.cells[0].ch, 'Z');
    }

    #[test]
    fn ri_scrolls_region_down_at_top() {
        let mut vt = Vt::new(4, 5);
        feed(
            &mut vt,
            b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2\x1b[4;1H3\x1b[5;1H4",
        );
        feed(&mut vt, b"\x1b[2;4r\x1b[2;1H"); // region [1,3]; cursor to the top margin (row 1)
        feed(&mut vt, b"\x1bM"); // RI at the top margin -> scroll the band down
        assert_eq!(vt.cells[0].ch, '0'); // outside, untouched
        assert_eq!(vt.cells[16].ch, '4'); // outside, untouched
        assert_eq!(vt.cells[4].ch, ' '); // row 1 blanked
        assert_eq!(vt.cells[8].ch, '1'); // row 2 <- old row 1
        assert_eq!(vt.cells[12].ch, '2'); // row 3 <- old row 2
    }

    #[test]
    fn full_screen_lf_scrolls_all_no_decstbm() {
        // Backward-compat with aurora: no DECSTBM -> the whole screen scrolls.
        let mut vt = Vt::new(4, 3);
        feed(&mut vt, b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2\x1b[3;1H\n");
        assert_eq!(vt.cells[0].ch, '1'); // row 0 <- old row 1
        assert_eq!(vt.cells[4].ch, '2'); // row 1 <- old row 2
        assert_eq!(vt.cells[8].ch, ' '); // row 2 blanked
    }

    #[test]
    fn decstbm_resets_on_resize() {
        let mut vt = Vt::new(4, 5);
        feed(&mut vt, b"\x1b[2;4r"); // region [1,3]
        vt.resize(4, 6); // resize -> region resets to full [0,5]
        feed(&mut vt, b"\x1b[1;1Ha\x1b[6;1H\n"); // 'a' at (0,0), LF at the new last row
        assert_eq!(vt.cells[0].ch, ' '); // full-screen scroll -> 'a' gone
    }

    #[test]
    fn su_scrolls_region_up_cursor_unmoved() {
        let mut vt = Vt::new(4, 5);
        feed(
            &mut vt,
            b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2\x1b[4;1H3\x1b[5;1H4",
        );
        feed(&mut vt, b"\x1b[2;4r"); // region 0-based [1,3]; homes cursor to (0,0)
        feed(&mut vt, b"\x1b[3;2H"); // park the cursor at cy=2, cx=1
        feed(&mut vt, b"\x1b[S"); // SU default 1 -> band shifts up, row 3 blanks
        assert_eq!(vt.cells[0].ch, '0'); // outside band, untouched
        assert_eq!(vt.cells[4].ch, '2'); // row 1 <- old row 2
        assert_eq!(vt.cells[8].ch, '3'); // row 2 <- old row 3
        assert_eq!(vt.cells[12].ch, ' '); // row 3 (scroll_bot) blanked
        assert_eq!(vt.cells[16].ch, '4'); // outside band, untouched
        assert_eq!((vt.cy, vt.cx), (2, 1)); // SU never moves the cursor
    }

    #[test]
    fn sd_scrolls_region_down() {
        let mut vt = Vt::new(4, 5);
        feed(
            &mut vt,
            b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2\x1b[4;1H3\x1b[5;1H4",
        );
        feed(&mut vt, b"\x1b[2;4r"); // region [1,3]
        feed(&mut vt, b"\x1b[T"); // SD default 1 -> band shifts down, row 1 blanks
        assert_eq!(vt.cells[0].ch, '0'); // outside, untouched
        assert_eq!(vt.cells[4].ch, ' '); // row 1 (scroll_top) blanked
        assert_eq!(vt.cells[8].ch, '1'); // row 2 <- old row 1
        assert_eq!(vt.cells[12].ch, '2'); // row 3 <- old row 2
        assert_eq!(vt.cells[16].ch, '4'); // outside, untouched
    }

    #[test]
    fn su_huge_count_clears_band_no_hang() {
        // The clamp: a hostile CSI count scrolls at most the band height, which
        // clears the region -- and bounds the loop (no multi-billion iteration).
        let mut vt = Vt::new(4, 5);
        feed(
            &mut vt,
            b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2\x1b[4;1H3\x1b[5;1H4",
        );
        feed(&mut vt, b"\x1b[2;4r"); // region [1,3], height 3
        feed(&mut vt, b"\x1b[999999S"); // clamped to 3 -> whole band cleared
        assert_eq!(vt.cells[0].ch, '0'); // outside, untouched
        assert_eq!(vt.cells[4].ch, ' ');
        assert_eq!(vt.cells[8].ch, ' ');
        assert_eq!(vt.cells[12].ch, ' ');
        assert_eq!(vt.cells[16].ch, '4'); // outside, untouched
    }

    #[test]
    fn sd_five_param_is_highlight_not_scroll() {
        // CSI 1;2;3;4;5 T is xterm highlight mouse tracking (unimplemented),
        // NOT SD -- a 5-param T must not scroll the screen.
        let mut vt = Vt::new(4, 3);
        feed(&mut vt, b"\x1b[1;1HA"); // 'A' at (0,0)
        feed(&mut vt, b"\x1b[1;2;3;4;5T"); // 5 params -> ignored, no scroll
        assert_eq!(vt.cells[0].ch, 'A'); // unmoved
        assert_eq!(vt.cells[4].ch, ' '); // did NOT scroll down into row 1
    }

    #[test]
    fn combining_table_is_sorted() {
        // in_ranges' binary search relies on sorted, non-overlapping ranges;
        // this catches any transcription slip in COMBINING.
        let mut prev: Option<u32> = None;
        for &(a, b) in COMBINING {
            assert!(a <= b, "inverted range {:#x}..{:#x}", a, b);
            if let Some(pv) = prev {
                assert!(a > pv, "range {:#x} not strictly after {:#x}", a, pv);
            }
            prev = Some(b);
        }
    }

    #[test]
    fn a_text_is_as_wide_as_the_cells_that_it_is_drawn_in() {
        for (s, w) in [("", 0), ("abc", 3), ("e\u{301}te\u{301}", 3), ("\u{e9}t\u{e9}", 3), ("\u{65e5}\u{672c}.txt", 8), ("\u{ac00}\u{1112}\u{1161}\u{11ab}", 4)] {
            assert_eq!(str_width(s), w, "{s:?}");
            let mut v = Vt::new(20, 2);
            v.feed(s.as_bytes());
            assert_eq!((v.cx, v.cy), (w, 0), "{s:?}");
        }
    }

    #[test]
    fn char_width_representative_points() {
        assert_eq!(char_width('A'), 1);
        assert_eq!(char_width(' '), 1);
        assert_eq!(char_width('\u{00E9}'), 1); // precomposed 'e-acute' is narrow
        assert_eq!(char_width('\u{0301}'), 0); // combining acute
        assert_eq!(char_width('\u{FE0F}'), 0); // variation selector-16
        assert_eq!(char_width('\u{4E00}'), 2); // CJK ideograph
        assert_eq!(char_width('\u{FF21}'), 2); // fullwidth A
        assert_eq!(char_width('\u{1F600}'), 2); // emoji
        assert_eq!(char_width('\u{1100}'), 2); // Hangul Jamo leading
        assert_eq!(char_width('\u{1161}'), 0); // a vowel joins it
        assert_eq!(char_width('\u{11A8}'), 0); // and so does a final
        assert_eq!(char_width('\u{303F}'), 1); // the Kuhn wide-range exclusion
    }

    #[test]
    fn wide_char_advances_two_and_marks_left() {
        let mut vt = Vt::new(6, 2);
        feed(&mut vt, b"\xe4\xb8\x80"); // U+4E00 CJK (wide)
        assert_eq!(vt.cells[0].ch, '\u{4E00}');
        assert!(vt.cells[0].attrs & ATTR_WIDE != 0); // left half marked wide
        assert_eq!(vt.cells[1].ch, ' '); // blank continuation
        assert_eq!(vt.cells[1].attrs & ATTR_WIDE, 0); // continuation not marked
        assert_eq!(vt.cx, 2); // advanced two columns
    }

    #[test]
    fn wide_char_at_right_margin_wraps_whole() {
        let mut vt = Vt::new(3, 2); // cols = 3
        feed(&mut vt, b"ab"); // cols 0,1; cx = 2 (the last column)
        feed(&mut vt, b"\xe4\xb8\x80"); // wide: can't fit at col 2 -> wrap
        assert_eq!(vt.cells[2].ch, ' '); // col 2 left blank
        assert_eq!(vt.cells[3].ch, '\u{4E00}'); // row 1 col 0
        assert!(vt.cells[3].attrs & ATTR_WIDE != 0);
        assert_eq!(vt.cells[4].ch, ' '); // continuation
        assert_eq!((vt.cy, vt.cx), (1, 2));
    }

    #[test]
    fn wide_char_no_wrap_at_margin_degrades_single() {
        let mut vt = Vt::new(3, 2);
        feed(&mut vt, b"\x1b[?7l"); // DECAWM off
        feed(&mut vt, b"ab"); // cx = 2 at the last column
        feed(&mut vt, b"\xe4\xb8\x80"); // wide, no room, no wrap -> single
        assert_eq!(vt.cells[2].ch, '\u{4E00}'); // placed at the margin
        assert_eq!(vt.cells[2].attrs & ATTR_WIDE, 0); // degraded, not marked wide
        assert_eq!((vt.cy, vt.cx), (0, 2)); // cursor sticks at the margin
        assert_eq!(vt.cells[5].ch, ' '); // nothing spilled onto row 1
    }

    #[test]
    fn combining_mark_takes_no_column() {
        let mut vt = Vt::new(4, 2);
        feed(&mut vt, "q\u{301}".as_bytes()); // no one character for the two: the mark is lost
        assert_eq!((vt.cells[0].ch, vt.cx), ('q', 1));
        feed(&mut vt, b"x"); // lands at col 1, not col 2
        assert_eq!(vt.cells[1].ch, 'x');
    }

    /// The text of the first row, and the column of the cursor.
    fn shown(cols: usize, text: &str) -> (String, usize) {
        let mut vt = Vt::new(cols, 2);
        feed(&mut vt, text.as_bytes());
        let row = vt.cells[..cols].iter().map(|c| c.ch).collect::<String>();
        (String::from(row.trim_end()), vt.cx)
    }

    #[test]
    fn a_mark_and_its_character_are_one() {
        assert_eq!(shown(6, "cafe\u{301}!"), (String::from("caf\u{e9}!"), 5));
        // Two marks, one after the other: Vietnamese in the order that a normalized text has.
        assert_eq!(shown(6, "e\u{323}\u{302}"), (String::from("\u{1ec7}"), 1));
        // A wide character stays wide: kana with its voicing mark, and a syllable from its three parts.
        assert_eq!(shown(6, "\u{304b}\u{3099}x"), (String::from("\u{304c} x"), 3));
        assert_eq!(shown(6, "\u{1112}\u{1161}\u{11ab}x"), (String::from("\u{d55c} x"), 3));
        // In the last column, where the cursor waits to wrap, and in the one that a glyph sticks to.
        assert_eq!(shown(3, "abe\u{301}"), (String::from("ab\u{e9}"), 3));
        assert_eq!(shown(3, "\x1b[?7lab\u{1112}\u{1161}"), (String::from("ab\u{d558}"), 2));
    }

    #[test]
    fn a_mark_belongs_to_what_was_printed_last() {
        for (moved, why) in [
            ("e\r\u{301}", "the cursor went to the start of the line"),
            ("e\x1b[D\u{301}", "one to the left"),
            ("e\x1b[C\u{301}", "one to the right"),
            ("e\x1b7\u{301}", "an escape sequence of two characters"),
            ("e\x08\u{301}", "a backspace"),
            ("\u{301}e", "a mark that came first"),
        ] {
            assert_eq!(shown(6, moved).0, "e", "{why}");
        }
        assert_eq!(shown(6, "e\x1b[1m\u{301}").0, "\u{e9}", "a colour or a weight moves nothing");
        assert_eq!(shown(6, "e\x1b]0;t\x07\u{301}").0, "\u{e9}", "nor does a title");
        let mut vt = Vt::new(6, 2);
        feed(&mut vt, b"abcde");
        vt.resize(3, 2);
        feed(&mut vt, "\u{301}".as_bytes());
        assert!(vt.cells.iter().all(|c| c.ch.is_ascii()), "the cells were laid out again");
    }

    #[test]
    fn a_mark_shows_the_row_again() {
        let mut vt = Vt::new(6, 2);
        feed(&mut vt, b"\r\ne");
        vt.dirty.iter_mut().for_each(|d| *d = false);
        feed(&mut vt, "\u{301}".as_bytes());
        assert_eq!(vt.dirty, [false, true]);
    }

    #[test]
    fn one_character_is_as_wide_as_the_two() {
        assert!(compose::PAIRS.windows(2).all(|w| (w[0].0, w[0].1) < (w[1].0, w[1].1)), "sorted, each pair once");
        assert!(compose::PAIRS.len() > 900);
        let wide = |cp: u32| char_width(char::from_u32(cp).unwrap());
        for &(base, mark, both) in compose::PAIRS {
            assert_eq!((wide(base), wide(mark)), (wide(both), 0), "{base:#x} {mark:#x} {both:#x}");
        }
        let (mut n, mut last) = (0, 0xABFF);
        for l in 0x1100..0x1113 {
            for v in 0x1161..0x1176 {
                let lv = compose::compose(char::from_u32(l).unwrap(), char::from_u32(v).unwrap()).unwrap();
                for t in 0x11A7..0x11C3 {
                    let t = char::from_u32(t).unwrap();
                    let s = if t == '\u{11a7}' { lv } else { compose::compose(lv, t).unwrap() };
                    assert_eq!((s as u32, char_width(s)), (last + 1, 2));
                    (n, last) = (n + 1, s as u32);
                }
            }
        }
        assert_eq!((n, last), (11_172, 0xD7A3), "every syllable, each once");
        for (a, b) in [('\u{1112}', '\u{1160}'), ('\u{1113}', '\u{1161}'), ('\u{1112}', '\u{1176}'), ('\u{d558}', '\u{11a7}'),
                       ('\u{d558}', '\u{11c3}'), ('\u{d55c}', '\u{11ab}'), ('\u{d7a4}', '\u{11a8}'), ('\u{abff}', '\u{11a8}')] {
            assert_eq!(compose::compose(a, b), None, "{a:?} {b:?}");
        }
    }

    #[test]
    fn sgr_italic_dim_blink_strike_tracked() {
        let mut vt = Vt::new(8, 1);
        feed(&mut vt, b"\x1b[3mi"); // italic
        feed(&mut vt, b"\x1b[2md"); // + dim
        feed(&mut vt, b"\x1b[5mb"); // + blink
        feed(&mut vt, b"\x1b[9ms"); // + strike
        assert!(vt.cells[0].attrs & ATTR_ITALIC != 0);
        assert_eq!(
            vt.cells[1].attrs & (ATTR_ITALIC | ATTR_DIM),
            ATTR_ITALIC | ATTR_DIM
        );
        assert!(vt.cells[2].attrs & ATTR_BLINK != 0);
        assert!(vt.cells[3].attrs & ATTR_STRIKE != 0);
        feed(&mut vt, b"\x1b[23m\x1b[25m\x1b[29mR"); // clear italic/blink/strike
        let a = vt.cells[4].attrs;
        assert_eq!(a & (ATTR_ITALIC | ATTR_BLINK | ATTR_STRIKE), 0);
        assert!(a & ATTR_DIM != 0); // dim survives -- only 0/22 clear it
    }

    #[test]
    fn sgr_22_clears_bold_and_dim() {
        let mut vt = Vt::new(4, 1);
        feed(&mut vt, b"\x1b[1m\x1b[2mA"); // bold + dim
        assert_eq!(
            vt.cells[0].attrs & (ATTR_BOLD | ATTR_DIM),
            ATTR_BOLD | ATTR_DIM
        );
        feed(&mut vt, b"\x1b[22mB"); // 22 clears BOTH
        assert_eq!(vt.cells[1].attrs & (ATTR_BOLD | ATTR_DIM), 0);
    }

    #[test]
    fn wide_char_in_narrow_grid_degrades_no_oob() {
        // F1 (P0): a wide glyph in a <2-col grid must degrade to single width,
        // not write the continuation off the row (an OOB abort at the bottom).
        let mut vt = Vt::new(1, 1);
        feed(&mut vt, b"\xe4\xb8\x80"); // U+4E00, wide
        assert_eq!(vt.cells[0].ch, '\u{4E00}');
        assert_eq!(vt.cells[0].attrs & ATTR_WIDE, 0); // degraded, not marked wide
        assert!(vt.cx <= vt.cols); // the invariant ICH/DCH/ECH rely on
                                   // the original abort site: a wide glyph at the bottom row of a 1-col grid
        let mut vt = Vt::new(1, 4);
        feed(&mut vt, b"\x1b[4;1H"); // last row
        feed(&mut vt, b"\xf0\x9f\x98\x80"); // U+1F600 emoji, wide
        feed(&mut vt, b"\x1b[@"); // ICH: cols-cx underflows (panic) if cx>cols
        assert!(vt.cx <= vt.cols);
    }

    #[test]
    fn zero_dimension_grid_is_clamped_not_panic() {
        // F2 (P2): a zero dimension clamps to 1, never underflows at birth.
        let mut vt = Vt::new(1, 0); // rows=0 -> 1
        feed(&mut vt, b"x");
        assert!(!vt.cells.is_empty());
        let mut vt = Vt::new(0, 3); // cols=0 -> 1
        feed(&mut vt, b"\t"); // the cols-1 underflow path
        feed(&mut vt, b"\xe4\xb8\x80"); // wide into a 1-col grid
        assert!(!vt.cells.is_empty());
    }

    #[test]
    fn insert_lines_confined_to_region() {
        // F3 (P1): IL confined to [scroll_top, scroll_bot].
        let mut vt = Vt::new(1, 5);
        feed(
            &mut vt,
            b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2\x1b[4;1H3\x1b[5;1H4",
        );
        feed(&mut vt, b"\x1b[2;4r"); // region 0-based [1,3]
        feed(&mut vt, b"\x1b[2;1H"); // cursor row 1 (inside)
        feed(&mut vt, b"\x1b[L"); // IL 1
        assert_eq!(vt.cells[0].ch, '0'); // outside, untouched
        assert_eq!(vt.cells[1].ch, ' '); // inserted blank
        assert_eq!(vt.cells[2].ch, '1'); // <- old row 1
        assert_eq!(vt.cells[3].ch, '2'); // <- old row 2 (old '3' discarded)
        assert_eq!(vt.cells[4].ch, '4'); // outside, untouched (was corrupted pre-fix)
    }

    #[test]
    fn delete_lines_confined_to_region() {
        let mut vt = Vt::new(1, 5);
        feed(
            &mut vt,
            b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2\x1b[4;1H3\x1b[5;1H4",
        );
        feed(&mut vt, b"\x1b[2;4r"); // region [1,3]
        feed(&mut vt, b"\x1b[2;1H"); // row 1
        feed(&mut vt, b"\x1b[M"); // DL 1
        assert_eq!(vt.cells[0].ch, '0'); // outside
        assert_eq!(vt.cells[1].ch, '2'); // <- old row 2
        assert_eq!(vt.cells[2].ch, '3'); // <- old row 3
        assert_eq!(vt.cells[3].ch, ' '); // scroll_bot blanked
        assert_eq!(vt.cells[4].ch, '4'); // outside, untouched
    }

    #[test]
    fn insert_delete_lines_noop_outside_region() {
        let mut vt = Vt::new(1, 5);
        feed(
            &mut vt,
            b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2\x1b[4;1H3\x1b[5;1H4",
        );
        feed(&mut vt, b"\x1b[2;4r"); // region [1,3]
        feed(&mut vt, b"\x1b[5;1H"); // cursor row 4 (BELOW region)
        feed(&mut vt, b"\x1b[L");
        feed(&mut vt, b"\x1b[M");
        for (i, c) in [b'0', b'1', b'2', b'3', b'4'].iter().enumerate() {
            assert_eq!(vt.cells[i].ch, *c as char); // nothing moved
        }
    }

    #[test]
    fn private_scroll_finals_are_not_scroll() {
        // F5: CSI ? ... S / T are private (sixel) queries, not SU/SD.
        let mut vt = Vt::new(1, 3);
        feed(&mut vt, b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2");
        feed(&mut vt, b"\x1b[?1S"); // private -> ignored
        feed(&mut vt, b"\x1b[?1T"); // private -> ignored
        assert_eq!(vt.cells[0].ch, '0');
        assert_eq!(vt.cells[2].ch, '2'); // unmoved
    }

    // ---- KT-1 boundary-event capture (feed_until) ----

    // Drain every boundary from one feed chunk (capture must be on).
    fn drive(vt: &mut Vt, s: &[u8]) -> Vec<Boundary> {
        let mut pos = 0;
        let mut out = Vec::new();
        while let Some(b) = vt.feed_until(s, &mut pos) {
            out.push(b);
        }
        out
    }

    #[test]
    fn capture_off_feed_until_consumes_all_no_boundaries() {
        // With capture off, feed_until behaves like feed: no boundaries, all
        // bytes consumed, identical cells. The console (aurora) path.
        let mut a = Vt::new(6, 2);
        let mut b = Vt::new(6, 2);
        let seq = b"hi\x07\x1b]0;t\x07\x1b[?1049hx\x1b[?1049l";
        feed(&mut a, seq);
        assert!(drive(&mut b, seq).is_empty()); // capture off by default
        assert_eq!(a.cells, b.cells);
        assert_eq!(a.on_alt, b.on_alt);
    }

    #[test]
    fn bell_is_a_boundary_between_cell_runs() {
        let mut vt = Vt::new(6, 1);
        vt.set_capture_events(true);
        // Manually drive to prove the ORDER: the Bell arrives with 'A' painted
        // and 'B' not yet -- the flush-at-boundary contract.
        let seq = b"A\x07B";
        let mut pos = 0;
        let first = vt.feed_until(seq, &mut pos).unwrap();
        assert_eq!(first, Boundary::Bell);
        assert_eq!(vt.cells[0].ch, 'A');
        assert_eq!(vt.cells[1].ch, ' '); // B not processed yet
        assert!(vt.feed_until(seq, &mut pos).is_none());
        assert_eq!(vt.cells[1].ch, 'B'); // now it is
    }

    // A boundary list as text: each Scroll's row (trailing blanks trimmed)
    // with its wrap flag, and the erase as "ERASED".
    fn erase_trace(bs: &[Boundary]) -> Vec<String> {
        bs.iter()
            .map(|b| match b {
                Boundary::Scroll(row, w) => {
                    let s: String = row.iter().map(|c| c.ch).collect();
                    alloc::format!("{}{}", s.trim_end(), if *w { "+" } else { "" })
                }
                Boundary::ScreenErased => String::from("ERASED"),
                Boundary::AltLeave { cells, .. } => {
                    let s: String = cells.iter().map(|c| c.ch).collect();
                    alloc::format!("ALT-LEAVE {}", s.trim_end())
                }
                other => alloc::format!("{other:?}"),
            })
            .collect()
    }

    fn all_blank(vt: &Vt) -> bool {
        vt.cells.iter().all(|c| c.ch == ' ')
    }

    #[test]
    fn a_whole_screen_erase_hands_its_rows_to_history_before_it_reports() {
        // "cdef" fills row 1, so "gh" autowraps: row 1 continues into row 2.
        // Row 3 was never written and does not travel.
        let mut vt = Vt::new(4, 4);
        vt.set_capture_events(true);
        feed(&mut vt, b"ab\r\ncdefgh");
        assert_eq!(
            erase_trace(&drive(&mut vt, b"\x1b[2J")),
            ["ab", "cdef+", "gh", "ERASED"],
            "the rows the erase removed, in order, then the erase"
        );
        assert!(all_blank(&vt), "and the screen is blank");
        // ED 3 shares ED 2's arm; a blank screen has nothing to hand over.
        feed(&mut vt, b"\x1b[Hx");
        assert_eq!(erase_trace(&drive(&mut vt, b"\x1b[3J")), ["x", "ERASED"]);
        assert_eq!(erase_trace(&drive(&mut vt, b"\x1b[2J")), ["ERASED"]);
    }

    #[test]
    fn the_last_row_handed_over_continues_into_nothing() {
        // Row 0 autowrapped into row 1, then row 1 was erased by EL: the
        // flag still says "continues", but nothing does once the screen is
        // blank, so it travels as a finished line.
        let mut vt = Vt::new(4, 3);
        vt.set_capture_events(true);
        feed(&mut vt, b"abcde\x1b[2K");
        assert!(vt.wrapped[0], "premise: row 0 still reads as continued");
        assert_eq!(erase_trace(&drive(&mut vt, b"\x1b[2J")), ["abcd", "ERASED"]);
    }

    #[test]
    fn a_screen_erased_from_a_rows_first_cell_starts_a_line_there() {
        // "abcd" runs into row 1's "ef"; the row above it is no part of this.
        // EL is for an editor that writes the row again: it stays the rest.
        for (erase, whole) in [
            (&b"\r\x1b[J"[..], true),
            (b"\x1b[D\x1b[J", false),
            (b"\r\x1b[K", false),
            (b"\x1b[2K", false),
        ] {
            let mut vt = Vt::new(4, 4);
            feed(&mut vt, b"0123abcdef");
            assert_eq!(vt.wrapped[..3], [true, true, false], "premise");
            feed(&mut vt, erase);
            assert_eq!(vt.wrapped[..3], [true, !whole, false], "{:?}", String::from_utf8_lossy(erase));
            let above: String = vt.cells[4..8].iter().map(|c| c.ch).collect();
            assert_eq!(above, "abcd", "the row above keeps its cells");
        }
        // On the alternate screen it is that screen's rows.
        let mut vt = Vt::new(4, 4);
        feed(&mut vt, b"abcdef\x1b[?1049h\x1b[Habcdef\r\x1b[J");
        assert!(!vt.wrapped()[0] && vt.main_wrapped()[0]);
    }

    #[test]
    fn blanks_that_went_round_the_edge_are_no_text() {
        // What a prompt does to a line without a line break, in a tagged zone.
        let zone = "\x1b]1936;v1;zone;k=output\x1b\\";
        let after = |said: &str, cols: usize| {
            let mut vt = Vt::new(cols, 4);
            vt.set_capture_events(true);
            drive(&mut vt, alloc::format!("{zone}{said}{}\r", " ".repeat(cols)).as_bytes());
            vt.dirty.fill(false);
            vt
        };
        let mut vt = after("a b", 8);
        assert!(vt.wrapped[0] && vt.cells[3..8].iter().all(|c| c.span != 0), "premise");
        drive(&mut vt, b"\x1b[J");
        let blank = Cell::blank(vt.pal.fg, vt.pal.bg);
        assert!(vt.cells[3..].iter().all(|c| *c == blank));
        assert!(vt.cells[..3].iter().all(|c| c.span != 0), "a blank inside the text is text");
        assert!(vt.dirty[0], "the row above is painted again");
        // So a narrower screen has no row for them.
        vt.resize(4, 4);
        let rows: Vec<String> = vt.cells.chunks(4).map(|r| r.iter().map(|c| c.ch).collect()).collect();
        assert_eq!(rows, ["a b ", "    ", "    ", "    "]);
        assert_eq!(vt.cy, 1);
        // The second half of a wide glyph is no blank, nor is a painted one.
        let mut vt = after("ab\u{4e16}", 4);
        assert!(vt.cells[2].attrs & ATTR_WIDE != 0 && vt.wrapped[0], "premise");
        drive(&mut vt, b"\x1b[J");
        assert!(vt.cells[3].span != 0 && !vt.wrapped[0]);
        let mut vt = after("ab\x1b[41m \x1b[m", 4);
        drive(&mut vt, b"\x1b[J");
        assert!(vt.cells[2].span != 0 && vt.cells[3] == blank);
    }

    #[test]
    fn only_ed2_and_ed3_clear_the_screen() {
        // ED 0 from the first cell and ED 1 through the last cover every
        // cell, yet report nothing: only a clear moves the screen. Each did
        // blank the screen, so the silence is not a no-op's.
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        feed(&mut vt, b"ab\r\ncd");
        assert!(drive(&mut vt, b"\x1b[H\x1b[J").is_empty());
        assert!(
            all_blank(&vt),
            "ED 0 from the first cell blanked the screen"
        );
        feed(&mut vt, b"ab\r\ncd");
        assert!(drive(&mut vt, b"\x1b[2;4H\x1b[1J").is_empty());
        assert!(all_blank(&vt), "ED 1 through the last cell blanked it");
        // ED 3, and DECSED (ED here: no cell is protected), are clears.
        feed(&mut vt, b"\x1b[Hab\r\ncd");
        assert_eq!(
            erase_trace(&drive(&mut vt, b"\x1b[3J")),
            ["ab", "cd", "ERASED"]
        );
        feed(&mut vt, b"\x1b[Hab\r\ncd");
        assert_eq!(
            erase_trace(&drive(&mut vt, b"\x1b[?2J")),
            ["ab", "cd", "ERASED"]
        );
        // A parameter past 3 is ignored, as xterm ignores it.
        feed(&mut vt, b"\x1b[Hab\r\ncd");
        assert!(drive(&mut vt, b"\x1b[4J").is_empty());
        assert_eq!(
            (vt.cells[0].ch, vt.cells[4].ch),
            ('a', 'c'),
            "ED 4 erased nothing"
        );
        // Partial erases report nothing -- and each did erase something, so
        // the silence is not a no-op's.
        feed(&mut vt, b"\x1b[Hab\r\ncd");
        assert!(drive(&mut vt, b"\x1b[2;1H\x1b[J").is_empty());
        assert_eq!(
            (vt.cells[0].ch, vt.cells[4].ch),
            ('a', ' '),
            "ED 0 erased row 1 only"
        );
        feed(&mut vt, b"\x1b[2;1Hcd");
        assert!(drive(&mut vt, b"\x1b[1;2H\x1b[1J").is_empty());
        assert_eq!(
            (vt.cells[1].ch, vt.cells[4].ch),
            (' ', 'c'),
            "ED 1 erased to (0,1) only"
        );
    }

    #[test]
    fn a_line_editor_redrawing_from_the_top_after_a_clear_files_nothing() {
        // `clear`, ut's prompt at the top-left, then the redraw ut makes on
        // every keystroke: `\r ESC[J` from the prompt block's top.
        let mut vt = Vt::new(20, 4);
        vt.set_capture_events(true);
        feed(&mut vt, b"% clear\r\n");
        assert_eq!(
            erase_trace(&drive(&mut vt, b"\x1b[H\x1b[2J\x1b[3J% ")),
            ["% clear", "ERASED", "ERASED"]
        );
        for typed in ["% l", "% la", "% lan"] {
            let mut redraw = b"\r\x1b[J".to_vec();
            redraw.extend_from_slice(typed.as_bytes());
            assert!(
                drive(&mut vt, &redraw).is_empty(),
                "the redraw of {typed:?} filed nothing"
            );
        }
        let top: String = vt.cells[..5].iter().map(|c| c.ch).collect();
        assert_eq!(top, "% lan", "and the redraws did draw");
    }

    #[test]
    fn a_restarted_top_row_reports_before_the_next_row_leaves() {
        // "abcdefghij" on 4x2 scrolls "abcd" off and row 0 ("efgh")
        // continues it; "XY" at the home position restarts row 0.
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        assert_eq!(
            erase_trace(&drive(&mut vt, b"abcdefghij\x1b[HXY\x1b[2J")),
            ["abcd+", "TopRestart", "XYgh", "ij", "ERASED"]
        );
        // Only the edge reports: a second restart, or one with nothing
        // held above row 0, is silent.
        assert!(drive(&mut vt, b"\x1b[HZ").is_empty());
        // And with capture off nothing is reported at all.
        let mut off = Vt::new(4, 2);
        assert!(drive(&mut off, b"abcdefghij\x1b[HXY\x1b[2J").is_empty());
    }

    #[test]
    fn a_reset_erases_like_ed2_and_an_alt_screen_erase_reports_nothing() {
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        feed(&mut vt, b"ab\r\ncd");
        assert_eq!(
            erase_trace(&drive(&mut vt, b"\x1bc")),
            ["ab", "cd", "ERASED"]
        );
        // The alt screen has no history and no pin: an erase there hands
        // nothing over and reports nothing -- though it did blank the alt
        // grid (the positive control).
        feed(&mut vt, b"\x1b[?1049hxy");
        assert!(drive(&mut vt, b"\x1b[2J").is_empty());
        assert!(all_blank(&vt), "ED 2 blanked the alt grid");
    }

    #[test]
    fn a_reset_on_the_alt_screen_returns_to_the_main_screen_and_erases_it() {
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        feed(&mut vt, b"ab\r\ncd\x1b[?1049hxy");
        assert!(vt.on_alt, "premise: a TUI holds the alt screen");
        assert_eq!(
            erase_trace(&drive(&mut vt, b"\x1bc")),
            ["ALT-LEAVE ab  cd", "ab", "cd", "ERASED"],
            "the main screen comes back, then leaves for history like ED 2's"
        );
        assert!(!vt.on_alt, "the reset left the alt screen");
        assert!(all_blank(&vt), "and blanked the main screen");
        assert_eq!((vt.cx, vt.cy), (0, 0));
    }

    #[test]
    fn a_reset_restores_autowrap_and_forgets_the_saved_cursor() {
        let mut vt = Vt::new(4, 2);
        // Autowrap off, the cursor saved at column 2 of row 1 -- and DECSC
        // saved the wrap-off with it.
        feed(&mut vt, b"\x1b[?7l\x1b[2;3H\x1b7\x1bc");
        feed(&mut vt, b"abcde");
        assert_eq!(vt.cells[4].ch, 'e', "autowrap is on again");
        feed(&mut vt, b"\x1b8");
        assert_eq!((vt.cx, vt.cy), (0, 0), "DECRC finds no saved position");
        feed(&mut vt, b"wxyz!");
        assert_eq!(vt.cells[4].ch, '!', "nor a saved autowrap-off");
    }

    /// The byte that leaves can go on to change the main screen (a reset
    /// erases it), so AltLeave carries the screen as it stood at the leave:
    /// here row 0 still continues the row that scrolled off before the TUI.
    #[test]
    fn a_reset_on_the_alt_screen_carries_the_main_screen_as_it_stood() {
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        let before = drive(&mut vt, b"abcdef\r\n\x1b[?1049h");
        assert_eq!(
            erase_trace(&before)[0],
            "abcd+",
            "premise: a wrapped row left"
        );
        let bs = drive(&mut vt, b"\x1bc");
        match &bs[0] {
            Boundary::AltLeave {
                wrapped,
                cursor,
                top_continues,
                ..
            } => {
                assert!(*top_continues, "row 0 still continued it at the leave");
                assert_eq!(wrapped, &vec![false, false]);
                assert_eq!(
                    *cursor,
                    (0, 1),
                    "the main cursor, before the reset homed it"
                );
            }
            other => panic!("expected AltLeave, got {other:?}"),
        }
        assert!(!vt.top_continues(), "the reset then restarted row 0");
        assert_eq!(
            erase_trace(&bs[1..]),
            ["ef", "TopRestart", "ERASED"],
            "row 0 leaves for history before the restart is reported"
        );
    }

    /// On a one-row screen the glyph an autowrap carries onto row 0 is the
    /// continuation of the row that just scrolled off, not a restart.
    #[test]
    fn an_autowrap_onto_row_zero_continues_the_row_that_left() {
        let mut vt = Vt::new(4, 1);
        vt.set_capture_events(true);
        assert_eq!(erase_trace(&drive(&mut vt, b"abcde")), ["abcd+"]);
        assert!(vt.top_continues());
        // A glyph put at row 0's first cell any other way still restarts it.
        assert_eq!(erase_trace(&drive(&mut vt, b"\rX")), ["TopRestart"]);
        // A wide glyph that cannot fit the row's last cell wraps whole, and is
        // the continuation too.
        let mut vt = Vt::new(4, 1);
        vt.set_capture_events(true);
        assert_eq!(
            erase_trace(&drive(&mut vt, "abc\u{4e2d}".as_bytes())),
            ["abc+"]
        );
        assert!(vt.top_continues());
    }

    #[test]
    fn a_scroll_then_an_erase_keep_stream_order() {
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        assert_eq!(
            erase_trace(&drive(&mut vt, b"a\r\nb\r\nc\x1b[2J")),
            ["a", "b", "c", "ERASED"],
            "the line that scrolled, then the screen the erase removed"
        );
    }

    #[test]
    fn the_erase_changes_no_cell_the_console_path_sees() {
        // Capture changes what is REPORTED, never the grid: the console
        // renderer (capture off) must see byte-identical cells.
        let seq = b"ab\r\ncdefgh\x1b[2Jx\x1b[H\x1b[Jy\x1bcz\x1b[3J\x1b[?1049hq\x1bcw";
        let mut on = Vt::new(4, 4);
        on.set_capture_events(true);
        let mut off = Vt::new(4, 4);
        let _ = drive(&mut on, seq);
        assert!(
            drive(&mut off, seq).is_empty(),
            "capture off reports nothing"
        );
        assert_eq!(on.cells, off.cells);
        assert_eq!((on.cx, on.cy), (off.cx, off.cy));
        assert_eq!((on.on_alt, off.on_alt), (false, false));
    }

    #[test]
    fn title_osc_forwarded_raw() {
        let mut vt = Vt::new(6, 1);
        vt.set_capture_events(true);
        assert_eq!(
            drive(&mut vt, b"\x1b]0;hi\x07"),
            vec![Boundary::Osc {
                serial: 0,
                body: b"0;hi".to_vec()
            }]
        );
        // OSC 2 (title) via ST terminator.
        assert_eq!(
            drive(&mut vt, b"\x1b]2;t\x1b\\"),
            vec![Boundary::Osc {
                serial: 0,
                body: b"2;t".to_vec()
            }]
        );
    }

    #[test]
    fn beacon_frames_stamp_cells_with_the_span_serial() {
        // H-4d: cells before any frame carry 0; a Beacon frame advances the
        // serial and every later cell carries it; a title OSC does not
        // advance it; a scroll keeps the stamp on the scrolled row.
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        let b = drive(
            &mut vt,
            b"ab\x1b]1936;v1;obj;type=path;ref=/x\x1b\\cd\x1b]0;t\x1b\\",
        );
        assert_eq!(
            b,
            vec![
                Boundary::Osc {
                    serial: 1,
                    body: b"1936;v1;obj;type=path;ref=/x".to_vec()
                },
                Boundary::Osc {
                    serial: 0,
                    body: b"0;t".to_vec()
                }
            ]
        );
        let row0: Vec<u32> = vt.cells[..4].iter().map(|c| c.span).collect();
        assert_eq!(
            row0,
            vec![0, 0, 1, 1],
            "a, b before the frame; c, d after it"
        );
        // The close frame is serial 2; `e` wraps onto row 1, the line feed
        // scrolls row 0 off (its stamps ride along), `f` lands on row 1.
        let b = drive(&mut vt, b"\x1b]1936;v1;/obj\x1b\\e\r\nf");
        assert!(matches!(b[0], Boundary::Osc { serial: 2, .. }));
        let scrolled: Vec<u32> = b
            .iter()
            .filter_map(|x| match x {
                Boundary::Scroll(cells, _) => Some(cells.iter().map(|c| c.span).collect::<Vec<_>>()),
                _ => None,
            })
            .next()
            .expect("row 0 scrolled off");
        assert_eq!(scrolled, vec![0, 0, 1, 1]);
        assert_eq!(vt.cells[0].span, 2, "e (after the close frame)");
        assert_eq!(vt.cells[4].span, 2, "f (no frame between)");
        assert_eq!(vt.cells[1].span, 0, "a fill blank carries no span");
    }

    #[test]
    fn osc1936_forwarded_raw() {
        let mut vt = Vt::new(6, 1);
        vt.set_capture_events(true);
        assert_eq!(
            drive(&mut vt, b"\x1b]1936;v1;zone;k=prompt\x1b\\"),
            vec![Boundary::Osc {
                serial: 1,
                body: b"1936;v1;zone;k=prompt".to_vec()
            }]
        );
    }

    #[test]
    fn config_7770_consumed_not_forwarded() {
        let mut vt = Vt::new(6, 1);
        vt.set_capture_events(true);
        // The aurora config channel is consumed in-parser, never surfaced.
        assert!(drive(&mut vt, b"\x1b]7770;aurora;theme;dark\x07").is_empty());
        assert_eq!(vt.settings_req, vec![String::from("theme dark")]);
    }

    #[test]
    fn scroll_off_captures_the_leaving_row() {
        let mut vt = Vt::new(4, 2); // cols=4, rows=2, full-screen scroll region
        vt.set_capture_events(true);
        // Row 0 = "top!", row 1 = "bot!", cursor at bottom, then LF scrolls.
        let bs = drive(&mut vt, b"\x1b[1;1Htop!\x1b[2;1Hbot!\x1b[2;1H\n");
        assert_eq!(bs.len(), 1);
        match &bs[0] {
            Boundary::Scroll(row, _) => {
                let s: String = row.iter().map(|c| c.ch).collect();
                assert_eq!(s, "top!");
            }
            other => panic!("expected Scroll, got {other:?}"),
        }
        // Post-scroll: "bot!" is now the top row, bottom blanked.
        assert_eq!(vt.cells[0].ch, 'b');
    }

    #[test]
    fn scroll_off_carries_the_soft_wrap_flag() {
        // A row that ended by AUTOWRAP scrolls off wrapped=true; a row that
        // ended by an explicit LF scrolls off wrapped=false -- the per-row
        // flag halcyond rejoins soft-wrapped logical lines with (PL-3).
        // Soft: "abcd" fills row 0, "e" autowraps -> wrapped[0]=true; the LF
        // at the bottom then scrolls "abcd" off.
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        let bs = drive(&mut vt, b"abcdef\n");
        assert_eq!(bs.len(), 1);
        match &bs[0] {
            Boundary::Scroll(row, wrapped) => {
                let s: String = row.iter().map(|c| c.ch).collect();
                assert_eq!(s, "abcd");
                assert!(*wrapped, "an autowrapped row scrolls off wrapped=true");
            }
            other => panic!("expected Scroll, got {other:?}"),
        }
        // Hard: "ab" then LF (no autowrap); a second LF scrolls "ab" off.
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        let bs = drive(&mut vt, b"ab\ncd\n");
        assert_eq!(bs.len(), 1);
        match &bs[0] {
            Boundary::Scroll(row, wrapped) => {
                let s: String = row.iter().map(|c| c.ch).collect();
                assert_eq!(s.trim_end(), "ab");
                assert!(!*wrapped, "an LF-terminated row scrolls off wrapped=false");
            }
            other => panic!("expected Scroll, got {other:?}"),
        }
    }

    #[test]
    fn region_scroll_emits_no_scrolloff() {
        let mut vt = Vt::new(2, 4);
        vt.set_capture_events(true);
        // DECSTBM rows 2..4 (1-based) -> top margin != 0: a region scroll
        // discards its top line (xterm) and must NOT surface a Scroll boundary.
        feed(&mut vt, b"\x1b[2;4r"); // set region; also homes to origin
        feed(&mut vt, b"\x1b[2;1HA\x1b[3;1HB\x1b[4;1HC"); // rows 1,2,3 = A,B,C
        feed(&mut vt, b"\x1b[4;1H"); // cursor to the region's bottom
        let bs = drive(&mut vt, b"\n"); // one region scroll
                                        // Positive control: the scroll DID happen (row 2 'B' shifted into row 1),
                                        // so the absence of a Scroll boundary is meaningful, not vacuous.
        assert_eq!(vt.cells[2].ch, 'B'); // row 1 (index 1*cols=2) now holds 'B'
        assert!(
            bs.iter().all(|b| !matches!(b, Boundary::Scroll(..))),
            "{bs:?}"
        );
    }

    #[test]
    fn alt_enter_and_leave_carry_the_main_buffer() {
        let mut vt = Vt::new(6, 3);
        vt.set_capture_events(true);
        let bs = drive(&mut vt, b"main\x1b[?1049halt\x1b[?1049l");
        assert_eq!(bs.len(), 2);
        match &bs[0] {
            Boundary::AltEnter(outgoing, cursor) => {
                assert_eq!(outgoing[0].ch, 'm'); // outgoing main
                assert_eq!(*cursor, (4, 0)); // main cursor (cx=4 after "main", cy=0)
            }
            other => panic!("expected AltEnter, got {other:?}"),
        }
        match &bs[1] {
            Boundary::AltLeave { cells, .. } => assert_eq!(cells[0].ch, 'm'), // restored main
            other => panic!("expected AltLeave, got {other:?}"),
        }
    }

    #[test]
    fn bulk_su_emits_one_scroll_per_row_bounded() {
        let mut vt = Vt::new(2, 3);
        vt.set_capture_events(true);
        feed(&mut vt, b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2"); // rows "0","1","2"
        let bs = drive(&mut vt, b"\x1b[9S"); // SU 9, bounded to band (3)
        let rows: Vec<char> = bs
            .iter()
            .filter_map(|b| match b {
                Boundary::Scroll(r, _) => Some(r[0].ch),
                _ => None,
            })
            .collect();
        assert_eq!(rows, vec!['0', '1', '2']); // exactly the band, in order
    }

    #[test]
    fn decckm_app_cursor_tracks_and_ris_resets() {
        let mut vt = Vt::new(4, 2);
        assert!(!vt.app_cursor());
        feed(&mut vt, b"\x1b[?1h"); // DECCKM set (application cursor keys)
        assert!(vt.app_cursor());
        feed(&mut vt, b"\x1b[?1l"); // reset
        assert!(!vt.app_cursor());
        feed(&mut vt, b"\x1b[?1h\x1bc"); // set, then RIS
        assert!(!vt.app_cursor()); // RIS cleared it
    }

    #[test]
    fn feed_until_resumes_a_split_osc_across_calls() {
        let mut vt = Vt::new(6, 1);
        vt.set_capture_events(true);
        // The OSC is split across two slices; parser state persists in self, so
        // the boundary surfaces once, whole, from the second slice.
        let mut pos = 0;
        assert!(vt.feed_until(b"\x1b]0;h", &mut pos).is_none()); // slice 1: no terminator yet
        let mut pos2 = 0;
        let got = vt.feed_until(b"i\x07", &mut pos2).unwrap();
        assert_eq!(
            got,
            Boundary::Osc {
                serial: 0,
                body: b"0;hi".to_vec()
            }
        );
    }

    // ---- The reflowing resize (the split-tour garble at 200%) ----

    /// The screen's logical lines as strings: soft-wrapped rows joined by
    /// their flags, each line's trailing blanks trimmed -- what a consumer
    /// that rejoins rows (halcyond's transcript) reads off the grid.
    fn lines_of(vt: &Vt) -> Vec<String> {
        let mut out = Vec::new();
        let mut cur = String::new();
        for r in 0..vt.rows {
            cur.extend(vt.cells[r * vt.cols..(r + 1) * vt.cols].iter().map(|c| c.ch));
            if !vt.wrapped()[r] {
                out.push(String::from(cur.trim_end()));
                cur.clear();
            }
        }
        if !cur.is_empty() {
            out.push(String::from(cur.trim_end()));
        }
        while out.last().is_some_and(|l| l.is_empty()) {
            out.pop();
        }
        out
    }

    const TOUR: &str = "Super+H / Super+V split, Super+F zooms; halcyon layout save <name> \
keeps an arrangement, and $HOME/lib/halcyon.rc runs at every login (an empty one skips this welcome).";

    #[test]
    fn a_column_shrink_re_cuts_a_soft_wrapped_line_instead_of_cropping_it() {
        // The compose gate's 200% capture: the welcome tour printed into a
        // 105-column split at 1.0 (two rows), then Super+= x4 halved the grid
        // to 52 columns. The old crop kept 52 cells of each row AND the
        // first row's wrap flag, so the consumer's join read "...halcyon
        // layo" + "lcyon.rc runs at every login (an empty one skips thi" --
        // the pill `layolcyon.rc` and a lost clause. A reflow re-cuts the
        // line at 52: every cell survives, in order.
        let mut vt = Vt::new(105, 8);
        feed(&mut vt, TOUR.as_bytes());
        feed(&mut vt, b"\r\n");
        assert_eq!(lines_of(&vt), alloc::vec![String::from(TOUR)]);
        assert!(vt.wrapped()[0] && !vt.wrapped()[1]);
        vt.resize(52, 8);
        let n = TOUR.chars().count();
        let rows = n.div_ceil(52);
        assert_eq!(lines_of(&vt)[0], TOUR, "every cell of the line survives the shrink");
        for r in 0..rows - 1 {
            assert!(vt.wrapped()[r], "row {r} is a non-final row of the line");
        }
        assert!(!vt.wrapped()[rows - 1], "the last row of the line ends it");
        assert_eq!((vt.cx, vt.cy), (0, rows), "the cursor sits on the row after the line");
        // The crop's tell, spelled out: neither garbled run exists.
        let text = lines_of(&vt).join("\n");
        assert!(!text.contains("layolcyon"), "{text}");
        assert!(text.contains("keeps an arrangement, and"), "{text}");
    }

    #[test]
    fn a_column_grow_re_joins_the_rows_of_a_soft_wrapped_line() {
        // The same line printed into the narrow grid, then widened: the
        // four rows become two (105 + 63), the flags follow, the cursor
        // lands on the row after the line.
        let mut vt = Vt::new(52, 8);
        feed(&mut vt, TOUR.as_bytes());
        feed(&mut vt, b"\r\n");
        assert_eq!((vt.cx, vt.cy), (0, 4));
        vt.resize(105, 8);
        assert_eq!(lines_of(&vt)[0], TOUR);
        assert!(vt.wrapped()[0] && !vt.wrapped()[1]);
        assert_eq!((vt.cx, vt.cy), (0, 2));
        // And back: a round trip is the identity on the cells.
        vt.resize(52, 8);
        assert_eq!(lines_of(&vt)[0], TOUR);
        assert_eq!((vt.cx, vt.cy), (0, 4));
    }

    #[test]
    fn hard_wrapped_rows_stay_separate_lines_across_a_reflow() {
        // An explicit LF ends a line; a reflow never joins two of them,
        // narrower or wider.
        let mut vt = Vt::new(8, 4);
        feed(&mut vt, b"ab\r\ncd\r\n");
        vt.resize(2, 4);
        assert_eq!(lines_of(&vt), alloc::vec!["ab", "cd"]);
        assert!(vt.wrapped().iter().all(|w| !w));
        assert_eq!((vt.cx, vt.cy), (0, 2));
        vt.resize(20, 4);
        assert_eq!(lines_of(&vt), alloc::vec!["ab", "cd"]);
        assert_eq!((vt.cx, vt.cy), (0, 2));
    }

    #[test]
    fn the_cursor_keeps_its_logical_cell_through_a_reflow() {
        // A prompt with typed input, the cursor after the last glyph: the
        // cursor's LOGICAL offset in its line is what survives, whatever
        // row/column the new width puts it on.
        let mut vt = Vt::new(10, 4);
        feed(&mut vt, b"prompt> abc");
        assert_eq!((vt.cx, vt.cy), (1, 1));
        vt.resize(6, 4);
        assert_eq!(lines_of(&vt)[0], "prompt> abc");
        assert_eq!((vt.cx, vt.cy), (5, 1), "offset 11 at width 6 = row 1, col 5");
        vt.resize(20, 4);
        assert_eq!((vt.cx, vt.cy), (11, 0));
        // A cursor parked past the content (CUP onto the padding) keeps its
        // distance where the row allows it and clamps where it does not --
        // and a clamp is lossy, as xterm's is.
        let mut vt = Vt::new(10, 2);
        feed(&mut vt, b"ab\x1b[1;8H"); // 'ab', cursor at col 7
        vt.resize(20, 2);
        assert_eq!((vt.cx, vt.cy), (7, 0), "5 past the content, kept");
        vt.resize(5, 2);
        assert_eq!((vt.cx, vt.cy), (4, 0), "clamped into the 5-column row");
        vt.resize(10, 2);
        assert_eq!((vt.cx, vt.cy), (4, 0), "the clamped distance (2) is what survives");
    }

    #[test]
    fn the_deferred_wrap_cursor_survives_a_reflow() {
        // A row filled exactly leaves the cursor PAST its last column (the
        // next glyph wraps). Re-cut at a width that divides the line, the
        // cursor is again past the last column of the new final row.
        let mut vt = Vt::new(4, 2);
        feed(&mut vt, b"abcd");
        assert_eq!((vt.cx, vt.cy), (4, 0));
        vt.resize(2, 2);
        assert_eq!(lines_of(&vt), alloc::vec!["abcd"]);
        assert!(vt.wrapped()[0] && !vt.wrapped()[1]);
        assert_eq!((vt.cx, vt.cy), (2, 1), "deferred: cx == cols on the final row");
        // The next glyph wraps exactly as it would have on a fresh grid.
        feed(&mut vt, b"e");
        assert_eq!(lines_of(&vt), alloc::vec!["cde"], "'ab' scrolled off; the line continues");
        assert!(vt.wrapped()[0]);
        assert_eq!((vt.cx, vt.cy), (1, 1));
    }

    #[test]
    fn a_shrink_scrolls_the_rows_it_slides_past_off_the_top_in_order() {
        // The cursor anchor: what the window slides past is history, emitted
        // as Scroll boundaries in screen order -- the reflowed rows, with
        // their flags -- and the top flag names the row above the new row 0.
        let mut vt = Vt::new(8, 3);
        vt.set_capture_events(true);
        feed(&mut vt, b"abcdefghij\r\nxy");
        assert_eq!((vt.cx, vt.cy), (2, 2));
        assert!(!vt.top_continues());
        vt.resize(4, 3);
        // "abcdefghij" -> abcd|efgh|ij, "xy": four rows; the cursor's row 3
        // needs a slide of one, so "abcd" (wrapped) leaves.
        let bs = drive(&mut vt, b"");
        assert_eq!(bs.len(), 1);
        match &bs[0] {
            Boundary::Scroll(row, wrapped) => {
                let s: String = row.iter().map(|c| c.ch).collect();
                assert_eq!(s, "abcd");
                assert!(*wrapped, "the row that left continues into the new row 0");
            }
            other => panic!("expected Scroll, got {other:?}"),
        }
        assert_eq!(lines_of(&vt), alloc::vec!["efghij", "xy"]);
        assert!(vt.wrapped()[0] && !vt.wrapped()[1] && !vt.wrapped()[2]);
        assert_eq!((vt.cx, vt.cy), (2, 2));
        assert!(vt.top_continues(), "row 0 continues the scrolled-off 'abcd'");
        // A hard-wrapped row leaving the top clears it.
        let mut vt = Vt::new(8, 4);
        vt.set_capture_events(true);
        feed(&mut vt, b"one\r\ntwo\r\nthree\r\nfour");
        vt.resize(8, 2);
        let bs = drive(&mut vt, b"");
        let rows: Vec<String> = bs
            .iter()
            .map(|b| match b {
                Boundary::Scroll(row, _) => String::from(row.iter().map(|c| c.ch).collect::<String>().trim_end()),
                other => panic!("expected Scroll, got {other:?}"),
            })
            .collect();
        assert_eq!(rows, alloc::vec!["one", "two"]);
        assert_eq!(lines_of(&vt), alloc::vec!["three", "four"]);
        assert_eq!((vt.cx, vt.cy), (4, 1));
        assert!(!vt.top_continues());
    }

    #[test]
    fn top_continues_follows_the_row_above_row_zero() {
        // Set by a full-screen scroll that pushes a WRAPPED row off; kept
        // while row 0 still holds its continuation; cleared the moment row
        // 0 restarts as a line of its own.
        let arm = |bytes: &[u8]| -> Vt {
            let mut vt = Vt::new(4, 2);
            vt.set_capture_events(true);
            // "abcd" fills row 0 (wrapped), "ef" on row 1; the LF at the
            // bottom scrolls "abcd" off: row 0 = "ef" continues it.
            drive(&mut vt, b"abcdef\r\n");
            assert!(vt.top_continues(), "a wrapped row scrolled off");
            drive(&mut vt, bytes);
            vt
        };
        assert!(arm(b"x").top_continues(), "a glyph on row 1 changes nothing");
        assert!(arm(b"\x1b[1;3Hz").top_continues(), "a glyph mid-row 0 overwrites, never restarts");
        assert!(!arm(b"\x1b[Hz").top_continues(), "a glyph at (0,0) restarts row 0");
        assert!(!arm(b"\x1b[2J").top_continues(), "ED 2");
        assert!(!arm(b"\x1b[1J").top_continues(), "ED 1 reaches row 0's first cell");
        assert!(arm(b"\x1b[J").top_continues(), "ED 0 from row 1 leaves row 0 alone");
        assert!(!arm(b"\x1b[H\x1b[J").top_continues(), "ED 0 from (0,0) erases row 0");
        assert!(!arm(b"\x1b[H\x1b[2K").top_continues(), "EL 2 on row 0");
        assert!(!arm(b"\x1b[H\x1b[K").top_continues(), "EL 0 from column 0 of row 0");
        assert!(arm(b"\x1b[1;2H\x1b[K").top_continues(), "EL 0 from column 1 keeps row 0's head");
        assert!(!arm(b"\x1b[H\x1b[L").top_continues(), "IL at row 0 (row 0 is now blank)");
        assert!(!arm(b"\x1b[H\x1b[M").top_continues(), "DL at row 0 (the continuation is gone)");
        assert!(!arm(b"\x1b[H\x1bM").top_continues(), "RI at the top scrolls down: row 0 blank");
        assert!(!arm(b"\x1bc").top_continues(), "RIS");
        assert!(!arm(b"\r\n").top_continues(), "the next scroll pushes a HARD row off");
        // The alt screen has no history: the accessor reads false there and
        // the main's flag waits underneath.
        let mut vt = arm(b"\x1b[?1049h");
        assert!(!vt.top_continues());
        drive(&mut vt, b"\x1b[Hq\x1b[2J"); // the TUI paints row 0 + clears
        drive(&mut vt, b"\x1b[?1049l");
        assert!(vt.top_continues(), "the main's flag is untouched by alt-screen traffic");
    }

    #[test]
    fn a_reflow_keeps_or_rederives_top_continues() {
        // Row 0 stays the same line's start when nothing slides past
        // (kept); when the anchor slides rows off, the last one's flag is
        // the new answer.
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        drive(&mut vt, b"abcdef\r\n");
        assert!(vt.top_continues());
        vt.resize(8, 2); // "ef" fits row 0 still
        assert!(vt.top_continues(), "the grow slid nothing past");
        assert_eq!(lines_of(&vt), alloc::vec!["ef"]);
        // A shrink whose slide pushes the continuation itself off: row 0 is
        // then a hard-wrapped line -> false.
        let mut vt = Vt::new(8, 3);
        vt.set_capture_events(true);
        // "abcdefgh" (wrapped) scrolls off while feeding: row 0 = "ij"
        // continues it.
        drive(&mut vt, b"abcdefghij\r\nx\r\ny");
        assert_eq!(lines_of(&vt), alloc::vec!["ij", "x", "y"]);
        assert!(vt.top_continues());
        assert_eq!((vt.cx, vt.cy), (1, 2));
        vt.resize(4, 2);
        // ij|x|y: the cursor row 2 needs a slide of 1 -> "ij" leaves, a
        // final row: the row above the new row 0 does not continue.
        let bs = drive(&mut vt, b"");
        assert_eq!(bs.len(), 1);
        assert!(matches!(&bs[0], Boundary::Scroll(_, false)));
        assert_eq!(lines_of(&vt), alloc::vec!["x", "y"]);
        assert!(!vt.top_continues());
    }

    #[test]
    fn the_main_screen_reflows_beneath_the_alt_screen() {
        // A resize while a fullscreen TUI shows: the alt buffer crops (the
        // TUI repaints on WINCH), the main underneath re-cuts, and alt-leave
        // restores a whole main screen with its cursor on its cell.
        let mut vt = Vt::new(10, 4);
        feed(&mut vt, b"prompt> abc");
        feed(&mut vt, b"\x1b[?1049h");
        feed(&mut vt, b"TUI");
        vt.resize(6, 4);
        assert!(vt.on_alt);
        assert_eq!(lines_of(&vt)[0], "TUI", "the alt screen is cropped, not re-cut");
        feed(&mut vt, b"\x1b[?1049l");
        assert_eq!(lines_of(&vt)[0], "prompt> abc");
        assert!(vt.wrapped()[0] && !vt.wrapped()[1]);
        assert_eq!((vt.cx, vt.cy), (5, 1));
    }

    #[test]
    fn a_wide_glyph_moves_whole_across_a_reflowed_row() {
        // put_char never splits a double-width glyph at the margin; neither
        // does the re-cut: the pair moves to the next row and the row it
        // left is padded, wrapped.
        let mut vt = Vt::new(6, 3);
        feed(&mut vt, "ab漢c".as_bytes());
        assert_eq!((vt.cx, vt.cy), (5, 0));
        vt.resize(3, 3);
        let row = |r: usize| -> Vec<char> { vt.cells[r * 3..(r + 1) * 3].iter().map(|c| c.ch).collect() };
        assert_eq!(row(0), alloc::vec!['a', 'b', ' ']);
        assert_eq!(row(1), alloc::vec!['漢', ' ', 'c']);
        assert!(vt.cells[3].attrs & ATTR_WIDE != 0, "the left half keeps its width mark");
        assert!(vt.wrapped()[0] && !vt.wrapped()[1]);
        assert_eq!((vt.cx, vt.cy), (3, 1), "deferred at the end of the full row");
    }

    #[test]
    fn a_shrink_keeps_the_end_of_the_cursors_line() {
        // A carriage return leaves the cursor at the start of the line's last
        // row; cut narrower, the line ends below the cursor.
        let mut vt = Vt::new(10, 3);
        vt.set_capture_events(true);
        feed(&mut vt, b"one\r\nabcdefghijklmno\r");
        assert_eq!((vt.cx, vt.cy), (0, 2));
        vt.resize(4, 3);
        // one | abcd | efgh | ijkl | mno: the cursor is on 'k'.
        assert_eq!(lines_of(&vt), alloc::vec!["efghijklmno"], "to its last letter");
        assert_eq!((vt.cx, vt.cy), (2, 1), "on the same cell");
        assert_eq!(drive(&mut vt, b"").len(), 2, "what it slid past is history");
        assert!(vt.top_continues());
        // The same for a command line whose cursor went back to its start, in
        // a screen that loses rows only.
        let mut vt = Vt::new(4, 4);
        feed(&mut vt, b"a\r\n$ abcdefgh\x1b[2A\x1b[3G");
        assert_eq!((vt.cx, vt.cy), (2, 1));
        vt.resize(4, 3);
        assert_eq!(lines_of(&vt), alloc::vec!["$ abcdefgh"]);
        assert_eq!((vt.cx, vt.cy), (2, 0));
        // The cursor's row is never given up for the rows below it.
        vt.resize(4, 2);
        assert_eq!(lines_of(&vt), alloc::vec!["$ abcdef"]);
        assert_eq!((vt.cx, vt.cy), (2, 0));
        // Lines of their own below the cursor's move nothing.
        let mut vt = Vt::new(4, 4);
        feed(&mut vt, b"a\r\nb\r\nc\r\nd\x1b[2A");
        vt.resize(4, 2);
        assert_eq!(lines_of(&vt), alloc::vec!["a", "b"]);
        assert_eq!((vt.cx, vt.cy), (1, 1));
    }

    #[test]
    fn a_rows_only_shrink_is_cursor_anchored_as_before() {
        let mut vt = Vt::new(4, 4);
        feed(&mut vt, b"a\r\nb\r\nc\r\nd");
        assert_eq!((vt.cx, vt.cy), (1, 3));
        vt.resize(4, 2);
        assert_eq!(lines_of(&vt), alloc::vec!["c", "d"]);
        assert_eq!((vt.cx, vt.cy), (1, 1));
        vt.resize(4, 4);
        assert_eq!(lines_of(&vt), alloc::vec!["c", "d"]);
        assert_eq!((vt.cx, vt.cy), (1, 1), "a grow appends blank rows below");
    }

    #[test]
    fn reflow_is_the_identity_on_content_at_every_width() {
        // A property over widths: the joined lines never change, and a
        // second reflow back to the origin width reproduces the origin grid
        // exactly (cells and flags).
        let mut vt = Vt::new(40, 12);
        feed(&mut vt, TOUR.as_bytes());
        feed(&mut vt, b"\r\nshort\r\n\r\nx  y   z\r\n");
        feed(&mut vt, b"\x1b[1mbold\x1b[0m and \x1b[31mred\x1b[0m here");
        let origin_cells = vt.cells.clone();
        let origin_wrapped = vt.wrapped().to_vec();
        let origin_lines = lines_of(&vt);
        let origin_cursor = (vt.cx, vt.cy);
        for w in [1usize, 2, 3, 7, 11, 39, 41, 100, 400] {
            vt.resize(w, 400); // enough rows that the anchor slides nothing off
            assert_eq!(lines_of(&vt), origin_lines, "width {w}");
            vt.resize(40, 12);
            assert_eq!(vt.cells, origin_cells, "width {w}: the round trip is exact");
            assert_eq!(vt.wrapped(), &origin_wrapped[..], "width {w}");
            assert_eq!((vt.cx, vt.cy), origin_cursor, "width {w}");
        }
    }

    /// A grid's text, a line feed after each line, without the columns that
    /// have none.
    fn text_of(vt: &Vt) -> String {
        let mut out = String::new();
        let mut line = Vec::new();
        for r in 0..vt.rows {
            line.extend_from_slice(&vt.cells[r * vt.cols..(r + 1) * vt.cols]);
            if !vt.wrapped()[r] {
                let said: String = (0..line.len()).filter(|&i| !no_text(&line, i)).map(|i| line[i].ch).collect();
                out.push_str(said.trim_end());
                out.push('\n');
                line.clear();
            }
        }
        out.truncate(out.trim_end().len());
        out
    }

    #[test]
    fn a_wide_glyph_leaves_a_cell_over_that_is_no_text_at_any_width() {
        let text = "ab \u{65e5}\u{672c}\u{8a9e} ok \u{4e2d}a\u{6587}\nx \u{5b57}\u{5b57}\u{5b57}\u{5b57}\u{5b57}\nend";
        for cols in 2..30 {
            let mut vt = Vt::new(cols, 30);
            feed(&mut vt, text.replace('\n', "\r\n").as_bytes());
            assert_eq!(text_of(&vt), text, "printed at {cols}");
            let printed = (vt.cells.clone(), vt.wrapped().to_vec(), vt.cx, vt.cy);
            for w in (1..30).chain([200]) {
                vt.resize(w, 200);
                assert_eq!(text_of(&vt), text, "{cols} to {w}");
                // Another width on the way changes nothing.
                vt.resize(w % 7 + 2, 200);
                assert_eq!(text_of(&vt), text, "{cols} to {w} and on");
                vt.resize(cols, 30);
                let now = (vt.cells.clone(), vt.wrapped().to_vec(), vt.cx, vt.cy);
                let odd = now.0.iter().zip(&printed.0).position(|(a, b)| a != b);
                assert_eq!(odd.map(|i| (i, now.0[i], printed.0[i])), None, "{cols} to {w} and back");
                assert_eq!((now.1, now.2, now.3), (printed.1.clone(), printed.2, printed.3), "{cols} to {w} and back");
            }
        }
        // What stood in that cell does not show there again.
        let mut vt = Vt::new(3, 2);
        feed(&mut vt, "xyz\r\u{1b}[7mab\u{65e5}".as_bytes());
        assert!(vt.cells[2].left_over() && vt.cells[2].ch == ' ');
        // A space printed there is one.
        let mut vt = Vt::new(3, 2);
        feed(&mut vt, "ab \u{65e5}".as_bytes());
        assert!(!vt.cells[2].left_over());
        assert_eq!(text_of(&vt), "ab \u{65e5}");
        // And one printed after it, over the glyph that went on.
        let mut vt = Vt::new(3, 2);
        feed(&mut vt, "ab\u{65e5}\r x".as_bytes());
        assert!(vt.cells[2].left_over(), "premise");
        assert_eq!(text_of(&vt), "ab x");
        // The cursor on a glyph's second column is on the glyph where that
        // has one column.
        let mut vt = Vt::new(6, 2);
        feed(&mut vt, "ab\u{65e5}\u{1b}[D".as_bytes());
        assert_eq!((vt.cx, vt.cy), (3, 0), "premise");
        vt.resize(1, 9);
        assert_eq!((vt.cx, vt.cy), (0, 2));
    }

    // --- FL-1: marked CSI sequences, DECRQM, synchronized output (?2026) ---

    fn row_text(vt: &Vt, r: usize) -> String {
        vt.cells[r * vt.cols..(r + 1) * vt.cols]
            .iter()
            .map(|c| c.ch)
            .collect()
    }

    // `<` `=` `>` lead a private parameter string exactly as `?` does. The
    // parser once accepted only `?`, so any other marker cut the sequence
    // short and its tail printed: vim's modifyOtherKeys left `4;1m` on the
    // screen, a DA2 query a `c`, the kitty keyboard protocol a `1u`.
    #[test]
    fn a_private_marker_never_spills_its_tail_as_text() {
        let mut vt = Vt::new(12, 2);
        feed(
            &mut vt,
            b"\x1b[>4;1m\x1b[>c\x1b[>0c\x1b[=1;1u\x1b[>1u\x1b[<uX",
        );
        assert_eq!(row_text(&vt, 0), "X           ");
        assert_eq!(vt.cells[0].attrs, 0, "no SGR ran for CSI > 4 ; 1 m");
    }

    // A marked sequence reaches only a handler that expects its mark. The
    // `u` / `s` / `m` arms once ignored it: `CSI ? u`, the kitty keyboard
    // query neovim, helix and fish send at startup, RESTORED THE CURSOR.
    #[test]
    fn a_marked_sequence_never_runs_the_plain_handler() {
        let mut vt = Vt::new(10, 3);
        feed(&mut vt, b"\x1b[2;4H\x1b[?u");
        assert_eq!((vt.cy, vt.cx), (1, 3), "CSI ? u is not SCORC");
        feed(&mut vt, b"\x1b[2;4H\x1b[?s\x1b[3;1H\x1b[u");
        assert_eq!((vt.cy, vt.cx), (0, 0), "CSI ? s saved nothing");
        feed(&mut vt, b"\x1b[?4mZ");
        assert_eq!(
            vt.cells[0].attrs & ATTR_UNDERLINE,
            0,
            "CSI ? 4 m is not SGR 4"
        );
    }

    // An intermediate names a different sequence: DECCARA (`CSI Pt;Pl;Pb;Pr;Ps
    // $ r`) is not DECSTBM, though both end in `r`. Its first two parameters
    // read as a VALID region (rows 2-5), so a DECSTBM that ran would show:
    // an invalid one would reset to full and match either way.
    #[test]
    fn an_intermediate_names_a_different_sequence() {
        let mut vt = Vt::new(8, 6);
        feed(&mut vt, b"\x1b[3;3H\x1b[2;5;1;8;7$r");
        assert_eq!(
            (vt.scroll_top, vt.scroll_bot),
            (0, 5),
            "DECCARA set no region"
        );
        assert_eq!((vt.cy, vt.cx), (2, 2), "and homed nothing");
        feed(&mut vt, b"\x1b[3;5r");
        assert_eq!(
            (vt.scroll_top, vt.scroll_bot),
            (2, 4),
            "the plain DECSTBM still does"
        );
        // DECSCUSR (a cursor shape) is ignored, and prints nothing.
        feed(&mut vt, b"\x1b[1;1H\x1b[6 qY");
        assert_eq!(vt.cells[0].ch, 'Y');
    }

    // A marker after a parameter, or a parameter after an intermediate, is
    // out of order: the sequence is consumed and ignored, not run as another.
    #[test]
    fn an_out_of_order_sequence_is_ignored_whole() {
        let mut vt = Vt::new(6, 2);
        feed(&mut vt, b"\x1b[25?l");
        assert!(vt.cursor_visible, "CSI 25 ? l is not DECTCEM reset");
        feed(&mut vt, b"\x1b[?25$2l");
        assert!(vt.cursor_visible, "a parameter after `$` spoils it");
        feed(&mut vt, b"Q");
        assert_eq!(vt.cells[0].ch, 'Q', "and neither printed a byte");
    }

    // A control inside a CSI runs in place and the sequence goes on (DEC
    // STD-070); ESC abandons it and begins the next. Both once cut the
    // sequence short and printed its tail.
    #[test]
    fn a_control_inside_a_csi_runs_and_an_esc_begins_the_next() {
        let mut vt = Vt::new(8, 2);
        feed(&mut vt, b"abc\x1b[2\rC");
        assert_eq!(row_text(&vt, 0), "abc     ", "CR ran; C was the final byte");
        assert_eq!(vt.cx, 2, "CUF 2 from column 0");
        feed(&mut vt, b"\x1b[3\x1b[2J");
        assert!(
            vt.cells.iter().all(|c| c.ch == ' '),
            "the second CSI erased; no `[2J` printed"
        );
    }

    // DECRQM answers for every DEC mode the parser tracks, 0 for any other,
    // and 0 for every ANSI mode (none is implemented).
    #[test]
    fn decrqm_reports_the_modes_the_parser_tracks() {
        let mut vt = Vt::new(8, 2);
        let ask = |vt: &mut Vt, q: &[u8]| -> Vec<u8> {
            vt.reply.clear();
            feed(vt, q);
            core::mem::take(&mut vt.reply)
        };
        assert_eq!(ask(&mut vt, b"\x1b[?2026$p"), b"\x1b[?2026;2$y");
        assert_eq!(ask(&mut vt, b"\x1b[?2026h\x1b[?2026$p"), b"\x1b[?2026;1$y");
        assert_eq!(ask(&mut vt, b"\x1b[?25$p"), b"\x1b[?25;1$y");
        assert_eq!(ask(&mut vt, b"\x1b[?25l\x1b[?25$p"), b"\x1b[?25;2$y");
        assert_eq!(ask(&mut vt, b"\x1b[?1$p"), b"\x1b[?1;2$y");
        assert_eq!(ask(&mut vt, b"\x1b[?7$p"), b"\x1b[?7;1$y");
        assert_eq!(ask(&mut vt, b"\x1b[?6h\x1b[?6$p"), b"\x1b[?6;1$y");
        assert_eq!(ask(&mut vt, b"\x1b[?1049h\x1b[?1049$p"), b"\x1b[?1049;1$y");
        assert_eq!(ask(&mut vt, b"\x1b[?9999$p"), b"\x1b[?9999;0$y");
        assert_eq!(ask(&mut vt, b"\x1b[4$p"), b"\x1b[4;0$y");
        assert_eq!(ask(&mut vt, b"\x1b[?$p"), b"\x1b[?0;0$y");
    }

    // ?2026 is an event on a CHANGE only, in stream order with the cells.
    #[test]
    fn a_synchronized_frame_opens_and_closes_once_in_stream_order() {
        let mut vt = Vt::new(6, 1);
        vt.set_capture_events(true);
        let seq = b"\x1b[?2026hA\x1b[?2026hB\x1b[?2026l\x1b[?2026lC";
        let mut pos = 0;
        assert_eq!(vt.feed_until(seq, &mut pos), Some(Boundary::Sync(true)));
        assert_eq!(vt.cells[0].ch, ' ', "the frame opened before A");
        assert!(vt.sync_output());
        assert_eq!(vt.feed_until(seq, &mut pos), Some(Boundary::Sync(false)));
        assert_eq!(row_text(&vt, 0), "AB    ", "the second h opened nothing");
        assert!(!vt.sync_output());
        assert_eq!(
            vt.feed_until(seq, &mut pos),
            None,
            "the second l closed nothing"
        );
        assert_eq!(row_text(&vt, 0), "ABC   ");
    }

    // A reset closes an open frame, and closes it last: the erase it does
    // is inside the frame.
    #[test]
    fn a_reset_closes_an_open_frame_after_its_erase() {
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        let got = drive(&mut vt, b"hi\x1b[?2026h\x1bc");
        assert_eq!(
            erase_trace(&got),
            ["Sync(true)", "hi", "ERASED", "Sync(false)"]
        );
        assert!(!vt.sync_output());
        // And with no frame open a reset reports no close.
        let got = drive(&mut vt, b"ok\x1bc");
        assert_eq!(erase_trace(&got), ["ok", "ERASED"]);
    }

    // The console renderer never captures events: it reads the state.
    #[test]
    fn without_capture_the_frame_is_state_only() {
        let mut vt = Vt::new(4, 1);
        feed(&mut vt, b"\x1b[?2026h");
        assert!(vt.sync_output());
        assert!(drive(&mut vt, b"x").is_empty());
        feed(&mut vt, b"\x1b[?2026l");
        assert!(!vt.sync_output());
    }

    const T: u64 = 5_000_000_000;

    // The paint waits while the frame is open; the paint after the close
    // reports how many it held.
    #[test]
    fn a_frame_holds_the_paint_until_it_closes() {
        let mut h = FrameHold::default();
        assert!(!h.holds(T), "no frame, no hold");
        assert_eq!(h.painted(), Held::No);
        h.open();
        assert!(h.holds(T));
        assert!(h.holds(T + SYNC_HOLD_NS - 1));
        h.close();
        assert!(!h.holds(T + SYNC_HOLD_NS - 1));
        assert_eq!(h.painted(), Held::UntilClose(2));
        assert_eq!(h.painted(), Held::No, "a paint starts the count afresh");
    }

    // Only the program's own close shows a frame whole. A reconfigure or the
    // program's end cuts it short, and so does a paint made while the frame
    // is still open; a cut after the close or the bound changes nothing.
    #[test]
    fn only_the_programs_close_shows_a_frame_whole() {
        let mut h = FrameHold::default();
        h.open();
        assert!(h.holds(T));
        h.cut();
        assert!(!h.holds(T + 1), "a cut ends the hold");
        assert_eq!(h.painted(), Held::Cut(1));
        h.open();
        assert!(h.holds(T + 2));
        assert_eq!(h.painted(), Held::Cut(1), "painted while still open");
        assert!(h.holds(T + 3), "the frame is still open");
        h.close();
        h.cut();
        assert_eq!(h.painted(), Held::UntilClose(1), "closed before the cut");
        h.open();
        assert!(h.holds(T + 4));
        assert!(!h.holds(T + 4 + SYNC_HOLD_NS));
        h.cut();
        assert_eq!(
            h.painted(),
            Held::UntilTimeout(1),
            "abandoned before the cut"
        );
        h.cut();
        assert_eq!(h.painted(), Held::No, "nothing held, nothing cut");
    }

    // A frame that never closes costs one stall: the bound abandons it and
    // the same frame is not held again.
    #[test]
    fn a_frame_that_never_closes_is_abandoned_once() {
        let mut h = FrameHold::default();
        h.open();
        assert!(h.holds(T));
        assert!(!h.holds(T + SYNC_HOLD_NS), "the bound is inclusive");
        assert_eq!(h.painted(), Held::UntilTimeout(1));
        assert!(!h.holds(T + SYNC_HOLD_NS + 1), "abandoned, not held again");
        h.open();
        assert!(h.holds(T + 2 * SYNC_HOLD_NS), "a new frame is held afresh");
    }

    // A close and a reopen before any paint move no deadline, so a stream of
    // back-to-back frames still paints every SYNC_HOLD_NS.
    #[test]
    fn back_to_back_frames_do_not_extend_the_hold() {
        let mut h = FrameHold::default();
        h.open();
        assert!(h.holds(T));
        h.close();
        h.open();
        assert!(h.holds(T + SYNC_HOLD_NS / 2));
        h.open();
        assert!(
            !h.holds(T + SYNC_HOLD_NS),
            "the bound runs from the first deferral"
        );
        assert_eq!(h.painted(), Held::UntilTimeout(2));
    }

    // A dead clock (0) never holds, and neither does one that runs backwards.
    #[test]
    fn a_clock_that_cannot_bound_the_hold_never_holds() {
        let mut h = FrameHold::default();
        h.open();
        assert!(!h.holds(0));
        assert_eq!(h.due_ms(0), None);
        assert!(h.holds(T));
        assert!(!h.holds(T - 1), "backwards abandons the frame");
        assert_eq!(h.painted(), Held::UntilTimeout(1));
    }

    // The wakeup for a held paint rounds up to the deadline, never before it.
    #[test]
    fn the_deadline_rounds_up() {
        let mut h = FrameHold::default();
        h.open();
        assert_eq!(h.due_ms(T), None, "nothing deferred yet");
        assert!(h.holds(T));
        assert_eq!(h.due_ms(T), Some(150));
        assert_eq!(h.due_ms(T + 1), Some(150));
        assert_eq!(h.due_ms(T + SYNC_HOLD_NS - 1), Some(1));
        assert_eq!(h.due_ms(T + SYNC_HOLD_NS), Some(0));
        assert_eq!(h.due_ms(T - 1), Some(0));
        h.close();
        assert_eq!(h.due_ms(T + 1), None, "closed, so the paint is not waiting");
    }

    // Waiting means a paint is deferred inside an open frame; whenever the
    // next `holds` would paint instead, the deadline is now.
    #[test]
    fn a_hold_waits_only_while_a_paint_is_deferred() {
        let mut h = FrameHold::default();
        h.open();
        assert!(!h.waiting(), "nothing deferred yet");
        assert!(h.holds(T));
        assert!(h.waiting());
        assert_eq!(
            h.due_ms(0),
            Some(0),
            "a clock gone dead lets it through now"
        );
        h.close();
        assert!(!h.waiting(), "closed");
        h.painted();
        h.open();
        assert!(h.holds(T + 1));
        assert!(!h.holds(T + 1 + SYNC_HOLD_NS));
        assert!(!h.waiting(), "abandoned");
        h.open();
        assert!(
            !h.holds(T + 2 + SYNC_HOLD_NS),
            "no paint since: the old bound runs on"
        );
        h.painted();
        assert!(!h.waiting(), "painted");
    }

    // The count tells a new frame from an old one still open.
    #[test]
    fn each_frame_opened_is_counted_once() {
        let mut vt = Vt::new(4, 1);
        assert_eq!(vt.sync_frames(), 0);
        feed(&mut vt, b"\x1b[?2026h\x1b[?2026h");
        assert_eq!(vt.sync_frames(), 1, "a repeated open is the same frame");
        feed(&mut vt, b"\x1b[?2026l\x1b[?2026h");
        assert_eq!(vt.sync_frames(), 2);
        feed(&mut vt, b"\x1bc");
        assert!(!vt.sync_output());
        assert_eq!(vt.sync_frames(), 2, "a reset closes and opens nothing");
    }
}
