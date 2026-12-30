#!/usr/bin/env python3
"""From a board's device tree to the pages that the kernel gives out.

mm/ramtree.c fills the map of memory from the tree and from where the loader put the
kernel, the tree and the initial file system; the page frames are laid into it, and the
buddy gets what is left. The layouts of two boards are written down here by hand, and so
is what is said of boards on which something lies over something else.

Needs clang ($CC, or $LLVM_PREFIX's). The code runs under the address and undefined-
behaviour sanitizers. --mutants plants faults in a copy of mm/ramtree.c; each must be
seen.
"""
from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import fdt  # noqa: E402
import hostc  # noqa: E402

SRC = hostc.ROOT / "mm/ramtree.c"
CONSOLE = hostc.ROOT / "arch/arm64/console_tree.c"
OTHERS = [hostc.ROOT / x for x in ("lib/dtb.c", "mm/rammap.c", "mm/buddy.c", "arch/arm64/directmap.c")] + [CONSOLE]
PROGRAM = hostc.ROOT / "tools/host-tests/board-ram.c"
FAKES = hostc.ROOT / "tools/host-tests/ram-env"
BOARDS = hostc.ROOT / "tools/host-tests/dtb"

GIB9 = 9 << 30
# image, its end, tree, its size, reach
AT_CM4 = (0x80000, 0x792000, 0x1000000, 0x5000, GIB9)
AT_VIRT = (0x40080000, 0x40792000, 0x4a000000, 0x100000, GIB9)

# The devices below `soc` reach the first GiB, those on `emmc2-bus` all but the top. 0xfc000 frames
# of 48 bytes are 0x2f40000: no room before the file system.
CM4 = """bank 0-3b400000
bank 40000000-fc000000
held 0-792000
held 1000000-1005000
held 1400000-5400000
held 8000000-8400000
held 3ef74000-3ef76000
nomap 3ef74000-3ef76000
devices 1400000-5400000
frames 8400000-b340000
free 792000-1000000
free 1005000-1400000
free 5400000-8000000
free b340000-3b400000
free 40000000-fc000000
pages 1012736
"""
# The same board with no memory for devices, for its frames.
BARE = CM4.replace("held 1400000-5400000\n", "").replace("devices 1400000-5400000\nframes 8400000-b340000", "devices: no room\nframes 1005000-3f45000").replace(
    "free 1005000-1400000\nfree 5400000-8000000\nfree b340000-3b400000", "free 3f45000-8000000\nfree 8400000-3b400000")
VIRT = """bank 40000000-c0000000
held 40000000-40792000
held 48000000-49000000
held 4a000000-4a100000
frames 40792000-41f92000
free 41f92000-48000000
free 49000000-4a000000
free 4a100000-c0000000
pages 524288
"""
CLASH = "contradicts itself in the device tree"
FULL = "finds no place in the map of memory"
OUTSIDE = "does not lie in one bank of the memory in use"


