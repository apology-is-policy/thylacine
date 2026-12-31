---
id: sub-gallery
type: sub
title: "gallery -- the fullscreen image viewer: view's decode + a tapestryd surface"
parent: moc-userspace-shell-tui
code:
  - usr/gallery/src/lib.rs
  - usr/gallery/src/main.rs
  - usr/gallery/Cargo.toml
audit: light
guarded-by: []
validated-by: [prose, gate-interactive]
locks: []
hazards: []
abis: []
design: ["docs/HALCYON.md", "docs/BROWSER-IPC-DESIGN.md section 10"]
created: 2026-09-09
updated: 2026-12-31
---
## Purpose

`gallery <image>` opens a dedicated graphical image surface. In a Halcyon
session it participates in the pane layout; Super+F zooms it across the
workspace and the same chord restores the layout. It is the `view --fullscreen`
variant of inline media (I-47, `docs/HALCYON.md` 14.7): where [[sub-view]] hands
a raster to halcyond for INLINE display in the transcript, gallery opens its own
fullscreen [[sub-tapestryd]] surface and blits the image letterboxed to it -- the
DOSBox/Quake client pattern. It rides I-40 (no torn scanout / surface-share) and
I-45 (GPU authority bounded by the context) purely as a CLIENT; it adds no
compositor or kernel code.

Two deliberate reuses keep the new surface small: the DECODE is [[sub-view]]'s
(`view::confined::decode`: a `view-decode` child that can reach nothing parses the
picture, since 2026-12-22, operator vote 16; before that gallery decoded in its own
process), and the compositor path is libtapestry's `Window` ([[sub-libtapestry]]), which
gives the pixels back while the window is hidden and has them painted anew when it is shown.

## Contract

- `gallery <image>`: sniff the leading bytes. PNG or JPEG -> `view-decode` -> open a
  fullscreen tapestryd surface -> blit the image letterboxed -> present, then
  wait. Esc or q (or a window CLOSE) exits.
- Unlike `view`, a non-image is an ERROR (`return 1`), not a `cat` fallback: a
  fullscreen `cat` is meaningless.
- Exit codes: 0 (shown then exited), 1 (read/decode/compositor error), 2 (usage
  / non-UTF-8 path).

## Mechanism

The crate is lib + bin (the view/halcyond pattern): the LIB is the pure display
geometry (host-tested); the BIN is the thin syscall/tapestry body.

**The letterbox fit (`lib.rs`).** `fit_rect(sw, sh, dw, dh) -> Fit{ox,oy,fw,fh}`
places an `sw x sh` image inside a `dw x dh` display: aspect-preserving, centred,
scaled to FILL. This is the deliberate divergence from the inline path's
native-if-fits ruling (view, `0b7741f1`): a fullscreen viewer upscales, so a
small image is shown as large as its aspect allows rather than marooned native on
black. The aspect comparison cross-multiplies in u64 (`sw*dh >= dw*sh` -> the
width binds) so there is no float and no overflow.

**The blit (`paint`).** Fill the frame with the opaque `LETTERBOX` colour, then
nearest-neighbor scale the source into the fit rect, compositing straight alpha
over black into an opaque scanout (each channel is multiplied by alpha with
rounding). Every index into both `src` and `dst` is re-checked against
its slice length, so a truncated/hostile raster or a short frame clamps rather
than panics.

