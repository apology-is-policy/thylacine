//! Boxed "card" output for the presentation tools: a titled `boxd` box around a
//! set of rows. Each row carries its PLAIN text (which sizes the box) and its
//! COLORED text (which prints), per boxd's compute-on-plain / color-at-emit
//! rule. Backend-gated -- it writes to stdout's sink. The net tools use it for netstat's
//! connection table and the nslookup / ping / dial / bench result cards, so every
//! framed result shares one look with `ls -l`.

use crate::{boxd, color, palette};
use alloc::borrow::Cow;
use alloc::format;
use alloc::string::String;
use core::fmt::Write;
use libthyla_rs::err::Result;
use libthyla_rs::fs::File;
use libthyla_rs::io::{OutSink, Read};
use libthyla_rs::time::Duration;

/// One card row. `plain` and `colored` are the same text; `colored` adds the
/// zero-width SGR spans. `plain` sizes the box; `colored` is what prints.
pub struct Row {
    pub plain: String,
    pub colored: String,
}

impl Row {
    pub fn new(plain: String, colored: String) -> Row {
        Row { plain, colored }
    }
}

/// Emit a DIM-bordered box titled `title` (with an optional top-right `right`
/// label) around `rows`. Borders match `ls -l`'s furniture; the row content
/// carries its own color.
pub fn card(out: &mut OutSink, title: &str, right: &str, rows: &[Row], on: bool) {
    let content_w = rows.iter().map(|r| boxd::width(&r.plain)).max().unwrap_or(0);
    let total = boxd::fit(content_w, title, right, "");
    let dim = color::col(palette::DIM, on);
    let rst = color::reset(on);

    let _ = writeln!(out, "{}{}{}", dim, boxd::top(total, title, right), rst);
    for r in rows {
        let pad = boxd::pad(total, boxd::width(&r.plain));
        let spaces: String = core::iter::repeat_n(' ', pad).collect();
        // │ {colored}{pad} │  -- the borders DIM, the content's own color intact.
        let _ = writeln!(out, "{}{}{} {}{} {}{}{}", dim, boxd::V, rst, r.colored, spaces, dim, boxd::V, rst);
    }
    let _ = writeln!(out, "{}{}{}", dim, boxd::bottom(total, ""), rst);
}

/// A name on stdout, in a listing that is `drawn` (coloured, or in frames) or is not: also where it
/// is not a terminal gets it `shown`; a pipe and a file get its bytes.
pub fn listed(name: &str, drawn: bool) -> Cow<'_, str> {
    match boxd::shown(name, true) {
        Cow::Owned(_) if !drawn && !libthyla_rs::stdout_is_terminal() => Cow::Borrowed(name),
        name => name,
    }
}

/// The same in a line of the tool's own.
pub fn named(name: &str) -> Cow<'_, str> {
    listed(name, false)
}

/// An error line, for `complain!`. A name in it can hold anything, and drives no terminal
/// from there: a diagnostic is for a person wherever it goes.
pub fn complain(what: core::fmt::Arguments<'_>) {
    libthyla_rs::eprintln!("{}", boxd::shown(&alloc::fmt::format(what), true));
}

/// `eprintln!` for a line that says a name or an operand.
#[macro_export]
macro_rules! complain {
    ($($what:tt)*) => { $crate::ui::complain(core::format_args!($($what)*)) };
}

/// Pass what is in `path` on to stdout's sink as it is. An error is one of the
/// file's: whether stdout took it is the sink's to say.
pub fn pour(out: &mut OutSink, path: &str) -> Result<()> {
    let mut f = File::open(path)?;
    let mut buf = [0u8; 4096];
    loop {
        match f.read(&mut buf)? {
            0 => return Ok(()),
            n => out.put(&buf[..n]),
        }
    }
}

/// Emit a two-row throughput card: `{label} {bytes} bytes in {t} s` over
/// `{rate} MB/s`. Rate is integer-only (bytes * 1e6 / us, then / 2^20, two
/// fractional digits). Shared by the net benches (`nettest`, `weft-bench`).
pub fn rate_card(title: &str, label: &str, bytes: u64, dt: Duration, on: bool) {
    let us = dt.as_micros().max(1);
    let bps = bytes as u128 * 1_000_000 / us; // bytes/second
    let mbps_x100 = bps * 100 / (1024 * 1024); // MB/s * 100
    let secs = us / 1_000_000;
    let ms = (us % 1_000_000) / 1000;

    let gold = color::col(palette::GOLD, on);
    let grn = color::col(palette::GREEN, on);
    let rst = color::reset(on);

    let rows = [
        Row::new(
            format!("{} {} bytes in {}.{:03} s", label, bytes, secs, ms),
            format!("{} {}{}{} bytes in {}.{:03} s", label, gold, bytes, rst, secs, ms),
        ),
        Row::new(
            format!("{}.{:02} MB/s", mbps_x100 / 100, mbps_x100 % 100),
            format!("{}{}.{:02} MB/s{}", grn, mbps_x100 / 100, mbps_x100 % 100, rst),
        ),
    ];
    card(&mut OutSink::new(), title, "", &rows, on);
}