def cases() -> dict[str, tuple[bytes, tuple[int, ...], str]]:
    """Each: a tree, where things lie, and the whole answer."""
    texts = {name: (BOARDS / f"{name}.dts").read_text() for name in ("uconsole-cm4", "qemu-virt")}

    def blob(name: str, *swaps: tuple[str, str]) -> bytes:
        text = texts[name]
        for old, new in swaps:
            if text.count(old) != 1:
                sys.exit(f"FAIL: {name} does not hold {old!r} once")
            text = text.replace(old, new)
        return fdt.encode(*fdt.parse(text))

    def cm4(*swaps, at=AT_CM4, **moved):
        names = ("image", "image_end", "tree", "tree_size", "reach")
        return blob("uconsole-cm4", *swaps), tuple(moved.get(n, x) for n, x in zip(names, at))

    def virt(*swaps, **moved):
        names = ("image", "image_end", "tree", "tree_size", "reach")
        return blob("qemu-virt", *swaps), tuple(moved.get(n, x) for n, x in zip(names, AT_VIRT))
    release = "cpu-release-addr = <0x0 0x000000f0>;"
    nvram = "reg = <0x0 0x3ef750a0 0x1b4>;"
    secure = '\tsecram@e000000 { device_type = "memory"; status = "disabled"; reg = <0x0 0xe000000 0x0 0x1000000>; };\n'
    word = lambda at: (release, f"cpu-release-addr = <0x0 {at:#x}>;")  # noqa: E731
    initrd = lambda a, b: (("<0x08000000>", f"<{a:#x}>"), ("<0x08400000>", f"<{b:#x}>"))  # noqa: E731
    memory = "reg = <0x0 0x40000000 0x0 0x80000000>;"
    many = "".join(f"\t\tkeep@{i} {{ reg = <0x0 {0x10000000 + i * 0x2000:#x} 0x1000>; }};\n" for i in range(40))
    out = {
        "uconsole-cm4": (*cm4(), CM4),
        "qemu-virt": (*virt(), VIRT),
        # The kernel may lie at 2 MiB and a half as well; what is below is still firmware's page 0.
        "cm4-kernel-at-280000": (*cm4(image=0x280000, image_end=0x992000), CM4.replace("held 0-792000", "held 0-1000\nheld 200000-992000")
                                 .replace("free 792000-1000000", "free 1000-200000\nfree 992000-1000000")),
        # A disabled CPU waits as the others do, and its word may lie anywhere.
        "cm4-word-elsewhere": (*cm4((release, 'status = "disabled"; cpu-release-addr = <0x0 0x04000ff8>;')),
                               CM4.replace("held 1400000-5400000\nheld 8000000-8400000", "held 4000000-4001000\nheld 8000000-c400000").replace("devices 1400000-5400000\nframes 8400000-b340000", "devices 8400000-c400000\nframes 1005000-3f45000")
                               .replace("free 1005000-1400000\nfree 5400000-8000000\nfree b340000-3b400000", "free 3f45000-4000000\nfree 4001000-8000000\nfree c400000-3b400000")),
        # Firmware may name the tree itself in its table.
        "cm4-table-names-the-tree": (*cm4(("/memreserve/ 0x0 0x1000;", "/memreserve/ 0x0 0x1000; /memreserve/ 0x1000000 0x4321;")), CM4),
        "cm4-reserve-in-a-bank": (*cm4((nvram, "reg = <0x0 0x20000800 0x1000>;")),
                                  CM4.replace("held 3ef74000", "held 20000000-20002000\nheld 3ef74000").replace("nomap 3ef74000", "nomap 20000000-20002000\nnomap 3ef74000")
                                  .replace("free b340000-3b400000", "free b340000-20000000\nfree 20002000-3b400000")),
        "cm4-no-initrd": (*cm4(("linux,initrd-start = <0x08000000>;", ""), ("linux,initrd-end = <0x08400000>;", "")), CM4.replace("held 8000000-8400000\n", "").replace("frames 8400000-b340000", "frames 5400000-8340000").replace("free 5400000-8000000\nfree b340000-3b400000", "free 8340000-3b400000")),
        # 12 GiB: the lowest 8 are used, and they have 96 MiB of frames.
        "virt-12-gib": (*virt((memory, "reg = <0x0 0x40000000 0x3 0x0>;")), VIRT.replace("bank 40000000-c0000000", "bank 40000000-340000000")
                        .replace("frames 40792000-41f92000\nfree 41f92000-48000000\nfree 49000000-4a000000\nfree 4a100000-c0000000", "frames 40792000-46792000\nfree 46792000-48000000\nfree 49000000-4a000000\nfree 4a100000-240000000").replace("524288", "2097152")),
        # RAM at 0 and nobody who names page 0.
        "virt-from-zero": (*virt((memory, "reg = <0x0 0x0 0x0 0x80000000>;"), image=0x280000, image_end=0x992000), """bank 0-80000000
held 0-1000
held 200000-992000
held 48000000-49000000
held 4a000000-4a100000
frames 992000-2192000
free 1000-200000
free 2192000-48000000
free 49000000-4a000000
free 4a100000-80000000
pages 524288
"""),
        "virt-low-reach": (*virt(reach=0x80000000), VIRT.replace("frames 40792000-41f92000\nfree 41f92000", "frames 40792000-41392000\nfree 41392000").replace("-c0000000\npages 524288", "-80000000\npages 262144")),

        # Its last byte is a page that no device has, and that nobody can be given.
        "cm4-bank-ends-in-a-page": (*cm4(("0x3b400000>,", "0x3b400001>,")), "ram 0-3b401000\nram 40000000-fc000000\n" + CM4),
        "cm4-bank-of-half-a-page": (*cm4(("0xbc000000>;", "0xbc000000>, <0x0 0xfd000800 0x800>;")),
                                    "ram 0-3b400000\nram 40000000-fc000000\nram fd000000-fd001000\n" + CM4),
        "virt-secure-ram": (*virt(("\tpl031@9010000 {", secure + "\tpl031@9010000 {")),
                            VIRT.replace("held 40000000", "held e000000-f000000\nheld 40000000").replace("frames", "nomap e000000-f000000\nframes")),
        "cm4-kept-twice-okay": (*cm4((nvram, 'reg = <0x0 0x20000000 0x1000>; status = "okay";')),
                                CM4.replace("held 3ef74000", "held 20000000-20001000\nheld 3ef74000").replace("nomap 3ef74000", "nomap 20000000-20001000\nnomap 3ef74000")
                                .replace("free b340000-3b400000", "free b340000-20000000\nfree 20001000-3b400000")),
        # The word may share a page with the tree, but not a byte.
        "cm4-word-behind-the-tree": (*cm4(word(0x1004ff8), tree_size=0x4ff8), CM4),
        "word-in-the-kernel": (*cm4(word(0x791ff8)), "the word that releases a CPU lies over the kernel\n"),
        "word-in-the-tree": (*cm4(word(0x1000000)), "the word that releases a CPU lies over the device tree\n"),
        "word-in-the-initrd": (*cm4(word(0x83ffff8)), "the word that releases a CPU lies over the initial file system\n"),
        "half-an-initrd": (*cm4(("linux,initrd-start = <0x08000000>;", "")), f"the initial file system {CLASH}\n"),

        "tree-over-kernel": (*cm4(tree=0x791000), "the device tree lies over the kernel\n"),
        "initrd-over-kernel": (*cm4(*initrd(0x791fff, 0x800000)), "the initial file system lies over the kernel\n"),
        "initrd-over-tree": (*cm4(*initrd(0x1004fff, 0x1200000)), "the initial file system lies over the device tree\n"),
        "initrd-behind-tree": (*cm4(*initrd(0x1005000, 0x1200000)), CM4.replace("held 1000000-1005000", "held 1000000-1200000").replace("held 8000000-8400000\n", "").replace("frames 8400000-b340000", "frames 5400000-8340000")
                               .replace("free 1005000-1400000\nfree 5400000-8000000\nfree b340000-3b400000", "free 1200000-1400000\nfree 8340000-3b400000")),
        "kernel-over-firmware": (*cm4(("/memreserve/ 0x0 0x1000;", "/memreserve/ 0x791000 0x10;")), "the kernel lies over memory that firmware keeps\n"),
        "kernel-in-the-hole": (*cm4(image=0x3b280000, image_end=0x3b992000), f"the kernel {OUTSIDE}\n"),
        "tree-in-the-hole": (*cm4(tree=0x3c000000), f"the device tree {OUTSIDE}\n"),
        "initrd-in-the-hole": (*cm4(*initrd(0x3b000000, 0x3b400001)), f"the initial file system {OUTSIDE}\n"),
        "initrd-above-the-reach": (*cm4(*initrd(0x7ff00000, 0x80100000), reach=0x80000000), f"the initial file system {OUTSIDE}\n"),
        "tree-on-nomap": (*cm4((nvram, "reg = <0x0 0x01004000 0x10>;")), "the device tree lies where firmware allows no map\n"),
        "initrd-on-nomap": (*cm4((nvram, "reg = <0x0 0x083ff000 0x10>;")), "the initial file system lies where firmware allows no map\n"),
        "bad-bank": (*cm4(("0xbc000000>;", "0xbc000000 0>;")), f"a bank of memory {CLASH}\n"),
        "no-memory": (*cm4(('device_type = "memory";', "")), "the memory is not in the device tree\n"),
        "bad-table": (*cm4(("/memreserve/ 0x0 0x1000;", "/memreserve/ 0xfffffffffffff000 0x1000;")), f"an entry of the table of reserved memory {CLASH}\n"),
        "table-at-the-top": (*cm4(("/memreserve/ 0x0 0x1000;", "/memreserve/ 0xfffffffffffff000 0x10;")), f"an entry of the table of reserved memory {FULL}\n"),
        "reserve-of-an-odd-length": (*cm4((nvram, "reg = <0x0 0x3ef750a0>;")), f"nvram@0 {CLASH}\n"),
        "reserve-that-wraps": (*cm4((nvram, "reg = <0xffffffff 0xfffffff0 0x100>;")), f"nvram@0 {CLASH}\n"),
        "reserve-of-unknown-cells": (*cm4(("reserved-memory {\n\t\t#address-cells = <2>;", "reserved-memory {\n\t\t#address-cells = <3>;")), f"nvram@0 {CLASH}\n"),
        "too-many-reserves": (*cm4(("\t\tnvram@0 {", many + "\t\tnvram@0 {")), f"keep@31 {FULL}\n"),
        "word-of-one-cell": (*cm4((release, "cpu-release-addr = <0xf0>;")), f"the word that releases a CPU {CLASH}\n"),
        "word-not-aligned": (*cm4((release, "cpu-release-addr = <0x0 0xf4>;")), f"the word that releases a CPU {CLASH}\n"),
        # 128 MiB, the kernel at its end, and the file system over most of it.
        "no-room": (*cm4(("<0x0 0x00000000 0x3b400000>, <0x0 0x40000000 0xbc000000>", "<0x0 0x0 0x08000000>, <0x0 0xf0000000 0x1000>"),
                         *initrd(0x1800000, 0x7f00000)), None),
    }
    # What the devices of its two buses reach. The first line is that of `soc` in the CPU's addresses.
    soc, sd = "<0xc0000000 0x0 0x00000000 0x40000000>,\n\t\t\t     <0x7c000000 0x0 0xfc000000 0x03800000>;", "dma-ranges = <0x0 0x00000000 0x0 0x00000000 0xfc000000>;"
    window = lambda at, size, dev=0xc0000000: f"<{dev:#x} {at >> 32:#x} {at & 0xffffffff:#x} {size:#x}>"  # noqa: E731
    above = CM4.replace("held 1400000-5400000\n", "").replace("held 3ef74000-3ef76000", "held 3ef74000-3ef76000\nheld 40000000-44000000").replace("devices 1400000-5400000\nframes 8400000-b340000", "devices 40000000-44000000\nframes 1005000-3f45000").replace(
        "free 1005000-1400000\nfree 5400000-8000000\nfree b340000-3b400000\nfree 40000000", "free 3f45000-8000000\nfree 8400000-3b400000\nfree 44000000")
    at = lambda start: CM4.replace("held 1400000-5400000\n", "").replace("held 3ef74000", f"held {start:x}-{start + (64 << 20):x}\nheld 3ef74000").replace("devices 1400000-5400000\nframes 8400000-b340000", f"devices {start:x}-{start + (64 << 20):x}\nframes 1005000-3f45000").replace(  # noqa: E731
        "free 1005000-1400000\nfree 5400000-8000000\nfree b340000-3b400000", f"free 3f45000-8000000\nfree 8400000-{start:x}\nfree {start + (64 << 20):x}-3b400000")
    none = BARE.replace("devices: no room\n", "")
    within = lambda windows: ("\t\tmailbox@7e00b880 {", f"\t\tbus {{ #address-cells = <1>; #size-cells = <1>; dma-ranges = {windows}; }};\n\t\tmailbox@7e00b880 {{")  # noqa: E731
    short = (soc, window(0, 0x20000000) + ";")
    # What gets through PCI from 0 on, and where in it the function's bus begins.
    behind = lambda lets, start: ("\t\tethernet@7d580000 {", "\t\tpcie { device_type = \"pci\"; #address-cells = <3>; #size-cells = <2>;"  # noqa: E731
        f" dma-ranges = <0x02000000 0x0 0x0 0x0 0x0 {lets}>;\n\t\t\tdev@0,0 {{ #address-cells = <3>; #size-cells = <2>;\n\t\t\t\tbus {{ #address-cells = <1>; #size-cells = <1>;"
        f" dma-ranges = <0xc0000000 0x02000000 {start} 0x20000000>; }}; }}; }};\n\t\tethernet@7d580000 {{")
    out |= {
        "cm4-no-bus-is-limited": (*cm4((f"dma-ranges = {soc}", ""), (sd, "dma-ranges;")), none),
        "cm4-the-limited-one-is-off": (*cm4((f"dma-ranges = {soc}", ""), (sd, ""), ("\treserved-memory {", '\tbus { #address-cells = <1>; #size-cells = <1>; status = "disabled"; dma-ranges = <0x0 0x0 0x0 0x1000>; };\n\treserved-memory {')), none),
        "cm4-reach-above": (*cm4((soc, window(1 << 30, 1 << 30) + ";")), above),
        "cm4-reach-of-48-mib-and-more": (*cm4((soc, f"{window(0x5400000, 0x3000000)}, {window(1 << 30, 1 << 30, 0x40000000)};")), above),
        "cm4-reach-in-no-order": (*cm4((soc, f"{window(1 << 30, 1 << 30)}, {window(0x10000000, 0x10000000, 0x40000000)};")), at(0x10000000)),
        "cm4-reach-in-order": (*cm4((soc, f"{window(0x10000000, 0x10000000)}, {window(1 << 30, 1 << 30, 0x40000000)};")), at(0x10000000)),
        "cm4-reach-from-within-4-mib": (*cm4((soc, window(0x10100000, 0x10000000) + ";")), at(0x10400000)),
        "cm4-reach-of-just-enough": (*cm4((soc, window(0x10100000, 0x4300000) + ";")), at(0x10400000)),
        "cm4-reach-of-a-page-less": (*cm4((soc, window(0x10100000, 0x42ff000) + ";")), BARE),
        "cm4-reach-of-two-halves": (*cm4((soc, f"{window(0x10000000, 0x2000000)}, {window(0x12000000, 0x2000000, 0xc2000000)};")), BARE),
        "cm4-reach-of-nothing": (*cm4((soc, window(0x10000000, 0) + ";")), BARE),
        "cm4-reaches-that-do-not-meet": (*cm4((soc, window(0, 1 << 30) + ";"), (sd, "dma-ranges = <0x0 0x0 0x0 0x40000000 0x40000000>;")), BARE),
        # `soc` would do at 0, the other sends it on to 32 MiB, and there `soc` has to be asked again.
        "cm4-reach-asked-again": (*cm4((soc, f"{window(0, 0x4000000)}, {window(0x10000000, 0x10000000, 0x40000000)};"), (sd, "dma-ranges = <0x0 0x0 0x0 0x2000000 0xfa000000>;")), at(0x10000000)),
        "cm4-reach-cut-short": (*cm4((soc, "<0xc0000000 0x0 0x00000000>;")), BARE.replace("no room", "contradicts itself")),
        # A bus below `soc` that says more than `soc` lets through: over its end and over its start, each with
        # just enough left and with 4 MiB less, and one with nothing.
        "cm4-reach-past-the-bus-above": (*cm4(short, within("<0x0 0xd0000000 0x20000000>")), at(0x10000000)),
        "cm4-reach-past-it-just-enough": (*cm4(short, within("<0x0 0xdc000000 0x10000000>")), at(0x1c000000)),
        "cm4-reach-past-it-too-little": (*cm4(short, within("<0x0 0xdc400000 0x10000000>")), BARE),
        "cm4-reach-before-the-bus-above": (*cm4(within("<0x0 0xb4000000 0x11400000>")), CM4),
        "cm4-reach-before-it-too-little": (*cm4(within("<0x0 0xb4000000 0x11000000>")), BARE),
        "cm4-reach-beside-the-bus-above": (*cm4(within("<0x0 0x90000000 0x10000000>")), BARE),
        # A bus of a PCI function, as the Pi 5's RP1 has it: its window names an address of PCI, three cells.
        "cm4-reach-through-pci": (*cm4(behind("0x0 0xc0000000", "0x0 0x10000000")), at(0x10000000)),
        "cm4-reach-through-pci-cut": (*cm4(behind("0x0 0x20000000", "0x0 0x10000000")), at(0x10000000)),
        "cm4-reach-through-pci-and-nothing": (*cm4(behind("0x0 0x10000000", "0x0 0x10000000")), BARE),
        "cm4-second-reach-cut-short": (*cm4((sd, "dma-ranges = <0x0 0x00000000 0x0 0x00000000>;")), BARE.replace("no room", "contradicts itself")),
        "virt-a-bus-that-reaches-all": (*virt(("\tpl031@9010000 {", "\tbus { #address-cells = <2>; #size-cells = <2>; dma-ranges = <0x0 0x0 0x0 0x0 0x100 0x0>; };\n\tpl031@9010000 {")),
                                        VIRT.replace("held 40000000-40792000", "held 40000000-40792000\nheld 40800000-44800000").replace("frames 40792000-41f92000\nfree 41f92000-48000000", "devices 40800000-44800000\nframes 44800000-46000000\nfree 40792000-40800000\nfree 46000000-48000000")),
    }
    # The same with a direct map that would reach further: 8 GiB are the most that is used.
    out["virt-12-gib-far-reach"] = (out["virt-12-gib"][0], (*AT_VIRT[:4], 1 << 36), out["virt-12-gib"][2])
    out["no-room"] = (*out["no-room"][:2], """bank 0-8000000
bank f0000000-f0001000
held 0-792000
held 1000000-1005000
held 1800000-7f00000
held 3ef74000-3ef76000
nomap 3ef74000-3ef76000
devices: no room
no room for the frames
""")
    return out


