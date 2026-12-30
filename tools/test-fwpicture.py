#!/usr/bin/env python3
"""A picture on a monitor is asked of the firmware, and no answer is trusted before it is checked.

lib/fwpicture.c asks a Raspberry Pi's firmware for a picture, once, at the start of a board. What the firmware says
decides which memory the kernel draws in, and a question that nobody answered leaves a page of ours in its hands. This
drives the questions against a firmware that is made up (tools/host-tests/fwpicture.c): every tag unanswered, short,
renamed; every value another one; silence, a late answer, one for somebody else; pictures that lie over the registers,
past an end, on a page that is kept. Each case has the end that it must have, how many questions were asked, and what
is shown then. BOARD-SCREEN-DESIGN 4 has the rules.

Needs clang ($CC, or $LLVM_PREFIX's). The code runs under the address and undefined-behaviour sanitizers.
--mutants plants faults in a copy of lib/fwpicture.c; each must be seen.
"""
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SRC = hostc.ROOT / "lib/fwpicture.c"
PROGRAM = hostc.ROOT / "tools/host-tests/fwpicture.c"
FAULTS = {
    "half_a_mailbox": ("    if ((s & FULL) && (s & EMPTY)) return false;\n", ""),
    "old_mail_is_an_answer": ("        (void)m->get(FROM);\n", "        break;\n"),
    "old_mail_for_ever": ("        if (left == LEFT_OVER) return UNSENT;\n", ""),
    "a_full_mailbox": ("        if (m->now() >= room) return UNSENT;\n", "        if (m->now() >= room) break;\n"),
    "not_handed_over": ("    m->handed_over();\n", ""),
    "not_taken_back": ("    m->taken_back();\n", ""),
    "any_mail_is_ours": ("if (m->get(FROM) == (m->page_bus | PROPERTY)) break;", "(void)m->get(FROM); break;"),
    "no_last_look": ("        if (!status(m, FROM_STATUS, EMPTY, &is)) return GONE;\n", "        if (late || !status(m, FROM_STATUS, EMPTY, &is)) return GONE;\n"),
    "a_second_is_enough": ("(3000ull * MS)", "(1000ull * MS)"),
    "any_length": ("    if (t->w[0] != length) return GONE;\n", ""),
    "any_code": ("t->w[1] == DONE ? ANSWERED : t->w[1] == NOT_ALL ? REFUSED : GONE", "t->w[1] & DONE ? ANSWERED : GONE"),
    "part_is_all": ("t->w[1] == NOT_ALL ? REFUSED", "t->w[1] == NOT_ALL ? ANSWERED"),
    "part_is_lost": ("t->w[1] == NOT_ALL ? REFUSED", "t->w[1] == NOT_ALL ? GONE"),
    "any_tag": ("t->w[at] == id && ", ""),
    "any_room": ("t->w[at + 1u] == bytes && ", ""),
    "any_word_on_a_tag": ("t->w[at + 2u] == (DONE | bytes)", "(t->w[at + 2u] & DONE)"),
    "a_tag_without_a_word": ("t->w[at + 2u] == (DONE | bytes)", "(t->w[at + 2u] | DONE) == (DONE | bytes)"),
    "silence_is_no": ('*why = "the firmware does not answer"; return FWP_LOST;', '*why = "the firmware does not answer"; return FWP_NONE;'),
    "more_behind_a_look": ("if (!v || t.w[t.n - 1u] != 0) {", "if (!v) {"),
    "given_back_unasked": ("return ask(m, &t) == ANSWERED && said(&t, 2, RELEASE, 0) && t.w[t.n - 1u] == 0 ? FWP_NONE : FWP_UNKNOWN;", "(void)ask(m, &t); return FWP_NONE;"),
    "given_back_without_a_word": ("ask(m, &t) == ANSWERED && said(&t, 2, RELEASE, 0) &&", "ask(m, &t) == ANSWERED &&"),
    "given_back_and_more": ("said(&t, 2, RELEASE, 0) && t.w[t.n - 1u] == 0", "said(&t, 2, RELEASE, 0)"),
    "a_part_is_missing": ("!phys || !virt || !depth || !order || !offset || !mem || !pitch || ", "!phys || !virt || !depth || !order || !mem || !pitch || "),
    "more_behind_the_picture": ("!pitch || t->w[t->n - 1u] != 0)", "!pitch)"),
    "any_width": ("phys[0] != FWP_WIDTH || ", ""), "any_height": ("phys[1] != FWP_HEIGHT || ", ""),
    "any_width_in_memory": ("virt[0] != FWP_WIDTH || ", ""), "any_height_in_memory": (" || virt[1] != FWP_HEIGHT", ""),
    "any_depth": ("depth[0] != DEPTH || ", ""), "any_colours": ("order[0] != RGB || ", ""),
    "moved_right": ("offset[0] != 0 || ", ""), "moved_down": (" || offset[1] != 0) return", ") return"),
    "the_old_picture": ('    if (bus % PAGE != 0) return "the picture that was there before";\n', ""),
    "short_lines": ("pitch[0] < FWP_WIDTH * (DEPTH / 8u) || ", ""), "odd_lines": ("pitch[0] % 4u != 0 || ", ""),
    "a_product_that_wraps": ("(u64)pitch[0] * FWP_HEIGHT > size", "pitch[0] * FWP_HEIGHT > size"),
    "a_byte_too_few": ("(u64)pitch[0] * FWP_HEIGHT > size", "(u64)pitch[0] * FWP_HEIGHT > (u64)size + 1u"),
    "cut_not_translated": ("bus < m->ram_bus || size > m->ram_size || bus - m->ram_bus > m->ram_size - size", "size > m->ram_size", "m->ram_pa + (bus - m->ram_bus)", "(bus & 0x3fffffffu)"),
    "past_the_window": (" || bus - m->ram_bus > m->ram_size - size", ""), "longer_than_the_window": ("size > m->ram_size || ", ""),
    "before_the_firmwares": ("pa < vc || ", ""), "behind_the_firmwares": ("    if (pa < vc || end > vc + vc_size)", "    if (pa < vc)"),
    "not_rounded_out": ("(pa + size + PAGE - 1u) & ~(u64)(PAGE - 1u)", "pa + size"),
    "kept_pages": ('    if (m->is_kept(pa, end - pa)) return "it is where the tree keeps something";\n', ""),
    "kept_at_the_first_byte_alone": ("m->is_kept(pa, end - pa)", "m->is_kept(pa, 1u)"),
    "any_page": ('    if (m->page_bus & 0xfu) { *why = "no page for the question"; return FWP_NONE; }\n', ""),
    "one_or_more": ("if (displays != 1u)", "if (displays == 0u)"), "any_display": ('    if (id != HDMI0) { *why = "the display is not HDMI0"; return FWP_NONE; }\n', ""),
    "no_memory_of_its": ("vc_size == 0 || ", ""), "memory_that_wraps": ("(u64)vc + vc_size > FIRST_GIB", "vc + vc_size > FIRST_GIB"),
    "memory_anywhere": ("(u64)vc + vc_size > FIRST_GIB || ", ""), "memory_of_ours": (" || m->is_ram(vc, vc_size)", ""),
    "a_lost_picture_is_none": ('*why = "no good answer to the question for a picture"; return FWP_UNKNOWN;', '*why = "no good answer to the question for a picture"; return FWP_NONE;'),
    "a_lost_picture_is_given_back": ('*why = "no good answer to the question for a picture"; return FWP_UNKNOWN;', '*why = "no good answer to the question for a picture"; return fwp_give_back(m);'),
    "unsent_is_unknown": ('    case UNSENT:   *why = "the mailbox takes no question"; return FWP_NONE;\n    default:       *why = "no good', '    default:       *why = "no good'),
    "not_given_back": ("    if (*why) return fwp_give_back(m);\n", "    if (*why) return FWP_NONE;\n"),
    "written_before_it_is_judged": ("    struct fwp_picture p;\n    *why = judged(m, &t, at, vc, vc_size, &p);\n", "    struct fwp_picture p = { .pa = 0 };\n    *why = judged(m, &t, at, vc, vc_size, &p);\n    *out = p;\n"),
    "the_whole_is_not_told": (".size = size }", ".size = pitch[0] * FWP_HEIGHT - 1u }"),
}


def check(exe: pathlib.Path, work: pathlib.Path, say) -> int:
    work.mkdir()
    try:
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        say("FAIL it does not end")
        return 1
    (work / "out").write_text(r.stdout + r.stderr)
    for line in r.stdout.splitlines():
        say(line)
    if r.returncode not in (0, 1) or r.stderr:
        say(f"FAIL it ends with {r.returncode}: {r.stderr[:200]}")
        return 1
    return r.returncode


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)
    if check(hostc.build(PROGRAM, SRC, logs / "fwpicture", *hostc.SANE), logs / "true", print):
        print("FAIL")
        return 1
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, check):
        print("FAIL")
        return 1
    cases = (logs / "true" / "out").read_text().splitlines()[-1]
    print(f"PASS: {cases}" + (f", {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