**The client body (`main.rs`).** Read (`slurp_capped`, `view::READ_CAP`, 16 MiB) -> sniff
(anything but a PNG or JPEG ends here, with no child started) ->
`view::confined::decode(bytes, GALLERY_MAX_PIXELS)`, which takes the bytes, so the
compressed input is gone before the event loop -> `Window::fullscreen`
(bounded connect retry, a labelled block that yields the Window -- no post-loop
`unwrap`) -> a `Gallery · <path>` pane title -> `FrameIntent::Static` -> at each `Turn::Paint`, the first of which brings the pane's size, `paint` into `pixels()` -> `present(None)`.
`GALLERY_MAX_PIXELS` = 12 Mpx is told to the decoder, which checks it from the headers
BEFORE the decode, and again to `Answer::parse` and the claim, which hold the answer to
it. The decoder's page budget follows from it (`view::decoder_pages`, 432 MiB: the
malformed 16-bit PNG, the largest draw; [[sub-view]] derives the figures), and a
gallery whose own budget is smaller asks for half, down to 18 MiB. The 12 Mpx figure
was sized to the fixed 192 MiB heap the program declared until B-1c; whether it should
now follow the system's memory is an open policy question (OPEN-BUGS). The success is announced on serial
(`gallery: <path> WxH shown FWxFH at OX,OY on DWxDH`, where WxH is the NATIVE
raster and FWxFH the fitted size) -- printed only after a successful present, so
it is the end-to-end witness the E2E keys on. Then an event loop: `TEV_KEY` ->
`is_exit_key`; `TEV_CLOSE` -> exit; `Turn::Paint` -> a full repaint + present (`repaint`), after a new size, a redraw request or
pixels that came back; `Turn::Dark` -> one line for the user, `no memory for its display; it is shown when memory is free`. Only the
raster is held while the window is hidden. A refused present is retried every 100 ms for
31 s (`present_retrying`): the compositor's engine refuses work while it is stalled
behind another client's GPU queue and revives when that work retires, and past its
30-s abandonment bound it is dead and the refusal stands (vote 72).

## Data structures

- `Fit { ox, oy, fw, fh }` -- the letterbox placement (all `u32`).
- `Raster { w, h, argb: Vec<u32> }` -- borrowed from [[sub-view]] (the decode
  output); held for gallery's lifetime so a resize can re-fit from the source.

## Concurrency

Single-threaded. The one flow is read -> the decoder child, ended and reaped -> present
-> a serial event loop. No shared state, no locks. The
only external actor is [[sub-tapestryd]] over the libtapestry session (one
EventRing + one Loom ring), whose ring lifecycle libtapestry owns.

## Invariants enforced

- I-40/I-45 as a CLIENT: gallery names only its own surface and blits only into
  the weave the compositor mapped for it; it never touches another context.