FAULTS: dict[str, tuple[str, ...]] = {
    "bad_bank_is_the_last": ("if (r == DTB_REG_BAD) return wrong(f, who, CONTRADICTS, 0, 0);", "if (r == DTB_REG_BAD) break;"),
    "no_bank_is_well": ("return m->banks.n != 0 || wrong(f, \"the memory\", \"is not in the device tree\", 0, 0);", "return true;"),
    "table_unread": ("const enum dtb_reg r = dtb_next_memreserve(&next, &pa, &size);", "const enum dtb_reg r = DTB_REG_NONE;"),
    "bad_table_is_its_end": ("if (r == DTB_REG_BAD) return wrong(f, table, CONTRADICTS, pa, size);", "if (r == DTB_REG_BAD) break;"),
    "table_may_overflow": ("if (!ram_hold(m, pa, size, false)) return wrong(f, table, TOO_MANY, pa, size);", "ram_hold(m, pa, size, false);"),
    "unreadable_reserve": ("if (r.placed && tuples <= 0) return wrong(f, r.name, CONTRADICTS, 0, 0);", ""),
    "a_request_is_a_place": ("if (r.placed && tuples <= 0)", "if (tuples <= 0)"),
    "bad_reserve": ("if (got == DTB_REG_BAD) return wrong(f, r.name, CONTRADICTS, (u64)i, 0);", "if (got == DTB_REG_BAD) continue;"),
    "reserves_may_overflow": ("if (!ram_hold(m, pa, size, r.nomap)) return wrong(f, r.name, TOO_MANY, pa, size);", "ram_hold(m, pa, size, r.nomap);"),
    "nomap_dropped": ("ram_hold(m, pa, size, r.nomap)", "ram_hold(m, pa, size, false)"),
    "words_unread": ("const enum dtb_reg r = dtb_next_release(&node, &pa);", "const enum dtb_reg r = DTB_REG_NONE;"),
    "bad_word": ("if (r == DTB_REG_BAD) return wrong(f, word, CONTRADICTS, 0, 0);", "if (r == DTB_REG_BAD) continue;"),
    "no_limit": ("ram_limit(m, b->reach, SPAN_MAX, RAM_USED_MAX);", ""),
    "no_reach": ("ram_limit(m, b->reach, ", "ram_limit(m, ~0xfffull, "),
    "no_sum": ("SPAN_MAX, RAM_USED_MAX);", "SPAN_MAX, ~0xfffull);"),
    "initrd_unread": ("r == DTB_REG_OK ? 3 : 2", "2"),
    "bad_initrd_is_none": ("if (r == DTB_REG_BAD) return wrong(f, files, CONTRADICTS, 0, 0);", ""),
    "secure_ram_is_ours": ("b.ours ? ram_add_bank(m, b.pa, b.size) : ram_hold(m, b.pa, b.size, true)", "ram_add_bank(m, b.pa, b.size)"),
    "secure_ram_dropped": ("b.ours ? ram_add_bank(m, b.pa, b.size) : ram_hold(m, b.pa, b.size, true)", "!b.ours || ram_add_bank(m, b.pa, b.size)"),
    "secure_ram_mapped": ("ram_hold(m, b.pa, b.size, true)", "ram_hold(m, b.pa, b.size, false)"),
    "word_anywhere": ("for (u32 k = 0; k < n; k++)", "for (u32 k = 0; k < 0; k++)"),
    "word_in_the_last": ("for (u32 k = 0; k < n; k++)", "for (u32 k = 0; k < 2; k++)"),
    "word_of_its_page": ("(struct ram_range){ pa, pa + 8 }", "(struct ram_range){ pa & ~0xfffull, pa + 8 }"),
    "anywhere": ("if (!ram_covers(m, start, size))", "if (false)"),
    "on_nomap": ("if (ram_meets_nomap(m, start, size))", "if (false)"),
    "kernel_over_firmware": ("if (i == 0 && ram_meets_held(m, start, size))", "if (false)"),
    "nothing_over_firmware": ("if (i == 0 && ram_meets_held(m, start, size))", "if (ram_meets_held(m, start, size))"),
    "over_each_other": ("for (u32 k = 0; k < i; k++)", "for (u32 k = 0; k < 0; k++)"),
    "over_the_first_alone": ("for (u32 k = 0; k < i; k++)", "for (u32 k = 0; k < 1 && k < i; k++)"),
    "touching_is_over": ("return a.start < b.end && b.start < a.end;", "return a.start <= b.end && b.start <= a.end;"),
    "page_0_is_free": ("bool ok = !ram_covers(m, 0, PAGE_SIZE) || ram_hold(m, 0, PAGE_SIZE, false);", "bool ok = true;"),
    "page_0_always": ("bool ok = !ram_covers(m, 0, PAGE_SIZE) || ram_hold(m, 0, PAGE_SIZE, false);", "bool ok = ram_hold(m, 0, PAGE_SIZE, false);"),
    "kernel_not_held": ("ok = ok && ram_hold(m, block, b->image.end - block, false);", "(void)block;"),
    "block_not_held": ("const u64 block = b->image.start & ~(IMAGE_BLOCK - 1);", "const u64 block = b->image.start;"),
    "tree_not_held": ("        if (!ram_hold(m, l[i].at.start,", "        if (i != 1 && !ram_hold(m, l[i].at.start,"),
    "initrd_not_held": ("        if (!ram_hold(m, l[i].at.start,", "        if (i != 2 && !ram_hold(m, l[i].at.start,"),
    "devices_contradiction_is_no_reach": ("        if (r == DTB_REG_BAD) return r;\n", "        if (r == DTB_REG_BAD) break;\n"),
    "devices_contradiction_is_no_room": ("return r == DTB_REG_BAD ? RAM_DEVICES_CONTRADICTS : RAM_DEVICES_NO_ROOM;", "return RAM_DEVICES_NO_ROOM;"),
    "devices_first_window_alone": ("(r = dtb_dma_window(bus, i, &dev, &pa, &size)) != DTB_REG_NONE; i++)", "i == 0 && (r = dtb_dma_window(bus, i, &dev, &pa, &size)) != DTB_REG_NONE; i++)"),
    "devices_last_window_that_will_do": ("if (any == DTB_REG_NONE || first < best) best = first;", "best = first;"),
    "devices_before_the_window": ("const u64 from = pa > *at ? pa : *at;", "const u64 from = *at;"),
    "devices_back_to_the_windows_start": ("const u64 from = pa > *at ? pa : *at;", "const u64 from = pa;"),
    "devices_past_the_window": (" || size - (first - pa) < DEVICES_SIZE) continue;", ") continue;"),
    "devices_need_one_more": ("size - (first - pa) < DEVICES_SIZE) continue;", "size - (first - pa) <= DEVICES_SIZE) continue;"),
    "devices_asked_once": ("        if (at == asked) break;\n", "        break;\n"),
    "devices_of_one_bus": ("dtb_next_dma_bus(&bus); limited = true)", "!limited && dtb_next_dma_bus(&bus); limited = true)"),
    "devices_always": ("        if (!limited) return RAM_DEVICES_ANYWHERE;\n", ""),
    "devices_not_held": ("if (!ram_hold(m, at, DEVICES_SIZE, false)) return RAM_DEVICES_NO_ROOM;", ""),
    "devices_unmapped": ("if (!ram_hold(m, at, DEVICES_SIZE, false))", "if (!ram_hold(m, at, DEVICES_SIZE, true))"),
    "known_too_early": ("    f->known = false;", "    f->known = true;"),
    "never_known": ("        f->known = hold_loaded(m, loaded, n);\n", ""),
    "loaded_is_not_held_for_a_line": ("        f->known = hold_loaded(m, loaded, n);\n", "        f->known = true;\n"),
}
CONSOLE_FAULTS: dict[str, tuple[str, ...]] = {
    "named_nowhere_is_none": ("if (named == DTB_REG_BAD) return CONSOLE_NOWHERE;", "if (named == DTB_REG_BAD && !first_pl011(&node)) return CONSOLE_NOWHERE;"),
    "any_pl011_will_do": ("named == DTB_REG_NONE && !first_pl011(&node)", "!first_pl011(&node)"),
    "first_one_off_or_on": ("if (dtb_node_enabled(*node)) return true;", "return true;"),
    "off_is_taken": ("if (!dtb_node_enabled(node)) return CONSOLE_OFF;", ""),
    "any_kind_is_taken": ("if (!aux && !dtb_node_compat(node, PL011)) return CONSOLE_UNKNOWN;", ""),
    "short_registers": ("size < span || ", ""),
    "one_register_less": ("size < span || ", "size <= span || "),
    "odd_address": (" || (pa & 3u) != 0)", ")"),
    "no_reach": ("if (pa >= reach || span > reach - pa) return CONSOLE_NO_REGISTERS;", "(void)reach;"),
    "first_byte_in_reach": ("pa >= reach || span > reach - pa", "pa >= reach"),
    "reach_wraps": ("pa >= reach || span > reach - pa", "span > reach - pa"),
    "over_memory": ("if (ram_touches(m, pa, span)) return CONSOLE_OVER_MEMORY;", "(void)m;"),
    "first_byte_alone": ("ram_touches(m, pa, span)", "ram_touches(m, pa, 1)"),
    "held_is_free": ("ram_touches(m, pa, span)", "(ram_touches(m, pa, span) && !ram_meets_held(m, pa, span))"),
    "span_of_the_other": ("aux ? UART_AUX_SPAN : UART_PL011_SPAN", "aux ? UART_PL011_SPAN : UART_AUX_SPAN"),
    "one_span_for_both": ("aux ? UART_AUX_SPAN : UART_PL011_SPAN", "UART_AUX_SPAN"),
    "kind_not_told": (".kind = aux ? UART_AUX : UART_PL011, ", ""),
    "switch_not_told": (", .power = power }", " }"),
    "no_switch_needed": ("if (aux && !aux_power(node, pa, &power)) return CONSOLE_NO_REGISTERS;", "if (aux) (void)aux_power(node, pa, &power);"),
    "any_port_of_the_block": (" || which != AUX_CLOCK_UART) return false;", ") return false;"),
    "switch_that_is_off": ("if (!dtb_node_enabled(node) || !dtb_node_compat(node, AUX)) return false;", "if (!dtb_node_compat(node, AUX)) return false;"),
    "switch_of_any_kind": ("if (!dtb_node_enabled(node) || !dtb_node_compat(node, AUX)) return false;", "if (!dtb_node_enabled(node)) return false;"),
    "switch_past_its_registers": ("size < AUX_POWER + 4u || ", ""),
    "switch_at_the_first_word": ("*power = at + AUX_POWER;", "*power = at;"),
    "switch_at_an_odd_place": (" || (at & 3u) != 0) return false;", ") return false;"),
    "switch_in_any_page": ("return (*power ^ pa) < PAGE_SIZE;", "return true;"),
}


