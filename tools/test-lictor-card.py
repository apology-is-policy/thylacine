#!/usr/bin/env python3
"""Exercise Lictor's exclusive card-loss repaint on the host.

Use the actual seat arm, failure transition and screen paint, including the
point that retires the debt. Replace only the scanout address in that code.
The host supplies scripted GPU results, raster markers and an episode log.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

TOOLS = Path(__file__).resolve().parent
BACKEND = TOOLS.parent / "usr/lictor/src/backend"


def replace_once(text, old, new):
    if text.count(old) != 1:
        raise ValueError(f"expected exactly one occurrence of {old!r}")
    return text.replace(old, new)


def source():
    seat = (BACKEND / "seat.rs").read_text()
    screen = (BACKEND / "screen.rs").read_text()
    start = seat.index("\n            2 => {", seat.index("    pub fn step("))
    arm = seat[start:seat.index("\n            3 => {", start)]
    fail_start = seat.index("    fn fail(")
    fail = seat[fail_start:seat.index("\n    }", fail_start) + len("\n    }")]
    active = next(line for line in seat.splitlines() if line.startswith("    fn active("))
    layout = seat[seat.index("    fn layout_name("):seat.index("    fn deliver(")]
    paint = screen[screen.index("    pub fn card_lost("):screen.index("    pub fn activate(")]
    paint = replace_once(paint,
        "unsafe { core::ptr::copy_nonoverlapping(next.as_ptr(), BASE as *mut u32, self.pixels); }",
        "self.copied.copy_from_slice(next);")
    return """
impl Seat {
    pub(super) fn exclusive(&mut self, device: &mut Device, screen: &mut Screen, mut m: ep::Message) {
        match self.phase {
""" + arm + """
            _ => panic!("expected exclusive episode"),
        }
    }
""" + active + "\n" + layout + fail + """
}
impl Screen {
""" + paint + "}\n"


MUTANTS = [
    ("ignore-stall", "(screen.strip_due() || self.next_layout.is_some()) && !device.gpu.stall_pending()",
     "screen.strip_due() || self.next_layout.is_some()",
     "pending_stall_defers_paint"),
    ("forget-retry", "gpu.transfer(image,", "self.strip_due = false; gpu.transfer(image,",
     "stall_during_upload_retries_once"),
    ("retire-before-flush", "if self.active { gpu.flush", "self.strip_due = false; if self.active { gpu.flush",
     "stall_during_upload_retries_once"),
    ("fail-on-stall", "} else if !device.gpu.stall_pending() {\n                        self.fail",
     "} else {\n                        self.fail", "stall_during_upload_retries_once"),
    ("ignore-refusal", 'self.fail("private frame repaint");', "return;", "refusal_fails_episode"),
    ("repeat-visible", "|| self.next_layout.is_some()) && !device.gpu.stall_pending() {",
     "|| self.next_layout.is_some()) && !device.gpu.stall_pending() { let _ = ep::call(ep::VISIBLE, &mut m);",
     "pending_stall_defers_paint"),
    ("wrong-mask", "&self.model, self.masked as usize, self", "&self.model, 0, self",
     "pending_stall_defers_paint"),
    ("omit-strip", "if self.card_lost {", "if false {", "new_frame_takes_priority"),
    ("choice-waits-for-a-frame", "(screen.strip_due() || self.next_layout.is_some())", "screen.strip_due()",
     "a_chosen_layout_is_shown_and_then_the_keys_go_by_it"),
    ("choice-is-not-taken", ".is_ok() {\n                        self.layout_is_shown();", ".is_ok() {",
     "a_chosen_layout_is_shown_and_then_the_keys_go_by_it"),
    ("choice-is-taken-unseen", "|| self.next_layout.is_some()) && !device.gpu.stall_pending() {",
     "|| self.next_layout.is_some()) && !device.gpu.stall_pending() { self.layout_is_shown();",
     "a_layout_whose_name_is_not_seen_is_not_typed_by"),
    ("old-name-is-painted", ", |next| next.layout.name())", ", |_| self.mods.layout().name())",
     "a_chosen_layout_is_shown_and_then_the_keys_go_by_it"),
    ("option-key-stays", "self.mods.both = now.both;", "", "a_chosen_layout_is_shown_and_then_the_keys_go_by_it"),
    ("frame-takes-no-choice", "self.mods.at(m.sequence);\n                    self.layout_is_shown();",
     "self.mods.at(m.sequence);", "a_new_frame_has_the_chosen_layouts_name"),
    ("frame-takes-it-before-the-paint", "let painted = screen.paint(", "self.layout_is_shown(); let painted = screen.paint(",
     "a_new_frame_has_the_chosen_layouts_name"),
]


def run(work, mutate):
    def build(code):
        (work / "exclusive.rs").write_text(code)
        subprocess.run([os.environ.get("RUSTC", "rustc"), "--edition=2021", "--test",
                        "test.rs", "-o", "check"], cwd=work, check=True)

    (work / "test.rs").write_bytes((TOOLS / "host-tests/lictor-card.rs").read_bytes())
    original = source()
    build(original)
    subprocess.run([work / "check"], cwd=work, check=True, timeout=30)
    if mutate:
        for name, old, new, test in MUTANTS:
            build(replace_once(original, old, new))
            result = subprocess.run([work / "check", "--exact", test], cwd=work,
                                    capture_output=True, text=True, timeout=30)
            if result.returncode != 101 or f"test {test} ... FAILED" not in result.stdout:
                raise RuntimeError(f"{name}: expected {test} to fail\n{result.stdout}{result.stderr}")
            print(f"caught {name} in {test}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutants", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="lictor-card-") as tmp:
        run(Path(tmp), args.mutants)
