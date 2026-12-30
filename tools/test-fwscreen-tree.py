#!/usr/bin/env python3
"""Where a Raspberry Pi's firmware is asked for a picture, and which registers are the display's, by the device tree.

arch/arm64/fwscreen_tree.c says where the mailbox is, by which address the firmware has our page and our memory, and what the
kernel holds while it draws. A wrong answer writes into some other device, or has the firmware write into memory of ours. Here it
reads the tree of the uConsole with a Compute Module 4, as it is and with one thing changed at a time.

Needs clang ($CC, or $LLVM_PREFIX's). The code runs under the address and undefined-behaviour sanitizers.
--mutants plants faults in a copy of arch/arm64/fwscreen_tree.c; each must be seen.
"""
from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import fdt  # noqa: E402
import hostc  # noqa: E402

SRC = hostc.ROOT / "arch/arm64/fwscreen_tree.c"
OTHERS = [hostc.ROOT / x for x in ("lib/dtb.c", "mm/ramtree.c", "mm/rammap.c")]
PROGRAM = hostc.ROOT / "tools/host-tests/fwscreen-tree.c"
BOARD = hostc.ROOT / "tools/host-tests/dtb/uconsole-cm4.dts"

PAGE, REACH = 0x412000, 1 << 36
FOUND = "mailbox fe00b880\npage c0412000\nwindow c0000000>0+40000000\n"
# The transposer; the pixel valves 0 and 1, DPI, DSI0 and the pixel valve 2, side by side; the pixel valve 4; the HVS; DSI1; the pixel valve 3
# and VEC; both HDMI with what is beside them.
HELD = [(0xfe004, 1), (0xfe206, 5), (0xfe216, 1), (0xfe400, 8), (0xfe700, 1), (0xfec12, 2), (0xfef00, 3), (0xfef04, 4), (0xfef09, 1), (0xfef20, 1)]
NO_FIRMWARE, TWO, NO_DISPLAY = "this board has no such firmware", "the device tree has two such firmwares", "no display that we know"
NO_MAILBOX = "the device tree does not say which mailbox is the firmware's"
NO_REGISTERS, OVER = "the mailbox's registers cannot be used", "the mailbox's registers lie over memory"
NO_WAY = "the device tree does not say where the firmware has our memory"
NO_PLACE = "the device tree does not place all of the display's registers"