UNKNOWN = "no driver for the one that the device tree names"
UNUSABLE, OVER = "its registers cannot be used", "its registers lie over memory"


def consoles() -> dict[str, tuple[str, str]]:
    """What the console of each board is: a text to change in the tree of `virt`, and the answer."""
    named, uart = 'stdout-path = "/pl011@9000000";', "pl011@9000000 {"
    regs = "reg = <0x0 0x9000000 0x0 0x1000>;"
    memory = "reg = <0x0 0x40000000 0x0 0x80000000>;"
    reg = lambda at, size=0x1000: (regs, f"reg = <{at >> 32:#x} {at & 0xffffffff:#x} 0x0 {size:#x}>;")  # noqa: E731
    off = (uart, uart + ' status = "disabled";')
    # An AUX UART beside the PL011, with its switch in the block that `clocks` leads to.
    port = """uart@9050040 { compatible = "brcm,bcm2835-aux-uart"; reg = <0 0x9050040 0 0x40>; clocks = <0x99 0>; };
              block@9050000 { compatible = "brcm,bcm2835-aux"; reg = <0 0x9050000 0 0x8>; #clock-cells = <1>; phandle = <0x99>; };\n"""

    def aux(*swaps: tuple[str, str]) -> list[tuple[str, str]]:
        text = port
        for old, new in swaps:
            if text.count(old) != 1:
                sys.exit(f"FAIL: the AUX UART's nodes do not hold {old!r} once")
            text = text.replace(old, new)
        return [(named, 'stdout-path = "/uart@9050040";'), ("memory@40000000 {", text + "memory@40000000 {")]
    found, nothing = "console 9050040, switched at 9050004", f"console: {UNUSABLE}"
    return {
        "aux": (aux(), found),
        "aux-of-just-enough": (aux(("0x9050040 0 0x40>", "0x9050040 0 0x2c>")), found),
        "aux-of-too-little": (aux(("0x9050040 0 0x40>", "0x9050040 0 0x28>")), nothing),
        "aux-not-named": ([(named, ""), aux()[1]], "console 9000000"),
        "aux-off": (aux(("clocks =", 'status = "disabled"; clocks =')), "console: the one that the device tree names is not on"),
        "aux-without-a-switch": (aux((" clocks = <0x99 0>;", "")), nothing),
        "aux-switched-as-another-port": (aux(("<0x99 0>", "<0x99 1>")), nothing),
        "aux-with-its-block-off": (aux(("#clock-cells", 'status = "disabled"; #clock-cells')), nothing),
        "aux-in-another-kind-of-block": (aux(('"brcm,bcm2835-aux";', '"brcm,bcm2835-cprman";')), nothing),
        "aux-with-half-a-block": (aux(("0x9050000 0 0x8>", "0x9050000 0 0x4>")), nothing),
        "aux-with-a-crooked-block": (aux(("0x9050000 0 0x8>", "0x9050002 0 0x8>")), nothing),
        "aux-with-a-block-elsewhere": (aux(("reg = <0 0x9050000 0 0x8>", "reg = <0 0x9051000 0 0x8>")), nothing),
        "aux-with-a-block-before-it": (aux(("reg = <0 0x9050000 0 0x8>", "reg = <0 0x904fffc 0 0x8>")), found.replace("9050004", "9050000")),
        "aux-over-memory": (aux(("0x9050040 0 0x40>", "0x40000040 0 0x40>"), ("reg = <0 0x9050000", "reg = <0 0x40000000")), f"console: {OVER}"),
        "console-not-named": ([(named, "")], "console 9000000"),
        "console-not-named-and-off": ([(named, ""), off], "console: the device tree names none"),
        "console-second-of-two": ([(named, ""), (uart, 'uart@1000 { compatible = "arm,pl011"; status = "disabled"; reg = <0 0x1000 0 0x1000>; };\n' + uart)], "console 9000000"),
        "console-that-is-not-there": ([(named, 'stdout-path = "/none";')], "console: the device tree names one that is not there"),
        "console-off": ([off], "console: the one that the device tree names is not on"),
        "console-off-beside-another": ([off, ("memory@40000000 {", 'uart@1000 { compatible = "arm,pl011"; reg = <0 0x1000 0 0x1000>; };\nmemory@40000000 {')],
                                       "console: the one that the device tree names is not on"),
        "console-of-another-kind": ([(named, 'stdout-path = "/pl031@9010000";')], f"console: {UNKNOWN}"),
        "console-of-just-enough": ([reg(0x9000000, 0x48)], "console 9000000"),
        "console-of-too-little": ([reg(0x9000000, 0x44)], f"console: {UNUSABLE}"),
        "console-at-an-odd-place": ([reg(0x9000002)], f"console: {UNUSABLE}"),
        "console-at-the-pages-end": ([reg(0x3fffffb8, 0x48)], "console 3fffffb8"),
        "console-into-the-next-page": ([reg(0x3fffffbc, 0x48)], f"console: {OVER}"),
        "console-over-memory": ([reg(0x40000000)], f"console: {OVER}"),
        "console-beside-half-a-page": ([(memory, "reg = <0x0 0x40000000 0x0 0x80000000>, <0x0 0x9000800 0x0 0x800>;"), reg(0x9000000, 0x200)], f"console: {OVER}"),
        "console-over-the-kernel": ([reg(0x40080000)], f"console: {OVER}"),
        "console-over-what-is-kept": ([("memory@40000000 {", 'reserved-memory { #address-cells = <2>; #size-cells = <2>; ranges; keep@9000000 { reg = <0 0x9000000 0 0x1000>; }; };\nmemory@40000000 {')],
                                      f"console: {OVER}"),
        "console-at-the-last-page": ([reg((1 << 40) - 0x1000)], "console fffffff000"),
        "console-past-the-last-page": ([reg((1 << 40) - 0x40, 0x48)], f"console: {UNUSABLE}"),
        "console-behind-the-last-page": ([reg(1 << 40)], f"console: {UNUSABLE}"),
        "console-far-above": ([reg((1 << 40) + 0x1000)], f"console: {UNUSABLE}"),
    }


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)
    trees, todo = logs / "trees", cases()
    trees.mkdir()
    says = {name: "console 9000000" if "virt" in name else "console fe215040, switched at fe215004" for name in todo}
    says["virt-from-zero"] = f"console: {OVER}"          # that board has RAM where virt has its devices
    virt = (BOARDS / "qemu-virt.dts").read_text()
    for name, (swaps, answer) in consoles().items():
        text = virt
        for old, new in swaps:
            if text.count(old) != 1:
                sys.exit(f"FAIL: qemu-virt does not hold {old!r} once")
            text = text.replace(old, new)
        todo[name], says[name] = (fdt.encode(*fdt.parse(text)), AT_VIRT, None), answer
    # A tree that leaves what was loaded out of its RAM and has a console there.
    for name, place, moved in (("kernel", 0x20080000, {0: 0x20080000, 1: 0x20792000}), ("tree", 0x20000000, {2: 0x20000000})):
        text = virt.replace("reg = <0x0 0x9000000 0x0 0x1000>;", f"reg = <0x0 {place:#x} 0x0 0x1000>;")
        at = tuple(moved.get(i, x) for i, x in enumerate(AT_VIRT))
        todo[f"console-over-the-{name}-outside"] = fdt.encode(*fdt.parse(text)), at, f"the {'device tree' if name == 'tree' else name} {OUTSIDE}\n"
        says[f"console-over-the-{name}-outside"] = f"console: {OVER}"
    for name, (blob, at, want) in todo.items():
        if want is None or len(want.splitlines()) > 1:
            todo[name] = blob, at, (want or "", says[name] + "\n")
        else:                                   # a board that is refused: is its console asked for?
            early = (CLASH, FULL, "that releases a CPU", "is not in the device tree")
            todo[name] = blob, at, (want, "" if any(word in want for word in early) else says[name] + "\n")
    for name, (blob, _, _) in todo.items():
        (trees / f"{name}.dtb").write_bytes(blob)

    def check(exe: pathlib.Path, work: pathlib.Path, say) -> int:
        work.mkdir()
        bad = 0
        lines = [f"{trees / name}.dtb {work / name}.text " + " ".join(f"{x:x}" for x in at) for name, (_, at, _) in todo.items()]
        for (name, (_, _, want)), code in zip(todo.items(), hostc.answers(exe, [], lines, work / "stderr")):
            text = (work / f"{name}.text").read_text(errors="replace") if (work / f"{name}.text").exists() else ""
            why = f"the program ends with {code}" if code else ""
            head, tail = want
            if text != head + tail and (head or not text.endswith("\n" + tail)):
                pairs = [(g, w) for g, w in zip(text.splitlines()[-1 if not head else 0:] + ["(end)"], (head + tail).splitlines() + ["(end)"]) if g != w]
                why = f"it says {pairs[0][0]!r}, not {pairs[0][1]!r}" + (f" ({why})" if why else "")
            bad += bool(why)
            say(f"{'FAIL' if why else 'ok  '} {name}{': ' + why if why else ''}")
        return bad

    if check(hostc.build(PROGRAM, SRC, logs / "board-ram", *hostc.SANE, *map(str, OTHERS), env=FAKES), logs / "true", print):
        print("FAIL")
        return 1
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, check, others=OTHERS, env=FAKES):
        print("FAIL")
        return 1
    (logs / "console").mkdir()
    if mutants and hostc.unseen(PROGRAM, CONSOLE, CONSOLE_FAULTS, logs / "console", check, others=[SRC, *OTHERS[:-1]], env=FAKES):
        print("FAIL")
        return 1
    print(f"PASS: {len(todo)} boards" + (f", {len(FAULTS) + len(CONSOLE_FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
