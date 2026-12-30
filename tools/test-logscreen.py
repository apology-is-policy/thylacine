#!/usr/bin/env python3
"""What the kernel prints is on the picture, letter for letter, whoever prints it and however late.

lib/logscreen.c reads the last bytes that were printed out of a ring that any CPU writes into without a lock, makes lines
of them, and paints the cells that changed. tools/host-tests/logscreen.c drives it with writers that take their places and
fill them when they like, or never, and checks of each byte that it comes once, in its order, or is counted as missing for
a reason; and it compares every pixel with what a simpler terminal gives. BOARD-SCREEN-DESIGN 4 has the rules. The face
(lib/logfont.c) has to be what tools/bake-logfont.py writes.

Needs clang ($CC, or $LLVM_PREFIX's). The code runs under the address and undefined-behaviour sanitizers.
--mutants plants faults in a copy of lib/logscreen.c; each must be seen.
"""
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SRC, FONT = hostc.ROOT / "lib/logscreen.c", hostc.ROOT / "lib/logfont.c"
PROGRAM = hostc.ROOT / "tools/host-tests/logscreen.c"
FAULTS = {
    "past_the_last_number": ("    if (written > LOGRING_END) written = LOGRING_END;\n", ""),
    "an_older_look_goes_on": ("if (r->next >= written) return LOGRING_ALL;", "if (r->next == written) return LOGRING_ALL;"),
    "further_back_than_the_ring": ("    if (written - r->next > LOGRING_PLACES) {", "    if (written - r->next > 2u * LOGRING_PLACES) {"),
    "too_far_on": ("*lost = written - LOGRING_PLACES - r->next;", "*lost = written - r->next;"),
    "any_lap": ("if (place >> 8 == lap) {", "if (place >> 8) {"),
    "an_older_lap_too": ("if (place >> 8 == lap) {", "if (place >> 8 && place >> 8 <= lap) {"),
    "a_newer_lap_too": ("if (place >> 8 == lap) {", "if (place >> 8 >= lap) {"),
    "a_newer_one_is_waited_for": ("if (place >> 8 < lap) {", "if (place >> 8 != lap) {"),
    "nobody_is_waited_for": ("if (!hurry && now_ns - r->since < PATIENCE_NS) return LOGRING_WAIT;", ""),
    "waited_for_ever": ("if (!hurry && now_ns - r->since < PATIENCE_NS)", "if (!hurry)"),
    "waited_for_in_a_hurry": ("if (!hurry && now_ns", "if (now_ns"),
    "a_second_for_each": ("        if (r->next >= r->upto) {\n", "        if (r->next >= r->upto || r->since + PATIENCE_NS <= now_ns) {\n"),
    "one_second_for_all": ("        if (r->next >= r->upto) {\n", "        if (r->upto == 0) {\n"),
    "a_lost_one_is_not_passed": ("    *lost = 1;\n    r->next++;\n", "    *lost = 1;\n    r->next += 2;\n"),
    "a_sequence_eats_lines": ("(c == '\\n' || ++t->length > SEQUENCE)", "(++t->length > SEQUENCE)"),
    "a_sequence_without_an_end": ("(c == '\\n' || ++t->length > SEQUENCE)", "(c == '\\n')"),
    "no_strings": ("        else if (c == ']' || c == 'P' || c == 'X' || c == '^' || c == '_') t->state = STRING;\n", ""),
    "an_escape_is_one_byte": ("        else if (c >= 0x20u && c <= 0x2fu) t->number = NO_NUMBER;\n", ""),
    "a_control_has_no_numbers": ("} else if (c >= 0x20u && c <= 0x3fu) {", "} else if (0) {"),
    "a_control_in_a_control": ("        if (c == 0x1bu) {\n            t->state = ESCAPE;\n            t->number = 0;\n        } else if", "        if"),
    "nothing_is_taken_away": ("            if (c == 'J' && (t->number == 2u || t->number == 3u)) return LOGTEXT_CLEAR;\n", ""),
    "only_the_screen": ("(t->number == 2u || t->number == 3u)", "t->number == 2u"),
    "only_what_scrolled_off": ("(t->number == 2u || t->number == 3u)", "t->number == 3u"),
    "any_erasure": ("(t->number == 2u || t->number == 3u)", "t->number != 9u"),
    "a_line_s_erasure": ("if (c == 'J' && (", "if ((c == 'J' || c == 'K') && ("),
    "a_number_and_another_sign": ("? (u8)(t->number * 10u + (c - '0')) : NO_NUMBER;", "? (u8)(t->number * 10u + (c - '0')) : t->number;"),
    "a_number_past_its_byte": ("t->number < 25u ?", "1 ?"),
    "a_number_of_the_last_sequence": ("            t->state = ESCAPE;\n            t->number = 0;\n        } else", "            t->state = ESCAPE;\n        } else"),
    "a_number_of_long_ago": ("        t->state = ESCAPE;\n        t->number = 0;\n        t->length", "        t->state = ESCAPE;\n        t->length"),
    "two_escapes_are_one_too_many": ("        if (c == 0x1bu) t->number = 0;\n        else if (c == '[')", "        if (c == '[')"),
    "no_reset": ("            if (c == 'c' && t->number == 0) return LOGTEXT_CLEAR;\n", ""),
    "a_letters_set_is_a_reset": ("if (c == 'c' && t->number == 0)", "if (c == 'c')"),
    "taken_from_the_first_line_on": ("    s->top = s->row = s->col = 0;\n    for", "    s->row = s->col = 0;\n    for"),
    "the_text_goes_on_below": ("    s->top = s->row = s->col = 0;\n    for", "    s->top = s->col = 0;\n    for"),
    "the_words_are_left": ("        for (u32 x = 0; x < LOGSCREEN_COLS; x++) s->cell[y][x] = ' ';\n}", "        for (u32 x = 0; x < LOGSCREEN_COLS && y == 0; x++) s->cell[y][x] = ' ';\n}"),
    "a_turn_never_hurries": ("ring, written, now_ns, hurry, &c, &lost)", "ring, written, now_ns, false, &c, &lost)"),
    "a_turn_always_hurries": ("ring, written, now_ns, hurry, &c, &lost)", "ring, written, now_ns, true, &c, &lost)"),
    "a_string_ends_with_a_bell_alone": ("        else if (c == 0x1bu) t->state = STRING_ESCAPE;\n", ""),
    "any_escape_ends_a_string": ("c == '\\\\' ? PLAIN : c == 0x1bu ? STRING_ESCAPE : STRING", "PLAIN"),
    "two_escapes_in_a_string": ("c == 0x1bu ? STRING_ESCAPE : STRING", "STRING"),
    "a_box_for_each_byte": ("if (c >= 0x80u && c < 0xc0u && t->more) {", "if (0) {"),
    "stray_bytes_are_hidden": ("if (c >= 0x80u && c < 0xc0u && t->more) {", "if (c >= 0x80u && c < 0xc0u) {"),
    "the_rest_is_not_counted": ("        t->more--;\n", ""),
    "controls_are_letters": ("return c >= 0x20u && c < 0x7fu ? c : BOX;", "return c < 0x7fu && c != 5u ? c : BOX;"),
    "left_is_right": ("px[x] = (u32)in[bits >> 24 & 15u] << 16 | in[bits >> 28];", "px[x] = (u32)in[bits >> 28] << 16 | in[bits >> 24 & 15u];"),
    "pitch_is_width": ("* (to.pitch / 4u) + col", "* (LOGSCREEN_COLS * LOGSCREEN_CELL_W / 2u) + col"),
    "a_lower_line": ("(line * LOGSCREEN_CELL_H + y)", "(line * LOGSCREEN_CELL_H + (y ^ 1u))"),
    "half_the_ink": ("    [OF_LOG]   = INK(0u, 0u, 0u, 216u, 216u, 216u),", "    [OF_LOG]   = INK(0u, 0u, 0u, 216u, 108u, 216u),"),
    "no_label": ("x < sizeof(label) - 1u ? (u8)label[x] : ' '", "' '"),
    "not_all_is_black": ("for (u32 y = 1; y < LINES; y++)", "for (u32 y = 1; y < LINES - 1u; y++)"),
    "the_beginning_is_not_the_beginning": ("    s->at = (struct logring_reader){ 0 };\n", ""),
    "nothing_missing_yet": ("    s->missing = 0;\n    clear", "    clear"),
    "an_old_sequence": ("    s->text = (struct logtext){ 0 };\n    s->missing", "    s->missing"),
    "a_line_is_not_cleared": ("    for (u32 x = 0; x < LOGSCREEN_COLS; x++) is[x] = ' ';\n", "    (void)is;\n"),
    "a_line_too_few": ("if (s->row + 1u < LOGSCREEN_LOG) {", "if (s->row + 2u < LOGSCREEN_LOG) {"),
    "a_line_goes_on_where_it_was": ("static void line(struct logscreen *s) {\n    s->col = 0;\n", "static void line(struct logscreen *s) {\n"),
    "a_tab_is_a_space": ("s->col = (s->col / TAB + 1u) * TAB; break;", "s->col++; break;"),
    "back_past_the_beginning": ("s->col -= s->col != 0; break;", "s->col = s->col ? s->col - 1u : LOGSCREEN_COLS - 1u; break;"),
    "a_long_line_is_cut": ("        if (s->col >= LOGSCREEN_COLS) line(s);\n", "        if (s->col >= LOGSCREEN_COLS) break;\n"),
    "missing_is_not_told": ("    if (s->missing == 0) return;\n", "    s->missing = 0; if (s->missing == 0) return;\n"),
    "missing_is_told_again": ("    s->missing = 0;\n}", "}"),
    "missing_at_the_end_is_not_told": ("    tell_missing(s);\n    for (u32 y", "    for (u32 y"),
    "a_gap_in_a_sequence": ("            s->missing += lost;\n            s->text = (struct logtext){ 0 };\n", "            s->missing += lost;\n"),
    "one_is_missing_not_many": ("s->missing += lost;", "s->missing += 1u;"),
    "all_is_painted": ("            if (s->shown[y][x] == want[x]) continue;\n", ""),
    "painted_again": ("            s->shown[y][x] = want[x];\n", ""),
    "a_hole_is_not_told": ("    return is == LOGRING_WAIT;", "    return false;"),
    "the_label_is_written_on": ("draw(s->to, 1u + y, x, want[x], OF_LOG);", "draw(s->to, y, x, want[x], OF_LOG);"),
    "last_words_over_the_log": ("draw(l->to, 1u + LOGSCREEN_LOG + l->row %", "draw(l->to, LOGSCREEN_LOG + l->row %"),
    "last_words_past_the_picture": ("if (what < 0x20u || l->row >= 2u * LOGSCREEN_LAST) return;", "if (what < 0x20u) return;", "l.row < 2u * LOGSCREEN_LAST; ) {", "; ) {"),
    "one_column": ("if (what < 0x20u || l->row >= 2u * LOGSCREEN_LAST) return;", "if (what < 0x20u || l->row >= LOGSCREEN_LAST) return;"),
    "columns_of_one_width": ("(right ? LOGSCREEN_COLS - LOGSCREEN_LEFT : LOGSCREEN_LEFT - 1u)", "LOGSCREEN_LEFT - 1u"),
    "no_gap_between_them": (": LOGSCREEN_LEFT - 1u)", ": LOGSCREEN_LEFT)"),
    "the_right_one_over_the_left": ("(l->row < LOGSCREEN_LAST ? 0 : LOGSCREEN_LEFT) + l->col++", "l->col++"),
    "an_empty_line_first": ("    if (what == LOGTEXT_LINE && !l->begun) return;", "    if (0) return;"),
    "no_empty_line_ever": ("    if (what == LOGTEXT_LINE && !l->begun) return;", "    if (what == LOGTEXT_LINE && l->col == 0) return;"),
    "nothing_is_left_out": ("        if (at.next >= without.from && at.next < without.to) at.next = without.to;\n", ""),
    "left_out_from_its_beginning_alone": ("at.next >= without.from && at.next < without.to", "at.next == without.from && at.next < without.to"),
    "one_more_is_left_out": ("at.next < without.to) at.next = without.to;", "at.next <= without.to) at.next = without.to + 1u;"),
    "a_long_last_line_is_cut": (" || (what >= 0x20u && l->col >= (right ? LOGSCREEN_COLS - LOGSCREEN_LEFT : LOGSCREEN_LEFT - 1u))) {", " || (right && l->col > 9999u)) {"),
    "last_words_return": ("    if (what == LOGTEXT_RETURN) l->col = 0;\n", ""),
    "last_words_tab": ("    if (what == LOGTEXT_TAB) l->col = (l->col / TAB + 1u) * TAB;\n", ""),
    "last_words_back": ("    if (what == LOGTEXT_BACK) l->col -= l->col != 0;\n", ""),
    "last_words_from_the_beginning": (".next = words.from };", ".next = 0 };"),
    "last_words_wait": ("logring_next(&at, ring, words.to, 0, true, &c, &lost)", "logring_next(&at, ring, words.to, 0, false, &c, &lost)"),
    "last_words_gaps": ("            gone += lost;\n", ""),
    "last_words_ground": ("    for (u32 y = 0; y < LOGSCREEN_LAST; y++)\n        for (u32 x = 0; x < LOGSCREEN_COLS; x++) draw(to, 1u + LOGSCREEN_LOG + y, x, ' ', OF_LAST);\n", ""),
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
    if subprocess.run([sys.executable, str(hostc.ROOT / "tools/bake-logfont.py"), "--check"]).returncode:
        print("FAIL")
        return 1
    font = hostc.compiled(FONT, logs / "the-face.o", "-c")
    if check(hostc.build(PROGRAM, SRC, logs / "logscreen", *hostc.SANE, str(font)), logs / "true", print):
        print("FAIL")
        return 1
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, check, [FONT]):
        print("FAIL")
        return 1
    print("PASS" + (f": {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