FAULTS: dict[str, tuple[str, ...]] = {
    "two_firmwares": ('        if (dtb_node_enabled(node)) return "the device tree has two such firmwares";\n', "        (void)node;\n"),
    "one_that_is_off_counts": ("        if (dtb_node_enabled(node)) return", "        return"),
    "no_display_needed": ("if (!dtb_next_compat(fwscreen_display(0), &other) || dtb_node_reg(other, 0, &pa, &size) != DTB_REG_OK) return", "if (0) return"),
    "a_display_without_a_place": (" || dtb_node_reg(other, 0, &pa, &size) != DTB_REG_OK) return", ") return"),
    "a_display_that_is_on": ("!dtb_next_compat(fwscreen_display(0), &other)", "!dtb_first_enabled(fwscreen_display(0), &other)"),
    "some_are_nowhere": ('    if (!all_placed()) return "the device tree does not place all of the display\'s registers";\n', "    (void)all_placed;\n"),
    "the_first_kind_alone": ("for (u32 i = 0; fwscreen_display(i); i++)", "for (u32 i = 0; i < 1; i++)"),
    "registers_that_cannot_be_read": ("            if (regs < 0) return false;\n", ""),
    "a_register_that_is_nowhere": ("if (dtb_node_reg(node, (u32)at, &pa, &size) == DTB_REG_BAD) return false;", "(void)dtb_node_reg(node, (u32)at, &pa, &size);"),
    "the_first_register_alone": ("for (int at = 0; at < regs; at++)", "for (int at = 0; at < regs && at < 1; at++)"),
    "no_mailbox_named": ("if (!dtb_node_mailbox(firmware, &mailbox) || ", "if (!dtb_first_enabled(MAILBOX, &mailbox) || "),
    "a_mailbox_that_is_off": ("!dtb_node_enabled(mailbox) || ", ""),
    "a_mailbox_of_any_kind": (" || !dtb_node_compat(mailbox, MAILBOX))", ")"),
    "short_registers": ("size < FWSCREEN_MAILBOX || ", ""),
    "a_register_too_many": ("size < FWSCREEN_MAILBOX || ", "size <= FWSCREEN_MAILBOX || "),
    "crooked_registers": (" || (pa & 3u) != 0) return", ") return"),
    "over_two_pages": ("pa - first > PAGE_SIZE - FWSCREEN_MAILBOX || ", ""),
    "one_place_less": ("pa - first > PAGE_SIZE - FWSCREEN_MAILBOX || ", "pa - first >= PAGE_SIZE - FWSCREEN_MAILBOX || "),
    "past_all_addresses": ("first >= reach || PAGE_SIZE > reach - first", "0"),
    "past_the_last_page": ("first >= reach || PAGE_SIZE > reach - first", "first > reach"),
    "one_page_less": ("first >= reach || PAGE_SIZE > reach - first", "first >= reach || PAGE_SIZE >= reach - first"),
    "over_memory": ('    if (ram_touches(m, pa, FWSCREEN_MAILBOX)) return "the mailbox\'s registers lie over memory";\n', "    (void)m;\n"),
    "over_ram_alone": ("ram_touches(m, pa, FWSCREEN_MAILBOX)", "ram_meets_ram(m, pa, FWSCREEN_MAILBOX)"),
    "on_any_bus": ("bus != other || ", ""),
    "the_first_window": ("if (got == DTB_REG_BAD) return false;", "if (got == DTB_REG_BAD) return false;\n        if (i != 0) break;"),
    "bad_windows_passed_over": ("if (got == DTB_REG_BAD) return false;", "if (got == DTB_REG_BAD) break;"),
    "a_window_of_two_ends": ("if (found) return false;", ""),
    "a_window_past_32_bits": (" || size > 1ull << 32 || dev > (1ull << 32) - size) continue;", ") continue;"),
    "a_window_up_to_32_bits": ("dev > (1ull << 32) - size", "dev >= (1ull << 32) - size"),
    "a_window_before_the_page": ("        if (page - pa > size - PAGE_SIZE) continue; ", ""),
    "a_window_for_half_a_page": ("page - pa > size - PAGE_SIZE", "page - pa >= size"),
    "a_window_for_all_but_the_last_page": ("page - pa > size - PAGE_SIZE", "page - pa >= size - PAGE_SIZE"),
    "a_window_that_wraps": ("size < PAGE_SIZE || ", ""),
    "the_page_is_not_moved": ("(u32)(dev + (page - pa))", "(u32)(dev + page)"),
    "the_window_is_not_told": ("        r->ram_pa = pa;\n", ""),
    "the_length_is_not_told": ("        r->ram_size = size;\n", ""),
    "the_bus_is_not_told": ("        r->ram_bus = (u32)dev;\n", ""),
    "the_place_is_the_pages": ("    r->mailbox = pa;\n", "    r->mailbox = first;\n"),
    "a_valve_left_out": ('"brcm,bcm2711-pixelvalve3", ', ""),
    "the_second_panel_left_out": (' "brcm,bcm2711-dsi1",', ""),
    "the_transposer_left_out": ('        "brcm,bcm2835-txp",         // writes a picture to memory\n', ""),
    "the_other_socket_left_out": (' "brcm,bcm2711-hdmi1",', ""),
}