- Memory safety on a hostile raster: `paint` re-checks every `src`/`dst` index
  against its slice, so a truncated or oversize-claiming decode output clamps,
  never OOB (the decoder's `MAX_PIXELS` is the upstream bound; [[sub-view]]).
- W^X / no new authority: gallery holds no capability beyond namespace
  reachability of `/srv/tapestry`; it is a leaf client (I-43 shape unchanged).

## Error paths

- `no compositor` (connect retries exhausted) -> exit 1.
- `not a PNG or JPEG picture`, a decode error, or one of the decoder's own failures
  ([[sub-view]], Error paths) -> exit 1 (no fallback).
- `present failed` / `its window ended` -> exit 1.
- No memory for the pixels, at the start or when the window is shown again -> it stays, dark, asks again as memory comes back, and says so once.
- The compositor gone (`TapError::Gone` from an event, a present, the title
  ctl or a configure; COMPOSITOR-SUPERVISION 6) -> the pass ends, dropping the
  surface and its mapping before the kernel's reaper, and the viewer
  re-attaches (`Window::fullscreen_within`, the keeper's horizon), names,
  paints and presents its decoded raster again; `no compositor came back`
  past the horizon -> exit 1. The present retry returns `Gone` at once.
- usage / non-UTF-8 path -> exit 2.
- A path in any of these lines is said without its control characters (`printable`).

## Performance

Nearest-neighbor scale is one `dst`-pixel iteration: O(dw*dh), independent of the
source size (a huge source only changes the sample stride). The compressed input
goes with the decode, so only the raster (<= `GALLERY_MAX_PIXELS`*4 bytes,
~48 MiB at the 12 Mpx cap) is held for the viewer's lifetime. The decode's own peak
(160 MiB for a progressive JPEG at the cap, up to 416 MiB for a malformed 16-bit PNG)
is the child's. While the raster crosses, gallery holds it twice: claimed, and its copy.
Present is once (a `Static` surface), plus one repaint per CONFIGURE.

## Prosecution

- A picture that takes the decoder over: it is confined ([[sub-view]]), its answer is held
  to `GALLERY_MAX_PIXELS`, and its pixels are copied out before they are used.
- A truncated / dimension-lying PNG: the decode is [[sub-view]]'s (bounded), and
  `paint`'s per-index re-checks contain any residual mismatch -- no OOB, no panic
  (host-tested: short-src and short-dst clamp).
- The display model: scanout ownership is FIRST-PRESENT-WINS (`usr/joey/joey.c`
  G-4), so a second fullscreen client's VISIBILITY over the console (the
  `THYLACINE_HALCYON=1` lever mode) is the tapestry-demo/DOSBox-proven scanout
  path, not gallery's to guarantee. gallery's HOME is the graphical SESSION,
  where the compositor tiles it as a pane. The `ls-gfx-gallery.exp` gate
  therefore keys on the SERIAL witness (the whole client path ran) and saves the
  screendump as a record; a session-mode visual+input gate is owed.
- The multi-slot rotation caveat (GPU-DESIGN 4.5.8b) does not bite: every present
  paints the FULL buffer, so no partial rect relies on stale slot content.

## Seams

- JPEG decode LANDED (witnessed by ls-gfx-jpeg.exp).
- The session-path per-pane channel (a distinct trust boundary, a design fork
  surfaced to the operator) -- gallery is unaffected (it is a compositor client,
  not a place-channel writer).
- Bilinear resample (shared v0-nearest posture with [[sub-view]]/cartoon's
  `Blob::scaled`) remains a possible quality improvement.

## Caveats

- Nearest-neighbor scaling; transparent pixels blend over the black letterbox.
- Visibility over the console in `THYLACINE_HALCYON=1` mode depends on the
  scanout-focus model (see Prosecution).

## Provenance

Landed in the I-47 expand (gallery-first per the operator's 2026-09-09
sequencing vote). The obj-verbs `path view view {}` + `path gallery gallery {}`
are baked in `usr/lib/beacon/verbs.default` ([[sub-beacon]]). Host tests:
`gallery` lib 10 (`fit_rect`, `paint`, `is_exit_key`). E2E:
`tools/interactive/ls-gfx-gallery.exp` (the serial present witness, SKIP-clean on
aurora). Opus holotype round 1 (Fable credit-exhausted): 1 P1 + 2 P3, all fixed
-- **F1 (the P1)**: gallery had declared the default 4 MiB `ThylaAlloc`, so
`READ_CAP`/`MAX_PIXELS` were phantom bounds and any image past ~0.3-0.5 Mpx
OOM-exited silently (the E2E was green only because `/test.png` is 256 Kpx);
fixed with the 128 MiB heap + the headers-only `GALLERY_MAX_PIXELS` pre-check.
F2: `bytes` freed after decode. F3: the connect `unwrap` replaced by a
Surface-yielding block. The finding's whole-system note (view shared the OOM
ceiling) was fixed in the same chunk ([[sub-view]]). A Fable-diversity pass is
owed with the rest of the inline-media arc.

The JPEG slice's Opus round then found the R-GALLERY-1 heap sizing itself
under-modeled PROGRESSIVE JPEG (a full-image coefficient buffer per input
component, ~2 B * components * npx, alongside the output -- peak ~12*npx vs the
~8*npx the 128 MiB assumed): a 12 Mpx progressive would OOM 128 MiB. Fixed by
bumping the heap 128 -> 192 MiB (keeping the 12 Mpx cap; the JPEG round's F1) so a
12 Mpx progressive photo (~160 MiB peak) fits. See [[sub-view]] + the I-47
AUDIT-TRIGGERS row for the full JPEG-round close.

Straight-alpha compositing is covered by fully transparent, half-alpha and
opaque pixel controls. All 11 host tests pass.

The native application title is the hosting pane tag, updated through the
owning surface control. Halcyon includes Gallery in its pane count independently
of its shell PTYs. The `ls-halcyon-session-media` gate exercises real inline
View output followed by Gallery creation, zoom, Escape, and manual rendering;
ITS and no-MSI/shared-INTx runs have passed with reviewed screenshots.