def cases() -> dict[str, tuple[bytes, int, int, str]]:
    """Each: a tree, the page of the questions, the end of all addresses, and the answer; an answer of one line is a refusal."""
    cm4 = BOARD.read_text()

    def tree(*swaps: tuple[str, str]) -> bytes:
        text = cm4
        for old, new in swaps:
            if text.count(old) != 1:
                sys.exit(f"FAIL: the fixture does not hold {old!r} once")
            text = text.replace(old, new)
        return fdt.encode(*fdt.parse(text))
    regs = "reg = <0x7e00b880 0x40>;"
    windows = "dma-ranges = <0xc0000000 0x0 0x00000000 0x40000000>,\n\t\t\t     <0x7c000000 0x0 0xfc000000 0x03800000>;"
    firmware = '\t\tfirmware {\n\t\t\tcompatible = "raspberrypi,bcm2835-firmware", "simple-mfd";\n'
    mailbox = '\t\tmailbox@7e00b880 {\n\t\t\tcompatible = "brcm,bcm2835-mbox";\n'
    hvs = '\t\t\tcompatible = "brcm,bcm2711-hvs";\n'
    second = '\t\tfirmware@1 { compatible = "raspberrypi,bcm2835-firmware"; mboxes = <0x31>;'
    way = lambda *w: (windows, "dma-ranges = " + ", ".join(f"<{b:#x} {p >> 32:#x} {p & 0xffffffff:#x} {n:#x}>" for b, p, n in w) + ";")  # noqa: E731
    out: dict[str, tuple[bytes, int, int, str]] = {}

    def case(name: str, answer: str, *swaps: tuple[str, str], page: int = PAGE, reach: int = REACH) -> None:
        out[name] = tree(*swaps), page, reach, answer
    case("the-board", FOUND)
    case("no-firmware", NO_FIRMWARE, (firmware, firmware.replace("bcm2835-firmware", "bcm2835-else")))
    case("firmware-off", NO_FIRMWARE, (firmware, firmware + '\t\t\tstatus = "disabled";\n'))
    case("two-firmwares", TWO, (firmware, second + " };\n" + firmware))
    case("two-firmwares-one-off", FOUND, (firmware, second + ' status = "disabled"; };\n' + firmware))
    case("two-firmwares-one-off-behind", FOUND, ("\t\tcprman@7e101000 {\n", second + ' status = "disabled"; };\n\t\tcprman@7e101000 {\n'))
    case("no-display", NO_DISPLAY, (hvs, hvs.replace("2711-hvs", "2712-hvs")))
    case("a-display-without-registers", NO_DISPLAY, ("\t\t\treg = <0x7e400000 0x8000>;\n", ""))
    # A part of the display that no address of ours reaches, or whose registers are half a number: nobody could hold it.
    case("a-valve-that-is-nowhere", NO_PLACE, ("reg = <0x7ec12000 0x100>;", "reg = <0x5ec12000 0x100>;"))
    case("a-valve-with-half-a-register", NO_PLACE, ("reg = <0x7e207000 0x100>;", "reg = <0x7e207000 0x100 0x7e207100>;"))
    case("a-second-register-that-is-nowhere", NO_PLACE, ("reg = <0x7ef04500 0x100>,", "reg = <0x7ef04500 0x100>, <0x5ef04500 0x100>,"))
    case("a-valve-without-registers", FOUND, ("\t\t\treg = <0x7e216000 0x100>;\n", ""))
    case("no-mailbox-named", NO_MAILBOX, ("\t\t\tmboxes = <0x31>;\n", ""))
    case("mailbox-of-nobody", NO_MAILBOX, ("mboxes = <0x31>;", "mboxes = <0x99>;"))
    case("mailbox-off", NO_MAILBOX, (mailbox, mailbox + '\t\t\tstatus = "disabled";\n'))
    case("mailbox-of-another-kind", NO_MAILBOX, (mailbox, mailbox.replace("bcm2835-mbox", "bcm2836-mbox")))
    case("mailbox-too-short", NO_REGISTERS, (regs, "reg = <0x7e00b880 0x3c>;"))
    case("mailbox-crooked", NO_REGISTERS, (regs, "reg = <0x7e00b882 0x40>;"))
    case("mailbox-to-the-pages-end", FOUND.replace("fe00b880", "fe00bfc0"), (regs, "reg = <0x7e00bfc0 0x40>;"))
    case("mailbox-into-the-next-page", NO_REGISTERS, (regs, "reg = <0x7e00bfc4 0x40>;"))
    case("mailbox-in-the-last-page", FOUND, reach=0xfe00c000)
    case("mailbox-past-the-last-page", NO_REGISTERS, reach=0xfe00b000)
    case("mailbox-far-past-it", NO_REGISTERS, reach=0xfd000000)
    ranges = "ranges = <0x7e000000 0x0 0xfe000000 0x01800000>,"
    case("mailbox-over-ram", OVER, (ranges, ranges.replace("0x0 0xfe000000", "0x0 0x20000000")))
    case("mailbox-over-what-is-kept", OVER, ("\t\tnvram@0 {", "\t\tkeep@fe00b880 { reg = <0x0 0xfe00b880 0x40>; };\n\t\tnvram@0 {"))
    case("mailbox-beside-what-is-kept", OVER, ("\t\tnvram@0 {", "\t\tkeep@fe00b000 { reg = <0x0 0xfe00b000 0x10>; };\n\t\tnvram@0 {"))
    case("mailbox-on-another-bus", NO_WAY, (mailbox, mailbox.replace("mailbox@", "far { #address-cells = <1>; #size-cells = <1>; ranges; dma-ranges = <0xc0000000 0xc0000000 0x40000000>; mailbox@")),
         ("\t\t\tphandle = <0x31>;\n\t\t};\n", "\t\t\tphandle = <0x31>;\n\t\t}; };\n"))
    case("no-windows", NO_WAY, (windows, ""))
    case("windows-of-half-a-tuple", NO_WAY, (windows, "dma-ranges = <0xc0000000 0x0 0x00000000 0x40000000>, <0x7c000000>;"))
    case("a-bad-window-behind", NO_WAY, way((0xc0000000, 0, 0x40000000), (0x7c000000, (1 << 64) - 0x1000, 0x2000)))
    case("window-second", FOUND, way((0x7c000000, 0xfc000000, 0x03800000), (0xc0000000, 0, 0x40000000)))
    case("window-twice", NO_WAY, way((0xc0000000, 0, 0x40000000), (0x40000000, 0, 0x40000000)))
    case("window-of-more", FOUND.replace("page c0412000", "page 80412000").replace("c0000000>0+40000000", "80000000>0+80000000"), way((0x80000000, 0, 0x80000000)))
    case("window-past-32-bits", NO_WAY, way((0xc0000000, 0, 0x40001000)))
    case("window-that-begins-higher", "mailbox fe00b880\npage c0012000\nwindow c0000000>400000+100000\n", way((0xc0000000, 0x400000, 0x100000)))
    case("window-behind-the-page", NO_WAY, way((0xc0000000, 0x413000, 0x100000)))
    case("window-up-to-the-page", NO_WAY, way((0xc0000000, 0, 0x412000)))
    case("window-to-half-the-page", NO_WAY, way((0xc0000000, 0, 0x412800)))
    case("window-to-the-pages-end", "mailbox fe00b880\npage c0412000\nwindow c0000000>0+413000\n", way((0xc0000000, 0, 0x413000)))
    case("window-of-less-than-a-page", NO_WAY, way((0xc0000000, 0x412000, 0x800)))
    return out


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)
    trees, todo = logs / "trees", cases()
    trees.mkdir()
    for name, (blob, _, _, _) in todo.items():
        (trees / f"{name}.dtb").write_bytes(blob)
    held = "".join(f"held {at << 12:x}-{at + n << 12:x}\n" for at, n in HELD)

    def check(exe: pathlib.Path, work: pathlib.Path, say) -> int:
        work.mkdir()
        bad = 0
        lines = [f"{trees / name}.dtb {work / name}.text {page:x} {reach:x}" for name, (_, page, reach, _) in todo.items()]
        for (name, (_, _, _, answer)), code in zip(todo.items(), hostc.answers(exe, [], lines, work / "stderr")):
            text = (work / f"{name}.text").read_text() if (work / f"{name}.text").exists() else ""
            why = f"the program ends with {code}" if code else ""
            want = answer if answer.endswith("\n") else f"no: {answer}\n"
            if not why and not text.startswith(want):
                why = f"it says {text.splitlines()[0]!r}, not {want.splitlines()[0]!r}"
            if not why and name in ("the-board", "no-firmware") and text != want + held:
                why = f"it holds {text[len(want):].split()!r}"
            say(f"{'FAIL' if why else 'ok  '} {name}{': ' + why if why else ''}")
            bad += bool(why)
        return bad

    objects = [str(hostc.compiled(x, logs / f"{x.stem}.o", "-c", *hostc.SANE)) for x in OTHERS]
    if check(hostc.build(PROGRAM, SRC, logs / "fwscreen-tree", *hostc.SANE, *objects), logs / "true", print):
        print("FAIL")
        return 1
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, check, OTHERS):
        print("FAIL")
        return 1
    print(f"PASS: {len(todo)} trees" + (f", {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
