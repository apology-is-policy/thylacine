#!/usr/bin/env python3
"""What the kernel learns from a board's device tree, against what the tree says.

lib/dtb.c checks a tree once and is then the one place that turns a `reg` into an
address: banks of memory, what firmware keeps, and every device's registers, through
the bus widths and the `ranges` of all parents. Three things are asked of it:

  - the boards in tools/host-tests/dtb give the values written down here by hand;
  - for these and for random trees it gives what a model gives. The model cuts a
    tuple where any window begins or ends and asks who holds each piece, on Python's
    whole numbers; it shares no formula with the kernel;
  - a tree with a lie in it is refused, for the reason that is meant.

Needs clang ($CC, or $LLVM_PREFIX's). The code runs under the address and undefined-
behaviour sanitizers. --mutants plants faults in a copy of lib/dtb.c; each must be
seen. It also needs dtc, which must say the same of every sound tree as tools/fdt.py.
"""
from __future__ import annotations

import collections
import concurrent.futures
import pathlib
import random
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import fdt  # noqa: E402
import hostc  # noqa: E402

SRC = hostc.ROOT / "lib/dtb.c"
PROGRAM = hostc.ROOT / "tools/host-tests/board-tree.c"
BOARDS = hostc.ROOT / "tools/host-tests/dtb"
TOP = (1 << 64) - 1
KINDS = ["arm,pl011", "brcm,bcm2835-aux-uart", "brcm,bcm2835-aux", "arm,gic-400", "arm,cortex-a15-gic", "arm,gic-v3", "arm,gic-v3-its",
         "arm,pl031", "pci-host-ecam-generic", "virtio,mmio", "brcm,bcm2711-rng200", "brcm,bcm2835-pm-wdt", "brcm,bcm2711-emmc2",
         "brcm,bcm2835-usb", "brcm,bcm2711-dsi1", "brcm,bcm2711-genet-v5", "brcm,2711-v3d", "k,a", "k,b", "k,c"]

# By hand, from the boards' manuals and their Linux: the lines that name an address.
UCONSOLE = """
bank 0+3b400000
bank 40000000+bc000000
hold 0+1000
keep linux,cma reusable 0
keep nvram@0 nomap 1 3ef750a0+1b4
keep nvram@1 nomap 1 3ef74e60+200
reach soc c0000000>0+40000000 7c000000>fc000000+3800000
reach emmc2-bus@fe000000 0>0+fc000000
kind arm,pl011 fe201000+200
each arm,pl011 fe201000+200
kind brcm,bcm2835-aux-uart fe215040+40
kind brcm,bcm2835-aux fe215000+8
clock aux@7e215000 0
mailbox mailbox@7e00b880
kind arm,gic-400 ff841000+1000 ff842000+2000 ff844000+2000 ff846000+2000
each arm,gic-400 ff841000+1000
kind brcm,bcm2711-rng200 fe104000+28
kind brcm,bcm2835-pm-wdt fe100000+114
kind brcm,bcm2711-emmc2 fe340000+100
kind brcm,bcm2835-usb fe980000+10000 fe00b200+200
kind brcm,bcm2711-dsi1 fe700000+8c
kind brcm,bcm2711-genet-v5 fd580000+10000
kind brcm,2711-v3d fec00000+4000 fec04000+4000
node serial@7e201400 off 1 fe201400+200
node serial@7e201600 off 1 fe201600+200
node local_intc@40000000 on 1 ff800000+100
node mailbox@7e00b880 on 1 fe00b880+40
node cpu@0 on 0
initrd 8000000-8400000
timer 27
stdout serial@7e215040
cpus 4
cpu 0 spin d8 0
cpu 1 spin e0 0
cpu 2 spin e8 0
cpu 3 spin f0 0
"""
VIRT = """
bank 40000000+80000000
kind arm,pl011 9000000+1000
kind arm,pl031 9010000+1000
kind pci-host-ecam-generic 4010000000+10000000
kind virtio,mmio a000000+200
each virtio,mmio a000000+200 a000200+200
node cpu@0 on 0
initrd 48000000-49000000
stdout pl011@9000000
cpus 2
cpu 0 psci 0
cpu 1 psci 0
"""
GICV3 = """
kind arm,gic-v3 8000000+10000 80a0000+f60000
kind arm,gic-v3-its 8080000+20000
"""
GICV2 = "kind arm,cortex-a15-gic 8000000+10000 8010000+10000"
GICV2_EL2 = GICV2 + " 8030000+10000 8040000+10000"


def boards() -> dict[str, tuple[bytes, str]]:
    """Each: a blob and lines that the reader has to give for it."""
    cm4, virt = ((BOARDS / f"{name}.dts").read_text() for name in ("uconsole-cm4", "qemu-virt"))

    def blob(text: str, *swaps: tuple[str, str]) -> bytes:
        for old, new in swaps:
            if text.count(old) != 1:
                sys.exit(f"FAIL: the fixture does not hold {old!r} once")
            text = text.replace(old, new)
        return fdt.encode(*fdt.parse(text))
    frames = "reg = <0x0 0x8000000 0x0 0x10000>, <0x0 0x80a0000 0x0 0xf60000>;"
    two = "<0x0 0x8000000 0x0 0x10000>, <0x0 0x8010000 0x0 0x10000>"
    v2 = ('"arm,gic-v3"', '"arm,cortex-a15-gic"')
    window = "ranges = <0x7e000000 0x0 0xfe000000 0x01800000>,"
    pl011 = ('reg = <0x7e201000 0x200>;', 'reg = <0x7e201f00 0x200>;')
    okay = 'reg = <0x0 0x3ef750a0 0x1b4>;\n\t\t\tno-map;\n\t\t\tstatus = "okay";'
    pair = "linux,initrd-start = <0x08000000>;\n\t\tlinux,initrd-end = <0x08400000>;"

    def files(text: str) -> bytes:
        return blob(cm4, (pair, text))
    named = 'stdout-path = "serial0:115200n8";'
    dev = "dev { interrupts = <0 7 4>; };"
    lines = """/dts-v1/; / { interrupt-parent = <1>;
     pic { phandle = <1>; compatible = "arm,gic-400"; #interrupt-cells = <3>; }; """ + dev + " };"
    clock = lines.replace(dev, 'timer { compatible = "arm,armv8-timer"; interrupts = <1 13 4>, <1 14 4>, <1 11 4>; };')
    ways = """/dts-v1/; / { #address-cells = <2>; #size-cells = <2>; interrupt-parent = <1>;
     pic { phandle = <1>; compatible = "arm,gic-400"; #address-cells = <2>; #interrupt-cells = <3>; };
     other { phandle = <2>; #interrupt-cells = <2>; };
     pcie { compatible = "pci-host-ecam-generic"; #address-cells = <3>; #size-cells = <2>; #interrupt-cells = <1>;
      interrupt-map-mask = <0x1800 0 0 7>; interrupt-map = <0 0 0 1 1 0 0 0 3 4>, <0x800 0 0 1 1 0 0 0 4 4>;
      ranges = <0x1000000 0 0 0 0x3eff0000 0 0x10000>, <0x2000000 0 0x10000000 0 0x10000000 0 0x2eff0000>, <0x3000000 0x80 0 0x80 0 0x80 0>; };
     dev { interrupts = <0 20 1>, <0 21 4>; }; };"""
    routed = "intx 0 1 35 level\nintx 5 1 36 level\ntrigger 35 level\ntrigger 36 level"
    windows = "window 32 10000000+2eff0000\nwindow 64 8000000000+8000000000"
    host = ways[ways.index("pcie {"):ways.index("dev {")]

    def below(ranges: str) -> bytes:
        """The host behind a bus with these windows."""
        return blob(ways, (host, f"bus {{ #address-cells = <2>; #size-cells = <2>; ranges = <{ranges}>; {host} }}; "))
    boxes = """/dts-v1/; / { box { phandle = <1>; #mbox-cells = <0>; }; dev { mboxes = <1>; }; };"""
    reach = "/dts-v1/; / { #address-cells = <2>; #size-cells = <2>; bus { #address-cells = <2>; #size-cells = <2>; ranges = <1 0 0 1 0 0 1>; }; };"
    ticks = """/dts-v1/; / { osc { phandle = <1>; #clock-cells = <1>; }; dev { clocks = <1 6>; }; };"""
    four = ("#interrupt-cells = <3>;", "#interrupt-cells = <4>;"), ('"arm,gic-400"', '"arm,gic-v3"')

    def console(path: str, *more) -> bytes:
        return blob(cm4, (named, f'stdout-path = "{path}";'), *more)

    def beside(*names: str) -> tuple[str, str]:
        return "\taliases {", "".join(f"\t{name} {{ }};\n" for name in names) + "\taliases {"
    secure = '\tsecram@e000000 { device_type = "memory"; status = "disabled"; secure-status = "okay"; reg = <0x0 0xe000000 0x0 0x1000000>; };\n'
    return {
        "uconsole-cm4": (blob(cm4), UCONSOLE),
        "console-by-its-path": (console("/soc/serial@7e201000"), "stdout serial@7e201000"),
        "console-by-its-path-and-speed": (console("/soc/serial@7e201000:115200"), "stdout serial@7e201000"),
        "console-of-a-short-path": (console("/memory"), "stdout memory@0"),
        "console-of-a-short-first-step": (console("/emmc2-bus/mmc@7e340000"), "stdout mmc@7e340000"),
        "console-one-of-many": (console("/soc/serial"), "stdout bad"),
        "console-whole-name-first": (console("/uart", beside("uart", "uart@1", "uart@2")), "stdout uart"),
        "console-whole-name-last": (console("/uart", beside("uart@1", "uart@2", "uart")), "stdout uart"),
        "console-two-whole-names": (console("/uart", beside("uart", "uart")), "stdout bad"),
        "console-longer-name": (console("/uart", beside("uart0")), "stdout bad"),
        "console-of-no-alias": (console("serial"), "stdout bad"),
        "console-alias-behind-a-path": (console("serial1/more"), "stdout bad"),
        "console-of-nothing": (console(""), "stdout bad"),
        "console-is-the-root": (console("/"), "stdout /"),
        "console-behind-two-slashes": (blob(cm4, (named, f"stdout-path = [{b'/soc//serial@7e201000'.hex()} 00];")), "stdout bad"),
        "console-not-named": (blob(cm4, (named, "")), ""),
        "console-twice": (blob(cm4, (named, named + ' stdout-path = "/memory";')), "stdout bad"),
        "console-in-two-nodes": (blob(cm4, (named, named + " }; chosen { " + named)), "stdout bad"),
        "console-of-two-strings": (blob(cm4, (named, 'stdout-path = "/memory", "serial0";')), "stdout bad"),
        "console-of-no-string": (blob(cm4, (named, f"stdout-path = [{b'/memory/'.hex()}];")), "stdout bad"),
        "alias-twice": (blob(cm4, ('serial0 = "/soc/serial@7e215040";', 'serial0 = "/memory"; serial0 = "/memory";')), "stdout bad"),
        "alias-of-an-alias": (blob(cm4, ('serial0 = "/soc/serial@7e215040";', 'serial0 = "serial1";')), "stdout bad"),
        "alias-with-a-speed": (blob(cm4, ('serial0 = "/soc/serial@7e215040";', 'serial0 = "/memory:9600";')), "stdout bad"),
        "alias-of-no-string": (blob(cm4, ('serial0 = "/soc/serial@7e215040";', f"serial0 = [{b'/memory/'.hex()}];")), "stdout bad"),
        "alias-of-no-path": (blob(cm4, ('serial0 = "/soc/serial@7e215040";', 'serial0 = "?memory";')), "stdout bad"),
        "line": (blob(lines), "line 39 level"),
        "line-of-an-edge": (blob(lines, ("<0 7 4>", "<0 7 1>")), "line 39 edge"),
        "line-that-is-private": (blob(lines, ("<0 7 4>", "<1 7 4>")), ""),
        "line-with-cpus-in-its-flags": (blob(lines, ("<0 7 4>", "<0 7 0x104>")), ""),
        "line-of-four-cells": (blob(lines, *four, ("<0 7 4>", "<0 7 4 0>")), "line 39 level"),
        "line-with-cpus-in-its-fourth-cell": (blob(lines, *four, ("<0 7 4>", "<0 7 4 1>")), ""),
        "line-of-an-unreadable-parent": (blob(lines, ("interrupt-parent = <1>;", "interrupt-parent = <1 0>;")), ""),
        "line-of-a-controller-of-no-cells": (blob(lines, ("#interrupt-cells = <3>;", "#interrupt-cells = <0>;")), "trigger unreadable"),
        "line-of-a-controller-of-too-many-cells": (blob(lines, ("#interrupt-cells = <3>;", "#interrupt-cells = <0x40000000>;")), "trigger unreadable"),
        "line-of-another-controller-of-too-many-cells": (blob(lines, (dev, "other { phandle = <2>; #interrupt-cells = <0x40000001>; }; " + dev.replace("{", "{ interrupt-parent = <2>;"))), "trigger unreadable"),
        "line-of-a-controller-of-five-cells": (blob(lines, ("#interrupt-cells = <3>;", "#interrupt-cells = <5>;"), ("<0 7 4>", "<0 7 4 0 0>")), "trigger unreadable"),
        "line-extended": (blob(lines, ("interrupts = <0 7 4>;", "interrupts-extended = <1 0 7 4>;")), "line 39 level\ntrigger 39 level"),
        "line-extended-behind-an-empty-place": (blob(lines, ("interrupts = <0 7 4>;", "interrupts-extended = <0>, <1 0 7 4>;")), "trigger 39 level"),
        "line-extended-and-cut": (blob(lines, ("interrupts = <0 7 4>;", "interrupts-extended = <1 0 7 4>, <1 0 8>;")), "line 39 level\ntrigger 39 level\ntrigger unreadable"),
        "line-of-an-empty-list": (blob(lines, ("interrupts = <0 7 4>;", "interrupts; other { interrupts-extended; };")), ""),
        "line-of-a-list-with-more-behind": (blob(lines, ("<0 7 4>", "<0 7 4 0>")), "trigger unreadable"),
        "line-of-one-that-is-off": (blob(lines, (dev, dev.replace("{", '{ status = "disabled";'))), "trigger 39 level"),
        "line-of-one-on-and-one-off": (blob(lines, (dev, dev + ' more { status = "disabled"; interrupts = <0 7 1>, <0 8 1>; };')), "trigger 39 level\ntrigger 40 edge"),
        "line-of-two-that-are-off": (blob(lines, (dev, 'a { status = "disabled"; interrupts = <0 7 1>; }; b { status = "disabled"; interrupts = <0 7 4>; };')), "trigger 39 disputed"),
        "timer": (blob(clock), "timer 27"),
        "timer-extended": (blob(clock, ("interrupts = <1 13 4>, <1 14 4>, <1 11 4>;", "interrupts-extended = <1 1 13 4>, <0>, <1 1 11 4>;")), "timer 27"),
        "timer-of-four-cells": (blob(clock, *four, ("<1 13 4>, <1 14 4>, <1 11 4>", "<1 13 4 0>, <1 14 4 0>, <1 11 4 0>")), "timer 27"),
        "timer-of-some-cpus": (blob(clock, *four, ("<1 13 4>, <1 14 4>, <1 11 4>", "<1 13 4 0>, <1 14 4 0>, <1 11 4 9>")), ""),
        "timer-with-names": (blob(clock, ("interrupts =", 'interrupt-names = "virt", "phys", "sec-phys"; interrupts =')), ""),
        "timer-of-two": (blob(clock, (", <1 11 4>", "")), ""),
        # Behind the list there are bytes that would pass for a third: a node's token and its name.
        "timer-of-two-and-a-node": (fdt.encode([t for token in fdt.decode(blob(clock, (", <1 11 4>", "; inner { }")))[0]
                                                for t in ([("node", "")] if token == ("node", "inner") else [token])]), ""),
        "timer-that-is-shared": (blob(clock, ("<1 11 4>", "<0 11 4>")), ""),
        "timer-past-the-last": (blob(clock, ("<1 11 4>", "<1 16 4>")), ""),
        "timer-that-is-off": (blob(clock, ("interrupts =", 'status = "disabled"; interrupts =')), ""),
        "line-of-unreadable-cells": (blob(lines, ("#interrupt-cells = <3>;", "#interrupt-cells = <3 0>;")), ""),
        "line-of-the-handle-of-nobody": (blob(lines, ("interrupt-parent = <1>;", "interrupt-parent = <0>;"), ("phandle = <1>;", "phandle = <0>;")), ""),
        "line-of-two-handles": (blob(lines, (dev, "other { phandle = <1>; }; " + dev)), ""),
        "line-beside-an-unreadable-handle": (blob(lines, (dev, "other { phandle = <1 0>; }; " + dev)), ""),
        "line-in-a-circle": (blob(lines, ("#interrupt-cells = <3>;", "interrupt-parent = <2>;"),
                                  (dev, "other { phandle = <2>; interrupt-parent = <1>; }; " + dev)), ""),
        "ways": (blob(ways), f"{routed}\n{windows}\ntrigger 52 edge\ntrigger 53 level"),
        "ways-of-four-cells": (blob(ways, ('"arm,gic-400"', '"arm,gic-v3"'), ("#interrupt-cells = <3>;", "#interrupt-cells = <4>;"),
                                    ("<0 0 0 1 1 0 0 0 3 4>, <0x800 0 0 1 1 0 0 0 4 4>", "<0 0 0 1 1 0 0 0 3 4 0>, <0x800 0 0 1 1 0 0 0 4 4 0>"),
                                    ("<0 20 1>, <0 21 4>", "<0 20 1 0>, <0 21 4 0>")), f"{routed}\ntrigger 52 edge\ntrigger 53 level"),
        "ways-to-one-without-addresses": (blob(ways, ("#address-cells = <2>; #interrupt-cells = <3>;", "#interrupt-cells = <3>;"),
                                               ("<0 0 0 1 1 0 0 0 3 4>, <0x800 0 0 1 1 0 0 0 4 4>", "<0 0 0 1 1 0 3 4>, <0x800 0 0 1 1 0 4 4>")), routed),
        "ways-to-another-first": (blob(ways, ("interrupt-map = <0 0 0 1 1 0 0 0 3 4>", "interrupt-map = <0x1000 0 0 1 2 0 9>, <0 0 0 1 1 0 0 0 3 4>")), routed),
        "ways-to-nobody-first": (blob(ways, ("interrupt-map = <0 0 0 1 1 0 0 0 3 4>", "interrupt-map = <0x1000 0 0 1 3 9 9>, <0 0 0 1 1 0 0 0 3 4>")), "trigger 52 edge"),
        "ways-cut-short": (blob(ways, ("<0x800 0 0 1 1 0 0 0 4 4>", "<0x800 0 0 1 1 0 0 0 4>")), "intx 0 1 35 level\ntrigger 35 level\ntrigger unreadable"),
        "ways-of-an-edge": (blob(ways, ("0 0 0 3 4>", "0 0 0 3 1>")), "intx 0 1 35 edge\ntrigger 35 edge"),
        "ways-with-a-long-mask": (blob(ways, ("<0x1800 0 0 7>", "<0x1800 0 0 7 0>")), f"{windows}\ntrigger unreadable"),
        "ways-without-a-mask": (blob(ways, ("interrupt-map-mask = <0x1800 0 0 7>;", "")), "intx 0 1 35 level\nintx 1 1 36 level\ntrigger 35 level\ntrigger 36 level"),
        "ways-disputed": (blob(ways, ("<0 20 1>", "<0 3 1>")), "trigger 35 disputed\nintx 0 1 35 level"),
        "ways-of-no-sense": (blob(ways, ("<0 20 1>", "<0 20 2>")), "trigger 52 disputed"),
        "ways-said-twice": (blob(ways, ("<0 20 1>", "<0 21 4>")), "trigger 53 level"),
        "ways-of-one-that-is-off": (blob(ways, ("dev {", 'dev { status = "disabled";')), f"{windows}\ntrigger 52 edge\ntrigger 53 level"),
        "ways-extended": (blob(ways, ("interrupts = <0 20 1>, <0 21 4>;", "interrupts-extended = <2 5 5>, <1 0 20 1>, <1 0 21 4>, <9 9>, <1 0 22 4>; interrupts = <0 30 4>;")),
                          "trigger 52 edge\ntrigger 53 level\ntrigger unreadable"),
        "windows-behind-a-bus": (below("0 0 0 0 0x100 0"), windows),
        "windows-moved-by-a-bus": (below("0 0 0x10 0 0x100 0"), routed),
        "windows-that-a-bus-does-not-show": (below("0 0 0 0 0 0x20000000"), routed),
        "windows-of-a-root-with-one-cell": (blob(ways, ("/ { #address-cells = <2>;", "/ { #address-cells = <1>;"),
            ("<0x1000000 0 0 0 0x3eff0000 0 0x10000>, <0x2000000 0 0x10000000 0 0x10000000 0 0x2eff0000>, <0x3000000 0x80 0 0x80 0 0x80 0>",
             "<0x1000000 0 0 0x3eff0000 0 0x10000>, <0x2000000 0 0x10000000 0x10000000 0 0x2eff0000>")), "window 32 10000000+2eff0000"),
        "windows-of-a-host-with-two-cells": (blob(ways, ("#address-cells = <3>;", "#address-cells = <2>;")), "trigger 52 edge"),
        "clock": (blob(ticks), "clock osc 6"),
        "clock-of-two": (blob(ticks, ("<1 6>", "<1 6>, <1 7>")), ""),
        "clock-without-a-number": (blob(ticks, ("<1 6>", "<1>")), ""),
        "clock-of-a-longer-number": (blob(ticks, ("<1 6>", "<1 6 0>")), ""),
        "clock-counted-with-two-cells": (blob(ticks, ("#clock-cells = <1>;", "#clock-cells = <2>;")), ""),
        "clock-counted-with-none": (blob(ticks, ("#clock-cells = <1>;", "#clock-cells = <0>;")), ""),
        "clock-of-no-clock": (blob(ticks, ("#clock-cells = <1>;", "")), ""),
        "clock-of-nobody": (blob(ticks, ("<1 6>", "<2 6>")), ""),
        "clock-twice": (blob(ticks, ("clocks = <1 6>;", "clocks = <1 6>; clocks = <1 6>;")), ""),
        "mailbox": (blob(boxes), "mailbox box"),
        "mailbox-of-two": (blob(boxes, ("mboxes = <1>;", "mboxes = <1>, <1>;")), ""),
        "mailbox-with-a-number": (blob(boxes, ("mboxes = <1>;", "mboxes = <1 0>;"), ("#mbox-cells = <0>;", "#mbox-cells = <1>;")), ""),
        "mailbox-counted-with-one-cell": (blob(boxes, ("#mbox-cells = <0>;", "#mbox-cells = <1>;")), ""),
        "mailbox-of-no-mailbox": (blob(boxes, ("#mbox-cells = <0>;", "")), ""),
        "mailbox-of-nobody": (blob(boxes, ("mboxes = <1>;", "mboxes = <2>;")), ""),
        "mailbox-twice": (blob(boxes, ("mboxes = <1>;", "mboxes = <1>; mboxes = <1>;")), ""),
        "reach-that-wraps-at-the-device": (blob(reach, ("ranges = <1 0 0 1 0 0 1>;", "dma-ranges = <0xffffffff 0xfffff000 0 0 0 0x2000>;")), "reach bus bad"),
        "reach-to-the-devices-last-byte-but-one": (blob(reach, ("ranges = <1 0 0 1 0 0 1>;", "dma-ranges = <0xffffffff 0xfffff000 0 0 0 0xfff>;")), "reach bus fffffffffffff000>0+fff"),
        "reach-cut-twice": (blob(reach, ("ranges = <1 0 0 1 0 0 1>;", "dma-ranges = <0 0x1000 0 0x20000 0 0x8000>;"),
                                 ("bus {", "far { #address-cells = <2>; #size-cells = <2>; dma-ranges = <0 0x20000 0 0x80000 0 0x20000>; }; bus {")),
                            "reach bus 1000>20000+8000\nreach far 20000>80000+20000"),
        "reach-cut-by-two-buses": (blob(reach, ("bus { #address-cells = <2>; #size-cells = <2>; ranges = <1 0 0 1 0 0 1>; };",
            """outer { #address-cells = <2>; #size-cells = <2>; dma-ranges = <0 0x2000 0 0x40000 0 0x8000>;
             middle { #address-cells = <2>; #size-cells = <2>; dma-ranges = <0 0x700000 0 0x1000 0 0x8000>;
              inner { #address-cells = <2>; #size-cells = <2>; dma-ranges = <0 0x9000000 0 0x6ff000 0 0x5000>; }; }; };""")),
            "reach outer 2000>40000+8000\nreach middle 701000>40000+7000\nreach inner 9002000>40000+3000"),
        # gpu_mem=128 instead of 76: the low bank ends where firmware says.
        "uconsole-cm4-gpu128": (blob(cm4, ("0x3b400000>,", "0x38000000>,")), "bank 0+38000000\nbank 40000000+bc000000"),
        "uconsole-cm4-empty-bank": (blob(cm4, ("reg = <0x0 0x00000000 0x3b400000>,", "reg = <0 0 0>, <0x0 0x00000000 0x3b400000>,")),
                                    "bank 0+3b400000\nbank 40000000+bc000000"),
        "uconsole-cm4-memory-cell-too-many": (blob(cm4, ("0xbc000000>;", "0xbc000000 0>;")), "bank bad"),
        "uconsole-cm4-soc-off": (blob(cm4, ("soc {\n", 'soc {\n status = "disabled";\n')), "bank 0+3b400000\nnode serial@7e201000 off 1 fe201000+200"),
        # Firmware keeps it whatever is said of it, unless that is "disabled".
        "kept-twice-okay": (blob(cm4, (okay, okay + ' status = "okay";')), "keep nvram@0 nomap 1 3ef750a0+1b4\nnode nvram@0 other 1 3ef750a0+1b4"),
        "kept-reserved": (blob(cm4, (okay, okay.replace("okay", "reserved"))), "keep nvram@0 nomap 1 3ef750a0+1b4\nnode nvram@0 other 1 3ef750a0+1b4"),
        "kept-twice-disabled": (blob(cm4, (okay, okay.replace("okay", "disabled") + ' status = "disabled";')), "keep nvram@0 nomap 1 3ef750a0+1b4\nnode nvram@0 other 1 3ef750a0+1b4"),
        "kept-disabled-and-more": (blob(cm4, (okay, okay.replace('"okay"', '"disabled", "not"'))), "keep nvram@0 nomap 1 3ef750a0+1b4\nnode nvram@0 other 1 3ef750a0+1b4"),
        "not-kept": (blob(cm4, (okay, okay.replace("okay", "disabled"))), "keep nvram@1 nomap 1 3ef74e60+200\nnode nvram@0 off 1 3ef750a0+1b4"),
        "files-at-64-bits": (files("linux,initrd-start = <0 0x08000000>; linux,initrd-end = <0x1 0x0>;"), "initrd 8000000-100000000"),
        "files-of-nothing": (files("linux,initrd-start = <0>; linux,initrd-end = <0>;"), ""),
        "files-without-an-end": (files("linux,initrd-start = <0x08000000>;"), "initrd bad"),
        "files-without-a-start": (files("linux,initrd-end = <0x08400000>;"), "initrd bad"),
        "files-of-three-cells": (files("linux,initrd-start = <0 0x08000000 0>; linux,initrd-end = <0x08400000>;"), "initrd bad"),
        "files-end-of-three-cells": (files("linux,initrd-start = <0x08000000>; linux,initrd-end = <0 0x08400000 0>;"), "initrd bad"),
        "files-start-twice": (files("linux,initrd-start = <0x08000000>; " + pair), "initrd bad"),
        "files-end-twice": (files(pair + " linux,initrd-end = <0x08400000>;"), "initrd bad"),
        "files-end-first": (files("linux,initrd-start = <0x08400000>; linux,initrd-end = <0x08000000>;"), "initrd bad"),
        "files-in-two-nodes": (files("linux,initrd-start = <0x08000000>; }; chosen { linux,initrd-end = <0x08400000>;"), "initrd bad"),
        "files-twice": (files(pair + " }; chosen { " + pair), "initrd bad"),
        # The secure world's RAM, as QEMU shows it with secure=on.
        "qemu-virt-secure": (blob(virt, ("\tpl031@9010000 {", secure + "\tpl031@9010000 {")), VIRT.replace("bank ", "away e000000+1000000\nbank ")),
        "qemu-virt": (blob(virt), VIRT + GICV3),
        "qemu-virt-gicv2": (blob(virt, v2, (frames, f"reg = {two};")), VIRT + GICV2),
        "qemu-virt-gicv2-el2": (blob(virt, v2, (frames, f"reg = {two}, <0x0 0x8030000 0x0 0x10000>, <0x0 0x8040000 0x0 0x10000>;")), VIRT + GICV2_EL2),
        # One tuple, and a window that starts inside it. The first decides: it has the whole or not.
        "half-hit-behind": (blob(cm4, pl011, (window, window + " <0x7e202000 0x0 0xfd000000 0x1000>,")), "node serial@7e201000 on 1 fe201f00+200"),
        "half-hit-before": (blob(cm4, pl011, (window, "ranges = <0x7e202000 0x0 0xfd000000 0x1000>, <0x7e000000 0x0 0xfe000000 0x01800000>,")), "node serial@7e201000 on 1 bad"),
        # A bus behind a PCI host has the three cells of PCI's addresses to translate into.
        "behind-pci": (blob(virt, ("\tpl031@9010000 {", """\tpcie@20000000 {
		#address-cells = <3>;
		#size-cells = <2>;
		ranges = <0x0 0x0 0x20000000 0x0 0x20000000 0x0 0x10000000>;
		isa@0 {
			#address-cells = <2>;
			#size-cells = <2>;
			ranges = <0x0 0x0 0x0 0x0 0x20000000 0x0 0x10000>;
			rtc@70 { reg = <0x0 0x70 0x0 0x2>; };
		};
	};
	pl031@9010000 {""")), "node isa@0 on 0\nnode rtc@70 on 1 bad"),
        "no-ranges": (blob(cm4, ("scb {", "gone {"), ("ranges = <0x0 0x7c000000 0x0 0xfc000000 0x0 0x03800000>,\n\t\t\t <0x0 0x40000000 0x0 0xff800000 0x0 0x00800000>,\n\t\t\t <0x6 0x00000000 0x6 0x00000000 0x0 0x40000000>,\n\t\t\t <0x0 0x00000000 0x0 0x00000000 0x0 0xfc000000>;", "")), "node ethernet@7d580000 on 1 bad"),
    }


# ---------------------------------------------------------------------------
# The model.
# ---------------------------------------------------------------------------

class Bad(Exception):
    """The tree contradicts itself here."""


class Node:
    def __init__(self, name: str, parent: "Node | None"):
        self.name, self.parent = name, parent
        self.props: list[tuple[str, bytes]] = []
        self.kids: list[Node] = []

    def prop(self, name: str) -> bytes | None:
        found = [value for key, value in self.props if key == name]
        if len(found) > 1:
            raise Bad
        return found[0] if found else None

    def has(self, name: str) -> bool:
        return any(key == name for key, _ in self.props)

    def width(self, name: str, default: int) -> int:
        value = self.prop(name)
        if value is None:
            return default
        if len(value) != 4:
            raise Bad
        return int.from_bytes(value, "big")

    def widths(self) -> tuple[int, int]:
        return self.width("#address-cells", 2), self.width("#size-cells", 1)

    def state(self) -> str:
        words, node = [], self
        while node:
            words.append([value for key, value in node.props if key == "status"])
            node = node.parent
        if [b"disabled\0"] in words:
            return "off"
        return "on" if all(w in ([], [b"ok\0"], [b"okay\0"]) for w in words) else "other"

    def on(self) -> bool:
        return self.state() == "on"

    def kinds(self) -> list[str]:
        try:
            return [s.decode() for s in (self.prop("compatible") or b"").split(b"\0")[:-1]]
        except Bad:
            return []


def numbers(data: bytes, *widths: int) -> list[tuple[int, ...]]:
    """`data` as rows of numbers, each so many cells wide."""
    row, out = 4 * sum(widths), []
    if len(data) % row:
        raise Bad
    for at in range(0, len(data), row):
        values = []
        for width in widths:
            values.append(int.from_bytes(data[at:at + 4 * width], "big"))
            at += 4 * width
        out.append(tuple(values))
    return out


def tree_of(tokens: list[tuple]) -> Node:
    node = root = None
    for kind, *rest in tokens:
        if kind == "node":
            new = Node(rest[0], node)
            if node:
                node.kids.append(new)
            node, root = new, root or new
        elif kind == "prop":
            node.props.append((rest[0], rest[1]))
        elif kind == "end":
            node = node.parent
    return root


def up(bus: Node, start: int, size: int) -> int:
    """Where the CPU sees the bytes [start, start + size) of `bus`."""
    if bus.parent is None:
        return start
    here, there = bus.widths(), bus.parent.widths()
    ranges = bus.prop("ranges")
    if ranges is None or not set(there) <= {1, 2}:
        raise Bad
    if not ranges:
        if here != there:
            raise Bad
        return up(bus.parent, start, size)
    windows = [w for w in numbers(ranges, here[0], there[0], here[1]) if w[2]]
    if any(max(child, parent) + span > TOP for child, parent, span in windows):
        raise Bad
    edges = {start} | {e for c, _, span in windows for e in (c, c + span) if start < e < start + size}
    # Each piece is the first window's that has it. More than one owner: no one address.
    owners = {next((i for i, w in enumerate(windows) if w[0] <= e < w[0] + w[2]), None) for e in edges}
    if len(owners) != 1 or None in owners:
        raise Bad
    child, parent, _ = windows[owners.pop()]
    return up(bus.parent, parent + (start - child), size)


CUT: collections.Counter = collections.Counter()     # what the random trees made of it


def let_through(bus: Node, start: int, size: int, cut: int = 0) -> tuple[int, int, int]:
    """Where the CPU sees what a device on `bus` means by [start, start + size), as far as the buses above let it through, and how much of its beginning they do not."""
    if start + size > TOP:
        raise Bad
    if bus.parent is None:
        return start, size, cut
    (own, span), (there, rest) = bus.widths(), bus.parent.widths()
    ranges = bus.prop("dma-ranges")
    if there not in (1, 2, 3) or rest not in (1, 2):
        raise Bad
    if ranges:
        windows = [(c % (TOP + 1), p % (TOP + 1), n) for c, p, n in numbers(ranges, own, there, span) if n]
        if any(max(c, p) + n > TOP for c, p, n in windows):
            raise Bad
        mine = [(max(c, start), min(c + n, start + size), p - c) for c, p, n in windows]
        first = next(((a, b, by) for a, b, by in mine if a < b), None)
        if first is None:
            return 0, 0, 0
        CUT["whole" if first[:2] == (start, start + size) else "cut", "PCI" if there == 3 or own == 3 else "a bus"] += 1
        start, size, cut = first[0] + first[2], first[1] - first[0], cut + first[0] - start
    return let_through(bus.parent, start, size, cut)


def reaches(bus: Node) -> list[str]:
    """What the devices of a bus with `dma-ranges` reach of the CPU's addresses, up to the first that cannot be said."""
    out = []
    try:
        (own, span), above = bus.widths(), bus.parent or bus
        there, rest = above.widths()
        if not {own, there} <= {1, 2, 3} or not {span, rest} <= {1, 2}:
            raise Bad
        for dev, start, size in numbers(bus.prop("dma-ranges"), own, there, span):
            dev %= TOP + 1
            if dev + size > TOP:
                raise Bad
            start, size, cut = let_through(above, start % (TOP + 1), size) if size else (0, 0, 0)
            out.append(f"{dev + cut:x}>{start:x}+{size:x}" if size else "none")
    except Bad:
        out.append("bad")
    return out


def registers(node: Node) -> list | None:
    """Each tuple: (address, size), "none" or "bad". None when `reg` itself is malformed."""
    if node.parent is None or not node.has("reg"):
        return []
    try:
        reg, widths = node.prop("reg"), node.parent.widths()
        if not set(widths) <= {1, 2}:
            return []
        rows, out = numbers(reg, *widths), []
    except Bad:
        return None
    for start, size in rows:
        try:
            if start + size > TOP:
                raise Bad
            out.append((up(node.parent, start, size), size) if size else "none")
        except Bad:
            out.append("bad")
    return out


def stdout(root: Node) -> Node | None:
    """The node that /chosen names for the console."""
    def one(top: str, key: str) -> str | None:
        values = [v for n in root.kids if n.name == top for k, v in n.props if k == key]
        if values and (len(values) > 1 or values[0][-1:] != b"\0" or b"\0" in values[0][:-1]):
            raise Bad
        return values[0][:-1].decode() if values else None
    path = one("chosen", "stdout-path")
    if path is None:
        return None
    path = path.split(":")[0]
    if path[:1] != "/":
        path = one("aliases", path) or ""
    if path[:1] != "/":
        raise Bad
    steps, node = path.split("/")[1:], root
    for step in steps if steps[-1] else steps[:-1]:
        those = [k for k in node.kids if k.name == step] or [k for k in node.kids if k.name.startswith(step + "@")]
        if len(those) != 1 or not step:
            raise Bad
        node = those[0]
    return node


def controller(every: list[Node]) -> Node | None:
    """The GIC that the kernel takes."""
    return next((n for kind in ("arm,gic-v3", "arm,gic-400", "arm,cortex-a15-gic") for n in every if kind in n.kinds() and n.on()), None)


def word(node: Node, key: str) -> int | None:
    value = node.prop(key)
    if value is not None and len(value) != 4:
        raise Bad
    return value and int.from_bytes(value, "big")


def split(node: Node, key: str) -> list[int]:
    """The cells of a property that has to be there."""
    value = node.prop(key)
    if value is None:
        raise Bad
    return [int.from_bytes(value[at:at + 4], "big") for at in range(0, len(value) // 4 * 4, 4)] + ["cut"] * (len(value) % 4 > 0)


def entries(cells_: list, every: list[Node], child: int, addressed: bool) -> tuple[list, bool]:
    """Each entry of a list whose entries name their controller: what stands before the handle, the controller, its own cells.
    And whether these are all: the list ends at the first that cannot be read. An empty place in a node's own list is one 0."""
    rows = []
    while cells_:
        if not addressed and cells_[0] == 0:
            rows.append(([], None, []))
            cells_ = cells_[1:]
            continue
        try:
            those = [n for n in every if word(n, "phandle") == cells_[child]]
            own = word(those[0], "#interrupt-cells") if len(those) == 1 and cells_[child] not in (0, 0xffffffff) else None
            up_ = (word(those[0], "#address-cells") or 0) if own is not None and addressed else 0
            row = cells_[:child + 1 + up_ + (own or 0)]
            if own is None or len(row) != child + 1 + up_ + own or "cut" in row:
                return rows, False
        except (Bad, IndexError):
            return rows, False
        rows.append((row[:child], those[0], row[child + 1 + up_:]))
        cells_ = cells_[len(row):]
    return rows, True


def interrupts(node: Node, every: list[Node]) -> tuple[list[tuple[Node | None, list[int]]], bool]:
    """A node's own ones: the controller and the cells of each. And whether these are all."""
    try:
        if node.has("interrupts-extended"):
            rows, whole = entries(split(node, "interrupts-extended"), every, 0, False)
            return [(to, own) for _, to, own in rows], whole
        if not node.has("interrupts") or not (row := split(node, "interrupts")):
            return [], True
        up, width = node, None
        for _ in range(32):
            handle = word(up, "interrupt-parent")
            if handle is None:
                up = up.parent
            else:
                those = [n for n in every if word(n, "phandle") == handle]
                up = those[0] if len(those) == 1 and handle not in (0, 0xffffffff) else None
            if up is None:
                return [], False
            width = word(up, "#interrupt-cells")
            if width is not None:
                break
        if not width or len(row) % width or "cut" in row:
            return [], False
        return [(up, row[at:at + width]) for at in range(0, len(row), width)], True
    except Bad:
        return [], False


def counted(gic: Node, width: int | None) -> bool:
    return width == 3 or width == 4 and "arm,gic-v3" in gic.kinds()


def interrupt(node: Node, every: list[Node], gic: Node | None, place: int) -> list[int]:
    """The cells of one of them, when it goes to that GIC."""
    rows, _ = interrupts(node, every)
    if not gic or len(rows) <= place or rows[place][0] is not gic or not counted(gic, len(rows[place][1])) or any(rows[place][1][3:]):
        raise Bad
    return rows[place][1]


def timer(order: list[Node], every: list[Node], gic: Node | None) -> str:
    """The private interrupt that the CPUs' virtual timer has: the third of the first one that is on."""
    those = [n for n in order if n.on() and "arm,armv8-timer" in n.kinds()]
    if not those or those[0].has("interrupt-names"):
        raise Bad
    row = interrupt(those[0], every, gic, 2)
    if row[0] != 1 or row[1] >= 16:
        raise Bad
    return f"timer {16 + row[1]}"


def line(node: Node, every: list[Node], gic: Node | None) -> str:
    """The shared line that a node's first interrupt is."""
    kind, number, flags = interrupt(node, every, gic, 0)[:3]
    if kind != 0 or number >= 988 or flags not in (1, 4):
        raise Bad
    return f"line {32 + number} {'level' if flags == 4 else 'edge'}"


def bridged(node: Node, every: list[Node]) -> tuple[list[int], list, bool] | None:
    """A bridge's mask, the rows of its map, and whether these are all."""
    if not node.has("interrupt-map"):
        return None
    ac, ic = word(node, "#address-cells"), word(node, "#interrupt-cells")
    if ac is None or not ic or ac + ic > 6:
        raise Bad
    mask = split(node, "interrupt-map-mask") if node.has("interrupt-map-mask") else [0xffffffff] * (ac + ic)
    if len(mask) != ac + ic or "cut" in mask:
        raise Bad
    return mask, *entries(split(node, "interrupt-map"), every, ac + ic, True)


def shared(own: list[int], to: Node) -> tuple[int, int] | None:
    """The INTID and the flags of one interrupt of that controller, when it is a GIC's shared one."""
    gics = {"arm,gic-v3", "arm,gic-400", "arm,cortex-a15-gic"} & set(to.kinds())
    good = gics and to.on() and (len(own) == 3 or len(own) == 4 and "arm,gic-v3" in gics and own[3] == 0)
    return (32 + own[1], own[2]) if good and own[0] == 0 and own[1] < 988 else None


def ways(order: list[Node], every: list[Node], gic: Node | None) -> list[str]:
    """What the whole tree says of its shared lines, and of the PCI host."""
    said, lines, unread = {True: collections.defaultdict(set), False: collections.defaultdict(set)}, [], False
    try:
        good = bool(gic) and counted(gic, word(gic, "#interrupt-cells"))
    except Bad:
        good = False
    for node in order if good else ():
        found, whole = interrupts(node, every)
        try:
            _, rows, all_ = bridged(node, every) or ((), [], True)
            found, whole = found + [(to, own) for _, to, own in rows], whole and all_
        except Bad:
            whole = False
        unread |= not whole
        for to, own in found:
            # A fourth cell that is not 0 is no reason to pass a shared line of a device's own over: it says nothing of one.
            if to is gic and (it := shared(own if node.has("interrupt-map") else own[:3] + [0] * (len(own) - 3), to)):
                said[node.on()][it[0]].add({1: "edge", 4: "level"}.get(it[1], "disputed"))
    named = {**said[False], **said[True]}       # what is off is asked when nothing that is on names the line
    lines += [f"trigger {intid} {next(iter(how)) if len(how) == 1 else 'disputed'}" for intid, how in sorted(named.items())]
    lines += ["trigger unreadable"] if gic and (unread or not good) else []
    host = next((n for n in order if n.on() and "pci-host-ecam-generic" in n.kinds()), None)
    if not host:
        return lines
    try:
        mask, rows, _ = bridged(host, every) or ((), [], True)
        rows = [(child, shared(own, to)) for child, to, own in rows if {"arm,gic-v3", "arm,gic-400", "arm,cortex-a15-gic"} & set(to.kinds()) and to.on()]
        level = {}
        for _, it in rows:
            if it:
                level.setdefault(it[0], "level" if it[1] & 15 in (4, 8) else "edge")
        for dev in range(8) if len(mask) == 4 else ():
            for pin in range(6):
                hit = next((it for child, it in rows if all((c ^ w) & m == 0 for c, w, m in zip(child, (dev << 11, 0, 0, pin), mask))), None)
                lines += [f"intx {dev} {pin} {hit[0]} {level[hit[0]]}"] if hit else []
    except Bad:
        pass
    for space, bits in ((2, 32), (3, 64)):
        try:
            ac, sc = host.parent.widths()
            if (word(host, "#address-cells"), word(host, "#size-cells")) != (3, 2) or ac not in (1, 2) or sc not in (1, 2):
                raise Bad
            row = split(host, "ranges")
            if "cut" in row or len(row) % (5 + ac):
                raise Bad
            number = lambda c: int.from_bytes(b"".join(x.to_bytes(4, "big") for x in c), "big")  # noqa: E731
            first = next((row[at:at + 5 + ac] for at in range(0, len(row), 5 + ac) if row[at] >> 24 & 3 == space), None)
            if first and number(first[-2:]) and up(host.parent, number(first[3:3 + ac]), number(first[-2:])) == number(first[1:3]):
                lines.append(f"window {bits} {number(first[1:3]):x}+{number(first[-2:]):x}")
        except Bad:
            pass
    return lines


def provided(node: Node, every: list[Node], what: str, width: int) -> str:
    """Who gives a node its one clock, and which of that one's it is; or its one mailbox, which has no number."""
    row = node.prop({"clock": "clocks", "mailbox": "mboxes"}[what])
    handles = [(n, n.prop("phandle")) for n in every]
    if row is None or len(row) != 4 + 4 * width or any(h is not None and len(h) != 4 for _, h in handles):
        raise Bad
    those = [n for n, h in handles if h == row[:4]]
    if len(those) != 1 or row[:4] in (bytes(4), b"\xff" * 4) or those[0].prop({"clock": "#clock-cells", "mailbox": "#mbox-cells"}[what]) != cells(width, 1):
        raise Bad
    return f"{what} {those[0].name or '/'}" + (f" {int.from_bytes(row[4:], 'big')}" if width else "")


def processors(root: Node) -> list[str]:
    """The CPUs that are on, by their numbers, one without a number last; eight of them at most."""
    those = []
    for top in root.kids:
        for node in top.kids if top.name == "cpus" else ():
            if not node.on() or [value for key, value in node.props if key == "device_type"] != [b"cpu\0"]:
                continue
            number, size, how = None, 0, "other"
            try:
                width, size_width = top.widths()
                value = node.prop("reg")
                if width in (1, 2) and size_width == 0 and value is not None and len(value) == 4 * width and not int.from_bytes(value, "big") & ~0xff00ffffff:
                    number = int.from_bytes(value, "big")
            except Bad:
                pass
            try:
                value = node.prop("capacity-dmips-mhz") or b""
                size = int.from_bytes(value, "big") if len(value) == 4 else 0
            except Bad:
                pass
            try:
                method = node.prop("enable-method")
                if method in (None, b"psci\0"):
                    how = "psci" if method else "unnamed"
                elif method == b"spin-table\0" and len(at := node.prop("cpu-release-addr") or b"") == 8 and at[7] % 8 == 0:
                    how = f"spin {int.from_bytes(at, 'big'):x}"
            except Bad:
                pass
            those.append((TOP if number is None else number, f"cpu {'none' if number is None else f'{number:x}'} {how} {size}"))
    those.sort(key=lambda x: x[0])
    return [f"cpus {len(those)}", *(text for _, text in those[:8])]


def model(tokens: list[tuple], reserve: list[tuple[int, int]]) -> tuple[str, list[tuple[int, str]]]:
    """What tools/host-tests/board-tree.c must print, and for each tuple its depth and answer."""
    root, lines, seen = tree_of(tokens), ["health 0"], []

    def text(r) -> str:
        return r if isinstance(r, str) else f"{r[0]:x}+{r[1]:x}"

    def regs(node: Node) -> str:
        r = registers(node)
        return " -1" if r is None else " ".join(["", str(len(r)), *map(text, r)])
    banks: list = []
    for node in root.kids:
        if node.props.count(("device_type", b"memory\0")) != 1 and sum(k == "device_type" for k, _ in node.props) < 2:
            continue
        if sum(k == "device_type" for k, _ in node.props) > 1:
            banks.append("bad")
        else:
            r = registers(node)
            banks += ["bad"] if r is None else [b if b == "bad" else (*b, node.on()) for b in r if b != "none"]
    if "bad" in banks:
        banks = banks[:banks.index("bad") + 1]
    lines += ["bank bad" if b == "bad" else f"{'bank' if b[2] else 'away'} {text(b)}" for b in banks]
    for start, size in reserve:
        if size:
            lines.append(f"hold {start:x}+{size:x}" if start + size <= TOP else "hold bad")
            if start + size > TOP:
                break
    for top in root.kids:
        for node in top.kids if top.name == "reserved-memory" else ():
            if node.state() != "off":
                lines.append(f"keep {node.name}" + " nomap" * node.has("no-map") + " reusable" * node.has("reusable") + regs(node))
    todo, every = [root], []
    while todo:
        every.append(todo.pop())
        todo += reversed(every[-1].kids)
    todo, order, gic = [root], [], controller(every)
    while todo:
        node = todo.pop()
        order.append(node)
        todo += reversed(node.kids)
        lines.append(f"node {node.name or '/'} {node.state()}{regs(node)}")
        try:
            lines.append(line(node, every, gic))
        except Bad:
            pass
        for what, width in (("clock", 1), ("mailbox", 0)):
            try:
                lines.append(provided(node, every, what, width))
            except Bad:
                pass
        depth, bus = 0, node.parent
        while bus and bus.parent:
            depth, bus = depth + 1, bus.parent
        seen += [(depth, r if isinstance(r, str) else "ok") for r in registers(node) or ()]
    lines += [" ".join(["reach", n.name or "/", *reaches(n)]) for n in order if n.on() and any(k == "dma-ranges" and v for k, v in n.props) or n.on() and sum(k == "dma-ranges" for k, _ in n.props) > 1]
    lines += ways(order, every, gic)
    for kind in KINDS:
        those = [n for n in order if n.on() and kind in n.kinds()]
        if not those:
            continue
        first = registers(those[0]) or []
        good = next((i for i, r in enumerate(first) if isinstance(r, str)), len(first))
        lines.append(" ".join(["kind", kind, *map(text, first[:good])]))
        heads = [(registers(n) or ["none"])[0] for n in those]
        lines.append(" ".join(["each", kind, *(text(h) for h in heads if not isinstance(h, str))]))
    ends = [(id(n), k, v) for n in root.kids if n.name == "chosen" for k, v in n.props if k.startswith("linux,initrd-")]
    if ends:
        value = {k: int.from_bytes(v, "big") for _, k, v in ends}
        first, last = value.get("linux,initrd-start", 0), value.get("linux,initrd-end", 0)
        whole = len(ends) == 2 == len(value) and ends[0][0] == ends[1][0] and all(len(v) in (4, 8) for *_, v in ends)
        if not whole or first > last:
            lines.append("initrd bad")
        elif first < last:
            lines.append(f"initrd {first:x}-{last:x}")
    try:
        lines.append(timer(order, every, gic))
    except Bad:
        pass
    try:
        console = stdout(root)
        lines += [f"stdout {console.name or '/'}"] if console else []
    except Bad:
        lines.append("stdout bad")
    lines += processors(root)
    return "\n".join(lines) + "\n", seen


# ---------------------------------------------------------------------------
# Random trees: buses in buses, windows that touch, meet and miss, on a grid so small
# that they do.
# ---------------------------------------------------------------------------

def cells(value: int, width: int) -> bytes:
    return (value % (1 << 32 * width)).to_bytes(4 * width, "big")


class Random:
    def __init__(self, seed: int):
        self.r, self.cpus = random.Random(seed), random.Random(f"cpus {seed}")
        self.clocks = random.Random(-1 - seed)      # its own, and put behind the shuffle, so that what the others draw stays
        self.dmas, self.reach = random.Random(f"reach {seed}"), []
        self.boxes = random.Random(f"mailboxes {seed}")
        self.tokens: list[tuple] = []
        self.count = 0

    def often(self, share: float) -> bool:
        return self.r.random() < share

    def put(self, *token) -> None:
        self.tokens.append(token)
        while self.often(0.1):
            self.tokens.append(("nop",))

    def somewhere(self, width: int) -> int:
        bases = [0, 0x100, 0x7e000000, 0xffffffc0] + ([1 << 32, 0x40_0000_0000, TOP - 0x7f] if width == 2 else [])
        return self.r.choice(bases) + 4 * self.r.randrange(16)

    def extent(self, areas: list[tuple[int, int]], width: int) -> tuple[int, int]:
        """A place and a size: mostly inside an area, now and then across its edge."""
        if not areas or self.often(0.04):
            return self.somewhere(width), self.r.choice([0, 4, 8, 16, 64])
        start, span = self.r.choice(areas)
        if self.often(0.1):
            return max(0, start + 4 * self.r.randrange(-3, span // 4 + 3)), 4 * self.r.randrange(1, 6)
        size = 4 * self.r.randrange(1, max(2, span // 4 + 1))
        return start + 4 * self.r.randrange(0, max(1, (span - size) // 4 + 1)), 0 if self.often(0.04) else size

    def begin(self, name: str, props: list[tuple[str, bytes]]) -> None:
        self.count += 1
        self.put("node", f"{name}@{self.count:x}" if name else "")
        if self.often(0.2):
            status = self.r.choices([b"okay\0", b"ok\0", b"disabled\0", b"fail\0", b"okay", b""], [6, 3, 3, 1, 1, 1])[0]
            props = props + [("status", status)]
        if props and self.often(0.03):
            props = props + [self.r.choice(props)]
        self.r.shuffle(props)
        for key, value in props:
            self.put("prop", key, value)

    def reg(self, areas, ac: int, sc: int) -> list[tuple[str, bytes]]:
        rows = [self.extent(areas, ac) for _ in range(self.r.choice([0, 1, 1, 1, 2, 3]))]
        value = b"".join(cells(a, ac) + cells(n, sc) for a, n in rows)
        if self.often(0.03):
            value += bytes(4)
        return [("reg", value)] if rows or self.often(0.3) else []

    def handle(self) -> bytes:
        return cells(self.r.choices([1, 2, 3, 0, 9], [12, 6, 3, 1, 1])[0], 1) + (bytes(4) if self.often(0.02) else b"")

    def interrupts(self) -> list[tuple[str, bytes]]:
        r, props = self.r, []
        if self.often(0.5):
            row = [r.choices([0, 1, 2], [9, 1, 1])[0], r.choice([0, 1, 5, 200, 987, 988, 1 << 31]), r.choice([1, 4, 4, 0x104, 0, 2, 8])]
            row += r.choice([[], [], [], [0], [0], [1], [7] * 3, [0] * 5])
            props.append(("interrupts", struct.pack(f">{len(row)}I", *row)[:8 if self.often(0.05) else None]))
        if self.often(0.04):
            props.append(("interrupts-extended", self.handle() + struct.pack(">3I", 0, 6, 4)))
        return props + ([("interrupt-parent", self.handle())] if self.often(0.15) else [])

    def timer(self) -> None:
        """Mostly at a controller that is there, with as many cells as that one wants."""
        r, row = self.r, []
        handle, width = r.choice(self.pics or [(self.handle(), 3)])
        fourth = [0] * (width - 3) if self.often(0.9) else r.choice([[], [0], [1]])
        for _ in range(r.choices([4, 5, 3, 2], [8, 2, 2, 1])[0]):
            row += [r.choices([1, 0], [12, 1])[0], r.choice([13, 14, 11, 10, 15, 16, 0]), r.choice([4, 8, 0xf08, 0x104]), *fourth]
        self.begin("timer", [("compatible", r.choice([b"arm,armv8-timer\0", b"arm,armv8-timer\0", b"arm,armv8-timer\0arm,armv7-timer\0", b"arm,armv7-timer\0"])),
                             ("interrupts", struct.pack(f">{len(row)}I", *row)),
                             *([("interrupt-parent", handle)] if self.often(0.9) else []),
                             *([("interrupt-names", b"virt\0phys\0")] if self.often(0.1) else [])])
        self.put("end")

    def controller(self) -> None:
        r = self.r
        kind = r.choice(["arm,gic-v3", "arm,gic-400", "arm,cortex-a15-gic", "k,a\0arm,gic-400", "arm,gic"])
        props = [("phandle", self.handle()), ("compatible", kind.encode() + b"\0")] + self.interrupts()
        width = r.choices([3, 4, 1, 2, 5], [16, 6, 1, 1, 1])[0]
        if self.often(0.9):
            props.append(("#interrupt-cells", cells(width, 1) + (bytes(4) if self.often(0.02) else b"")))
        self.pics.append((props[0][1], width))
        self.begin("pic", props)
        c = self.clocks
        if c.random() < 0.8:
            self.put("prop", "#clock-cells", cells(c.choices([1, 0, 2], [8, 1, 1])[0], 1) + (bytes(4) if c.random() < 0.05 else b""))
        m = self.boxes
        if m.random() < 0.8:
            self.tokens.append(("prop", "#mbox-cells", cells(m.choices([0, 1, 2], [8, 1, 1])[0], 1) + (bytes(4) if m.random() < 0.05 else b"")))
        self.put("end")

    def device(self, areas, ac: int, sc: int, name="dev", more=()) -> None:
        props = self.reg(areas, ac, sc) + list(more) + self.interrupts()
        if self.often(0.4):
            kinds = "\0".join(self.r.sample(["k,a", "k,b", "k,c", "k,ab", "k"], self.r.randrange(1, 4)))
            props.append(("compatible", kinds.encode() + (b"" if self.often(0.05) else b"\0")))
        self.begin(name, props)
        c = self.clocks
        if c.random() < 0.3:
            row = cells(c.choices([1, 2, 3, 0, 9], [12, 6, 3, 1, 1])[0], 1) + cells(c.choice([0, 1, 5]), 1)
            self.put("prop", "clocks", row * c.choice([1, 1, 1, 2]) + (bytes(4) if c.random() < 0.05 else b""))
        m = self.boxes
        if m.random() < 0.3:
            row = cells(m.choices([1, 2, 3, 0, 9], [12, 6, 3, 1, 1])[0], 1)
            self.tokens += [("prop", "mboxes", row * m.choice([1, 1, 1, 1, 2]))] * (1 + (m.random() < 0.03))
        self.put("end")

    def dma(self, ac: int, pac: int, sc: int) -> list[tuple[int, int]]:
        """Now and then `dma-ranges` for the bus just begun, mostly inside what is reached above it. What its own devices then reach."""
        r = self.dmas
        how = r.choices(["none", "same", "table"], [5, 1, 5])[0]
        if how != "table":
            self.tokens += [("prop", "dma-ranges", b"")] * (how == "same")
            return self.reach
        table, inner = b"", []
        for _ in range(r.randrange(1, 4)):
            start, span = r.choice(self.reach or [(0, 4096)])
            size = min((1 << 32 * min(sc, 2)) - 1 if sc else 0, r.choice([span, span, span // 2, span // 4, 0, 4 * span]))
            there = max(0, start + r.choice([0, 0, 0, span - size, 4, span, -(size // 2)]))
            kind = (lambda cs: r.choice([0, 0x02000000, 0x43000000]) << 64 if cs == 3 else 0)
            here = r.choice([0, 0x40000000, 0xc0000000, 0x40000000 + 8 * r.randrange(9)])
            table += cells(kind(ac) | here, ac) + cells(kind(pac) | there, pac) + cells(size, sc)
            if size and here + size <= 1 << 32 * min(ac, 2):
                inner.append((here, size))
        prop = ("prop", "dma-ranges", table + (bytes(4) if r.random() < 0.04 else b""))
        self.tokens += [prop] * (1 + (r.random() < 0.03))
        return inner

    def bus(self, areas, pac: int, psc: int, depth: int) -> None:
        r = self.r
        ac, sc = (pac, psc) if self.often(0.35) else (r.choice([1, 2]), r.choice([1, 2]))
        odd = self.often(0.06)
        if odd:
            ac, sc = r.choice([(3, 2)] * 5 + [(0, 1), (1, 0), (2, 3)])
        props = [("#address-cells", cells(ac, 1)), ("#size-cells", cells(sc, 1))]
        if (ac, sc) == (2, 1) and self.often(0.5):
            props = []
        if props and self.often(0.03):
            props[0] = (props[0][0], cells(ac, 2))
        if self.often(0.15):
            props.append(("interrupt-parent", self.handle()))
        if self.often(0.04):
            props.append(("#interrupt-cells", cells(3, 1)))
        inner: list[tuple[int, int]] = []
        how = r.choices(["table", "same", "none"], [80, 14, 6])[0]
        if how == "same":
            props.append(("ranges", b""))
            inner = areas if (ac, sc) == (pac, psc) else [(self.somewhere(max(1, min(ac, 2))), 64)]
        elif how == "table" and not odd:
            at, table = self.somewhere(ac), b""
            for _ in range(r.randrange(1, 5)):
                there, span = self.extent(areas, pac)
                span = max(span, 8) if self.often(0.9) else 0
                if self.often(0.12):
                    at = self.somewhere(ac)
                elif self.often(0.08):
                    at -= 4
                at = max(0, at)
                table += cells(at, ac) + cells(there, pac) + cells(span, sc)
                if span and any(a <= there and there + span <= a + n for a, n in areas):
                    inner.append((at, span))
                at += span + 4 * r.randrange(0, 3)
            props.append(("ranges", table + (bytes(4) if self.often(0.03) else b"")))
        self.begin("bus", props)
        above, self.reach = self.reach, self.dma(ac, pac, sc)
        for _ in range(3 if ac == 3 else 0):        # behind PCI, as the Raspberry Pi 5's own devices are
            wide = self.dmas.choice([1, 2]), self.dmas.choice([1, 2])
            self.begin("behind", [("#address-cells", cells(wide[0], 1)), ("#size-cells", cells(wide[1], 1))])
            self.dma(wide[0], 3, wide[1])
            self.put("end")
        # Below a bus that the CPU cannot reach there is nothing more to learn.
        for _ in range(r.randrange(2, 7) if inner else 1):
            if inner and depth < 7 and self.often(0.35):
                self.bus(inner, ac, sc, depth + 1)
            else:
                self.device(inner, ac if ac < 3 else 1, sc if sc < 3 else 1)
        self.reach = above
        self.put("end")

    def console(self) -> None:
        """What /chosen names: mostly a node that is there, by its path or an alias, now and then a little off."""
        r, paths, todo = self.r, [], [("", tree_of([t for t in self.tokens if t != ("nop",)] + [("end",)]))]
        while todo:
            path, node = todo.pop()
            todo += [(f"{path}/{kid.name}", kid) for kid in node.kids]
            paths += [path] if path else []

        def one() -> bytes:
            path = r.choice(paths)
            if self.often(0.2):
                path = "/".join(step.split("@")[0] for step in path.split("/"))
            elif self.often(0.2):
                path = r.choice([path + "/", path + "//", path[:-1], path + "x", path[1:], "/", path + "/none", path.replace("/", "//", 1)])
            return path.encode()
        names = ["serial0", "serial1", "serial", "s"]
        for _ in range(r.choices([0, 1, 2], [2, 20, 1])[0]):
            value = (one() if self.often(0.5) else r.choice(names).encode()) + r.choice([b"", b":", b":115200n8"])
            self.put("node", "chosen")
            self.put("prop", "stdout-path", value + (b"" if self.often(0.04) else r.choice([b"\0"] * 20 + [b"\0\0"])))
            self.put("end")
        for _ in range(r.choices([0, 1, 2], [1, 20, 2])[0]):
            self.put("node", "aliases")
            for name in r.sample(names, r.randrange(1, 5)) + r.sample(names, self.often(0.1)):
                self.put("prop", name, one() + (b"" if self.often(0.04) else b"\0"))
            self.put("end")

    def processors(self) -> list[tuple]:
        """By a generator of its own, so that the rest of the tree is what it was without them."""
        r, out = self.cpus, []
        for _ in range(r.choices([1, 0, 2], [20, 1, 2])[0]):
            width = r.choices([1, 2, 0, 3], [12, 6, 1, 1])[0]
            out += [("node", r.choices(["cpus", "cpus@0", "cpu"], [20, 1, 1])[0]), ("prop", "#address-cells", cells(width, r.choices([1, 2], [30, 1])[0])),
                    *([("prop", "#size-cells", cells(r.choices([0, 1], [20, 1])[0], 1))] if r.random() < 0.95 else []), *([("prop", "status", b"disabled\0")] if r.random() < 0.03 else [])]
            numbers = r.sample(range(8), 8) + [0x100, 0x1_0000_0000, 0x100_0000, 3]
            for i in range(r.choices([4, 1, 8, 12, 0], [8, 2, 4, 4, 1])[0]):
                props = [("reg", cells(numbers[i], r.choices([max(1, width), 2, 1], [20, 1, 1])[0])), ("device_type", r.choices([b"cpu\0", b"cpu", b"cache\0"], [40, 1, 1])[0]),
                         ("cpu-release-addr", cells(r.choice([0xd8, 0xe0, 0x1_0000_0000, 0xdc, 0]), r.choices([2, 1, 3], [20, 1, 2])[0])),
                         ("enable-method", r.choices([b"spin-table\0", b"psci\0", b"spin-table", b"spin-table\0psci\0", b"other\0"], [9, 6, 1, 1, 1])[0]),
                         ("capacity-dmips-mhz", cells(r.choice([446, 1024, 0]), r.choices([1, 2], [20, 1])[0])),
                         ("status", r.choice([b"okay\0", b"disabled\0", b"fail\0", b"ok\0"]))]
                props = [p for p, share in zip(props, (0.97, 0.98, 0.8, 0.85, 0.4, 0.3)) if r.random() < share]
                props += [r.choice(props)] if props and r.random() < 0.05 else []
                props += [p for p in props if p[0] == "cpu-release-addr"][:1] if r.random() < 0.04 else []
                r.shuffle(props)
                out += [("node", f"cpu@{i:x}"), *(("prop", *p) for p in props), *([("node", "cpu"), ("prop", "device_type", b"cpu\0"), ("prop", "reg", cells(9, 1)), ("end",)] if r.random() < 0.05 else []), ("end",)]
            out.append(("end",))
        return out

    def tree(self) -> tuple[bytes, list[tuple], list[tuple[int, int]]]:
        r = self.r
        ac, sc = r.choice([1, 2]), r.choice([1, 2])
        areas = [(self.somewhere(ac), 4 * r.randrange(4, 64)) for _ in range(6)]
        self.tokens, self.pics = [("node", "")], []
        self.reach = [(0, 1 << 30), (1 << 30, 3 << 28), *([(1 << 34, 1 << 33)] if ac == 2 else [])]
        for key, value in [("#address-cells", cells(ac, 1)), ("#size-cells", cells(sc, 1))]:
            self.put("prop", key, value)
        if self.often(0.8):
            self.put("prop", "interrupt-parent", self.handle())
        chosen = False
        for _ in range(14):
            what = r.choices(["bus", "dev", "memory", "reserved", "chosen", "pic"], [6, 2, 2, 1, 1, 2])[0]
            if what == "bus":
                self.bus(areas, ac, sc, 1)
            elif what == "dev":
                self.device(areas, ac, sc)
            elif what == "pic":
                self.controller()
            elif what == "memory":
                kind = r.choices([b"memory\0", b"memory", b"memoryx\0", b"cpu\0"], [12, 1, 1, 1])[0]
                self.device(areas, ac, sc, "memory", [("device_type", kind)])
            elif what == "chosen":
                self.put("node", "chosen")
                for key in ("linux,initrd-start", "linux,initrd-end") if not chosen or self.often(0.2) else ():
                    for _ in range(r.choices([0, 1, 2], [1, 20, 1])[0]):
                        self.put("prop", key, cells(4 * r.randrange(8) + 16 * key.endswith("end"), r.choices([1, 2, 3], [9, 9, 1])[0]))
                chosen = True
                self.put("end")
            else:
                self.put("node", "reserved-memory")
                status = [("status", r.choice([b"okay\0", b"disabled\0", b"reserved\0"]))] if self.often(0.2) else []
                for key, value in [("#address-cells", cells(ac, 1)), ("#size-cells", cells(sc, 1)), ("ranges", b"")] + status:
                    self.put("prop", key, value)
                for _ in range(r.randrange(0, 4)):
                    self.device(areas, ac, sc, "held", [(k, b"") for k in ("no-map", "reusable") if self.often(0.4)])
                self.put("end")
        for _ in range(r.choices([0, 1, 2], [1, 9, 2])[0]):
            self.timer()
        if ac == 2:                                      # its end wraps to 0
            memory = [("device_type", b"memory\0")] if self.often(0.5) else []
            self.begin("top", [("reg", cells(TOP - 7, ac) + cells(8, sc))] + memory)
            self.put("end")
            self.device(areas, ac, sc, "memory", [("device_type", b"memory\0")])
        self.console()
        self.tokens += self.processors() + [("end",), ("stop",)]
        reserve = [(self.somewhere(2), r.choice([0x1000, 0x80])) for _ in range(r.randrange(4))]
        blob = fdt.encode(self.tokens, reserve, strings_first=self.often(0.3), gap=8 * r.randrange(3))
        return blob, [t for t in self.tokens if t != ("nop",)], reserve


def lined(seed: int) -> tuple[list[tuple], list[str]]:
    """A tree of controllers, devices and bridges, and what it says of its lines, written down as it is made: the first
    controller is the one that the kernel takes. That is a second opinion beside the model's."""
    r = random.Random(f"lines {seed}")
    be = lambda *c: struct.pack(f">{len(c)}I", *c)  # noqa: E731
    four = r.random() < 0.3
    said, unread = {True: collections.defaultdict(set), False: collections.defaultdict(set)}, False
    # Each: its address cells, its interrupt cells, its kind, and whether it is on.
    pics = {1: (r.choice([None, 0, 1, 2]), 4 if four else 3, "arm,gic-v3" if four or r.random() < 0.3 else "arm,gic-400", True),
            2: (r.choice([None, 0, 2]), r.choice([1, 2, 3]), "other,pic", True)}
    if r.random() < 0.5:
        pics[3] = (None, 3, "arm,cortex-a15-gic", r.random() < 0.5)

    def one(pic: int) -> list[int]:
        if pic == 2:
            return [r.randrange(5) for _ in range(pics[2][1])]
        return [r.choice([0, 0, 0, 0, 1]), r.randrange(20, 40), r.choice([1, 4, 4, 4, 4, 2]), 0][:pics[pic][1]]

    def note(pic: int, row: list[int], on: bool) -> None:
        if pic == 1 and row[0] == 0:
            said[on][32 + row[1]].add({1: "edge", 4: "level"}.get(row[2], "disputed"))

    def begin(name: str) -> tuple[list[tuple], bool]:
        status = r.choice([None, None, None, b"okay\0", b"ok\0", b"disabled\0", b"reserved\0"])
        return [("node", name)] + ([("prop", "status", status)] if status else []), status in (None, b"okay\0", b"ok\0")
    nodes = []
    for pic, (ac, ic, kind, on) in pics.items():
        nodes.append([("node", f"pic@{pic}"), ("prop", "phandle", be(pic)), ("prop", "compatible", kind.encode() + b"\0"), ("prop", "#interrupt-cells", be(ic)),
                      *([("prop", "#address-cells", be(ac))] if ac is not None else []), *([] if on else [("prop", "status", b"disabled\0")]), ("end",)])
    for i in range(r.randrange(1, 7)):
        node, on = begin(f"dev@{i}")
        plain, extended = r.choice([(True, False), (True, False), (False, True), (False, True), (True, True)])
        if plain:
            pic = r.choice([1, 1, 1, 2])
            if pic != 1 or r.random() < 0.3:
                node.append(("prop", "interrupt-parent", be(pic)))
            rows = [one(pic) for _ in range(r.randrange(1, 4))]
            cut = pics[pic][1] > 1 and r.random() < 0.05
            node.append(("prop", "interrupts", be(*sum(rows, []), *[0] * cut)))
            unread |= cut and not extended
            for row in rows if not cut and not extended else ():
                note(pic, row, on)
        if extended:
            data = b""
            for _ in range(r.randrange(1, 5)):
                if r.random() < 0.15:
                    data += be(0)
                    continue
                pic = r.choice(list(pics))
                row = one(pic)
                if r.random() < 0.05:               # what follows is not there either
                    data += be(pic, *row[:-1])
                    unread = True
                    break
                data += be(pic, *row)
                note(pic, row, on)
            node.append(("prop", "interrupts-extended", data))
        nodes.append(node + [("end",)])
    for i in range(r.randrange(3)):
        node, on = begin(f"bridge@{i}")
        pci = r.random() < 0.6
        ac, ic = (3, 1) if pci else (r.choice([0, 1, 2, 3]), r.choice([1, 2, 3]))
        node += [("prop", "#address-cells", be(ac)), ("prop", "#interrupt-cells", be(ic))]
        if pci:
            windows = [(r.choice([0x1000000, 0x2000000, 0x3000000, 0x42000000, 0x43000000]), r.choice([0x10000000, 1 << 39]), r.choice([0, 0, 0, 0x1000]), r.choice([0x100000, 0x100000, 0]))
                       for _ in range(r.randrange(4))]
            node += [("prop", "compatible", b"pci-host-ecam-generic\0"), ("prop", "#size-cells", be(2)),
                     ("prop", "ranges", b"".join(be(space) + cells(at, 2) + cells(at + aside, 2) + cells(size, 2) for space, at, aside, size in windows))]
        masked = r.choices(["good", "none", "long"], [12, 5, 1])[0]
        if masked != "none":
            node.append(("prop", "interrupt-map-mask", be(*([0x1800, 0, 0, 7] if pci else [7] * (ac + ic)), *[0] * (masked == "long"))))
        data, whole = b"", masked != "long"
        for _ in range(r.randrange(1, 6)):
            pic = r.choice(list(pics))
            row = one(pic)
            child = [r.randrange(4) << 11, 0, 0, r.randrange(1, 5)] if pci else [r.randrange(4) for _ in range(ac + ic)]
            data += be(*child, pic, *[r.randrange(9) for _ in range(pics[pic][0] or 0)], *row)
            if whole:
                note(pic, row, on)
        unread |= not whole
        node.append(("prop", "interrupt-map", data))
        if r.random() < 0.5:                        # a device below it, whose line is the bridge's to turn
            node += [("node", "kid"), ("prop", "interrupts", be(*[1] * ic)), ("end",)]
        nodes.append(node + [("end",)])
    r.shuffle(nodes)
    if r.random() < 0.3:
        nodes = nodes[:2] + [[("node", "soc"), ("prop", "ranges", b""), ("prop", "#address-cells", be(2)), ("prop", "#size-cells", be(2)), *sum(nodes[2:], []), ("end",)]]
    top = [("node", ""), ("prop", "#address-cells", be(2)), ("prop", "#size-cells", be(2)), ("prop", "interrupt-parent", be(1))]
    named = {**said[False], **said[True]}
    return top + sum(nodes, []) + [("end",), ("stop",)], [f"trigger {n} {next(iter(how)) if len(how) == 1 else 'disputed'}" for n, how in sorted(named.items())] + ["trigger unreadable"] * unread


# ---------------------------------------------------------------------------
# Trees that dtb_init has to refuse, each with its reason (enum dtb_health).
# ---------------------------------------------------------------------------

NOT_A_TREE, VERSION, BLOCKS, RESERVES, STRUCTURE = 3, 4, 5, 6, 7
SMALL = """/dts-v1/;
/ { #address-cells = <2>; #size-cells = <2>; model = "m";
 chosen { stdout-path = "/uart"; seed = [5e ed ca fe 5e ed f0 0d]; };
 memory@40000000 { device_type = "memory"; reg = <0 0x40000000 0 0x80000000>; };
};"""


def refused() -> dict[str, tuple[int, bytes]]:
    tokens, _ = fdt.parse(SMALL)
    blob = fdt.encode(tokens)
    tree, names, table = struct.unpack(">3I", blob[8:20])
    nnames, size = struct.unpack(">2I", blob[32:40])
    value = blob.index(bytes.fromhex("5eedcafe5eedf00d")) - 12
    memory, chosen = blob.index(b"memory@40000000\0"), blob.index(b"chosen\0")
    model_ = blob.index(b"m\0\0\0") - 12       # two bytes, and two of padding
    end = tree + size - 4
    assert blob[end - 4:end + 4] == struct.pack(">2I", 2, 9), "the last node's end, then the tree's"
    assert table == 40 and tree == 56, "the reserve table is its end entry alone, the tree follows"

    def put(*pairs, of=blob) -> bytes:
        out = bytearray(of)
        for where, word in zip(pairs[::2], pairs[1::2]):
            out[where:where + 4] = struct.pack(">I", word)
        return bytes(out)

    def other(*lists, **layout) -> bytes:
        return fdt.encode([token for some in lists for token in some], **layout)
    nops, stop, late = [("nop",)] * 4, tokens[-1:], [("prop", "seed", bytes(8))]

    def deep(n: int) -> list[tuple]:
        return [("node", "" if i == 0 else f"n{i}") for i in range(n)] + [("end",)] * n + stop
    nul = [("prop", "zeros", bytes(64))]
    gaps = other(tokens, gap=40)        # the strings block may begin in the zeros before it
    far = struct.unpack(">I", gaps[12:16])[0]
    return {
        "magic": (NOT_A_TREE, put(0, 0xd00dfeee)),
        "version_16": (VERSION, put(20, 16)),
        "wants_an_18_reader": (VERSION, put(20, 18, 24, 18)),
        "too_long": (BLOCKS, put(4, (2 << 20) + 8)),
        "shorter_than_its_header": (BLOCKS, put(4, 36)),
        "struct_past_end": (BLOCKS, put(36, len(blob))),
        "struct_starts_past_end": (BLOCKS, put(8, len(blob) + 64)),
        "struct_in_the_header": (BLOCKS, put(8, 36, 36, 20)),
        "strings_past_end": (BLOCKS, put(32, len(blob))),
        "strings_in_the_header": (BLOCKS, put(12, 0, 32, 40)),
        "strings_over_struct": (BLOCKS, put(12, tree + 8, 32, nnames + names - tree - 8)),
        "struct_not_aligned": (BLOCKS, put(8, tree + 2, 36, size - 4)),
        "struct_size_not_aligned": (BLOCKS, put(36, model_ + 14 - tree)),
        "table_in_the_header": (RESERVES, put(16, 24)),
        "table_not_aligned": (RESERVES, put(16, 44, of=other(tokens, gap=24))),
        "table_past_end": (RESERVES, put(16, (len(blob) + 15) & ~7)),
        # Its end entry is taken away, and there are zeros in the block that follows.
        "table_ends_in_the_tree": (RESERVES, put(40, 1, of=other(tokens[:1], nul, tokens[1:]))),
        "table_ends_in_the_strings": (RESERVES, put(12, far - 24, 32, nnames + 24, 16, (far - 17) & ~7, of=gaps)),
        "table_ends_behind_all": (RESERVES, put(40, 1, of=other(tokens, pad=64))),
        "table_never_ends": (RESERVES, put(40, 1)),
        "no_root": (STRUCTURE, other(nops, stop)),
        "nothing": (STRUCTURE, other(stop)),
        "empty_block": (STRUCTURE, put(36, 0)),
        "root_behind_nops": (STRUCTURE, other(nops, tokens)),
        "second_root": (STRUCTURE, other(tokens[:-1], tokens)),
        "property_before_the_root": (STRUCTURE, other(late, tokens)),
        "property_alone": (STRUCTURE, other(late, stop)),
        "property_behind_the_root": (STRUCTURE, other(tokens[:-1], late, stop)),
        "property_behind_a_child": (STRUCTURE, other(tokens[:-2], late, tokens[-2:])),
        "property_behind_the_end": (STRUCTURE, other(tokens, late)),
        "word_behind_the_end": (STRUCTURE, other(tokens, [("word", 0)])),
        "second_end": (STRUCTURE, other(tokens, stop)),
        "seventeen_deep": (STRUCTURE, other(deep(17))),
        "no_end": (STRUCTURE, put(end, 4)),
        "end_in_a_node": (STRUCTURE, put(end - 4, 4)),
        "ends_at_once": (STRUCTURE, put(tree, 9)),
        "closed_twice": (STRUCTURE, other(tokens[:-1], tokens[-2:])),
        "start_of_a_node_gone": (STRUCTURE, put(*(x for i in range(5) for x in (memory - 4 + 4 * i, 4)))),
        "unknown_token": (STRUCTURE, other(tokens[:2], [("word", 7)], tokens[2:])),
        "unknown_token_for_an_end": (STRUCTURE, put(end - 4, 7)),
        # The structure block is the blob's last, so that a step too far leaves the blob.
        "blob_ends_in_node_name": (STRUCTURE, other(tokens[:1], [("word", 1), ("word", 0x61626364)], strings_first=True)),
        "blob_ends_in_property": (STRUCTURE, other(tokens[:1], [("word", 3)], strings_first=True)),
        "block_ends_in_node_name": (STRUCTURE, put(36, chosen + 4 - tree)),
        "block_ends_in_property": (STRUCTURE, put(36, value + 8 - tree)),
        "block_ends_in_value": (STRUCTURE, put(36, value + 16 - tree)),
        "value_past_end": (STRUCTURE, put(value + 4, size)),
        "value_wraps": (STRUCTURE, put(value + 4, 0xfffffffd)),
        "name_past_end": (STRUCTURE, put(value + 8, len(blob))),
        "name_not_ended": (STRUCTURE, put(32, nnames - 1)),
    } | {"MISPLACED": (2, blob)}


FAULTS: dict[str, tuple[str, ...]] = {
    # The header.
    "any_place": ("if ((base & 7u) != 0) return DTB_MISPLACED;", ""),
    "any_magic": ("if (be32_to_host(hdr->magic) != FDT_MAGIC) return DTB_NOT_A_TREE;", ""),
    "old_version": ("be32_to_host(hdr->version) < 17 || ", ""),
    "new_version": (" || be32_to_host(hdr->last_comp_version) > 17", ""),
    "any_length": ("if (total > DTB_SIZE_MAX) return DTB_BLOCKS;", ""),
    "tree_in_header": ("tree < head || ", ""),
    "tree_past_end": ("tree_end > total || ", ""),
    "names_in_header": ("names < head || ", ""),
    "names_past_end": (" || names_end > total", ""),
    "blocks_meet": ("if (meet(tree, tree_end, names, names_end)) return DTB_BLOCKS;", ""),
    "tree_not_aligned": ("if (((tree | tree_end) & 3u) != 0) return DTB_BLOCKS;", ""),
    "table_in_header": ("g_dtb.off_reserve < head || ", ""),
    "table_not_aligned": ("(g_dtb.off_reserve & 7u) != 0 || ", ""),
    "table_unasked": (" || !reserves_end(blob)", " || (reserves_end(blob) && false)"),
    "table_into_tree": ("meet(from, at + 16, tree, tree + g_dtb.size_struct) ||", "false ||"),
    "table_into_names": ("meet(from, at + 16, names, names + g_dtb.size_strings)", "false"),
    "table_past_end": ("at + 16 <= g_dtb.totalsize", "true"),
    # The structure block.
    "second_root": ("if (depth == 0 && at != 4) return false;", ""),
    "any_depth": ("if (++depth > DTB_MAX_DEPTH) return false;", "depth++;"),
    "one_less_deep": ("if (++depth > DTB_MAX_DEPTH) return false;", "if (++depth >= DTB_MAX_DEPTH) return false;"),
    "node_name_unended": ("if (l == left) return false;", ""),
    "closed_too_often": ("            if (depth == 0) return false;\n            depth--;", "            if (depth) depth--;"),
    "property_late": ("last == FDT_END_NODE || size - at < 8", "size - at < 8"),
    "property_cut": ("last == FDT_END_NODE || size - at < 8", "last == FDT_END_NODE"),
    "value_past_end": ("if (len > size - at) return false;", ""),
    "name_past_end": ("if (nameoff >= nstrings) return false;", ""),
    "name_unended": ("if (k_strnlen(strings + nameoff, left) == left) return false;", ""),
    "end_in_a_node": ("return depth == 0 && last == FDT_END_NODE && at == size;", "return last == FDT_END_NODE && at == size;"),
    "end_without_root": ("return depth == 0 && last == FDT_END_NODE && at == size;", "return depth == 0 && at == size;"),
    "end_before_the_last": ("return depth == 0 && last == FDT_END_NODE && at == size;", "return depth == 0 && last == FDT_END_NODE;"),
    "any_token": ("        default:\n            return false;\n        }\n        last = tok;", "        default:\n            break;\n        }\n        last = tok;"),
    "no_end": ("        last = tok;\n    }\n    return false;", "        last = tok;\n    }\n    return true;"),
    "nops_refused": ("        case FDT_NOP:\n            continue;\n        case FDT_BEGIN_NODE: {\n            if", "        case FDT_BEGIN_NODE: {\n            if"),
    # The registers.
    "no_address_width_is_1": ("(i == 0 ? 2u : 1u)", "1u"),
    "no_size_width_is_2": ("(i == 0 ? 2u : 1u)", "2u"),
    "width_of_two_cells": ("if (present < 0 || (present && len != 4)) return false;", "if (present < 0) return false;"),
    "odd_width_is_read": ("if (*out[i] != 1 && *out[i] != 2) *usable = false;", ""),
    "odd_parent_is_read": ("if (!usable || said < 0", "if (said < 0"),
    "tuple_not_whole": ("return len % tuple == 0 ? (int)(len / tuple) : -1;", "return (int)(len / tuple);"),
    "first_tuple_alone": ("p += (size_t)idx * (ac + sc) * 4;", ""),
    "empty_is_a_place": ("if (bytes == 0) return DTB_REG_NONE;", ""),
    "tuple_wraps": ("if (!range_holds(addr, bytes)) return DTB_REG_BAD;", ""),
    "no_ranges_is_identity": (" || (!said && !dma)) return DTB_REG_BAD;", ") return DTB_REG_BAD;"),
    "no_dma_ranges_is_no_way": (" || (!said && !dma)) return DTB_REG_BAD;", " || !said) return DTB_REG_BAD;"),
    "ranges_twice": ("if (!usable || said < 0 || ", "if (!usable || "),
    "a_device_goes_where_the_cpu_does": ('dma ? "dma-ranges" : "ranges"', '"ranges"'),
    "dma_wants_like_widths": ("} else if (!dma && (ac != pac", "} else if ((ac != pac"),
    "reach_of_a_bus_that_is_off": (" && dtb_node_enabled(*bus)) return true;", ") return true;"),
    "reach_of_an_empty_property": ("(said < 0 || len != 0) && dtb_node_enabled", "dtb_node_enabled"),
    "reach_said_twice_is_none": ("(said < 0 || len != 0) && dtb_node_enabled", "said > 0 && len != 0 && dtb_node_enabled"),
    "reach_from_the_devices_side": ("    u64 at = bus_address(p, up[0]), span", "    u64 at = from, span"),
    "reach_of_the_first_window": ("    p += (size_t)idx * stride;\n    u64 from = bus_address(p, own[0]), cut = 0;\n", "    u64 from = bus_address(p, own[0]), cut = 0;\n    p += (size_t)idx * stride;\n"),
    "reach_where_the_device_begins": ("*dev = from + cut;", "*dev = from;"),
    "reach_cut_by_the_last_bus": ("*cut += before;", "*cut = before;"),
    "reach_wraps_at_the_device": ("    if (!range_holds(from, span)) return DTB_REG_BAD;\n", ""),
    "reach_with_the_parents_size": ("prop_cells(p + up[0] * 4, own[1]);", "prop_cells(p + up[0] * 4, up[1]);"),
    "reach_is_not_translated": ("span != 0 ? seen_by_cpu(parent, up[0], up[1], true, &span, &at, &cut) : DTB_REG_NONE;", "span != 0 ? DTB_REG_OK : DTB_REG_NONE;"),
    "reach_of_nothing_is_translated": ("span != 0 ? seen_by_cpu(parent, up[0], up[1], true, &span, &at, &cut) : DTB_REG_NONE;", "seen_by_cpu(parent, up[0], up[1], true, &span, &at, &cut);"),
    "reach_of_a_cut_list": ("|| node_prop(bus, \"dma-ranges\", &p, &len) != 1)\n        return DTB_REG_BAD;\n    const u32 stride = (own[0] + up[0] + own[1]) * 4;\n    if (len % stride) return DTB_REG_BAD;",
                            "|| node_prop(bus, \"dma-ranges\", &p, &len) != 1)\n        return DTB_REG_BAD;\n    const u32 stride = (own[0] + up[0] + own[1]) * 4;"),
    "reach_of_two_cells_at_most": ("return ac - 1u <= 2u && sc - 1u <= 1u;", "return ac - 1u <= 1u && sc - 1u <= 1u;"),
    "reach_with_pcis_kind": ("return cells == 3 ? prop_cells(p + 4, 2) : prop_cells(p, cells);", "return prop_cells(p, cells);"),
    "reach_of_nothing_is_bad": ("if (!found) return dma ? DTB_REG_NONE : DTB_REG_BAD;", "if (!found) return DTB_REG_BAD;"),
    "reach_not_cut": ("            bytes = part;\n", ""),
    "reach_cut_at_the_end_alone": ("host = there + from;", "host = there + (dma ? addr - child : from);"),
    "reach_cut_is_bad": ("if (part != bytes && !dma) return DTB_REG_BAD;", "if (part != bytes) return DTB_REG_BAD;"),
    "ranges_not_whole": ("            if (len % stride) return DTB_REG_BAD;\n", ""),
    "empty_window_counts": ("if (span == 0) continue;", ""),
    "window_wraps_below": ("!range_holds(child, span) || ", ""),
    "window_wraps_above": (" || !range_holds(there, span)", ""),
    "last_window_wins": ("if (found || !meet(addr", "if (!meet(addr"),
    "second_window_refused": ("if (found || !meet(addr, addr + bytes, child, child + span)) continue;", "if (!meet(addr, addr + bytes, child, child + span)) continue;\n                if (found) return DTB_REG_BAD;"),
    "half_hit_passed_over": ("if (part != bytes && !dma) return DTB_REG_BAD;", "if (part != bytes && !dma) continue;"),
    "window_start_alone": ("host = there + from;", "host = there;"),
    "one_bus_alone": ("bus = parent; ac = pac; sc = psc;", "break;"),
    "widths_stay": ("bus = parent; ac = pac; sc = psc;", "bus = parent; ac = pac; (void)psc;"),
    "unlike_identity": ("} else if (!dma && (ac != pac || sc != psc)) {", "} else if (false) {"),
    # Which nodes.
    "disabled_parent": ("if (node == DTB_NODE_ROOT) return state;", "return state;"),
    "two_states": ("if (status < 0 || (status == 1 && ", "if ((status == 1 && "),
    "any_word_is_off": ('prop_says(p, len, "disabled")) return', '!prop_says(p, len, "okay") && !prop_says(p, len, "ok")) return'),
    "off_twice_is_off": ('if (status == 1 && prop_says(p, len, "disabled"))', 'if (status != 0 && prop_says(p, len, "disabled"))'),
    "off_is_other": ('if (status == 1 && prop_says(p, len, "disabled")) return DTB_STATE_OFF;', ""),
    "word_with_more_behind": ("len != 0 && k_strnlen((const char *)p, len) == len - 1;", "len != 0;"),
    "word_unended": ("len != 0 && k_strnlen((const char *)p, len) == len - 1;", "len != 0 && k_strnlen((const char *)p, len) >= len - 1;"),
    "parent_forgets": ("            state = DTB_STATE_OTHER;", "            state = DTB_STATE_OTHER;\n        else\n            state = DTB_STATE_ON;"),
    "childs_property_counts": ("    while (walker_next(&w, NULL, &prop, &p, &bytes) == FDT_PROP) {", "    for (u32 tok; (tok = walker_next(&w, NULL, &prop, &p, &bytes)) != FDT_END_NODE && tok != FDT_END;) {\n        if (tok != FDT_PROP) continue;"),
    "property_twice": ("if (found) return -1;", ""),
    "kind_unended": ("if (end == len) return false;", ""),
    "disabled_ones_too": ("        if (dtb_node_enabled(*node)) return true;", "        return true;"),
    "node_from_its_nops": ("        uint32_t tok = walker_next(&w, &name, NULL, NULL, NULL);\n        if (tok == FDT_END) return false;", "        const uint8_t *was = w.cur;\n        uint32_t tok = walker_next(&w, &name, NULL, NULL, NULL);\n        if (tok == FDT_END) return false;",
                           "*node = (u32)((const uint8_t *)name - dtb_struct_base()) - 4u;", "*node = (u32)(was - dtb_struct_base());"),
    # Interrupts.
    "line_of_any_controller": ("if (l.to != gic || !gic_cells(gic, l.cells)) return NULL;", "if (l.cells < 3) return NULL;"),
    "line_of_a_wrong_width": ("if (l.to != gic || !gic_cells(gic, l.cells)) return NULL;", "if (l.to != gic || l.cells < 3) return NULL;"),
    "line_without_extended": ('int has = node_prop(node, "interrupts-extended", &l->at, &len);\n    l->each = has != 0;', "int has = 0;\n    l->each = false;"),
    "line_beside_extended": ('if (has == 0) has = node_prop(node, "interrupts", &l->at, &len);',
                             'const u8 *q; u32 n;\n    if (node_prop(node, "interrupts", &q, &n) == 1) { l->at = q; len = n; l->each = false; has = 1; }'),
    "line_of_any_sense": ("if (flags != DTB_IRQ_EDGE_RISING && flags != DTB_IRQ_LEVEL_HIGH) return false;", ""),
    "line_with_more_behind": (" || len % (l->cells * 4u) != 0;", ";"),
    "line_of_any_number_of_cells": (" || l->cells - 1u >= len / 4u", ""),
    "empty_place_ends_the_list": ("if (handle != 0 && (!node_by_phandle(handle, &l->to) || !node_u32(l->to, \"#interrupt-cells\", &l->cells))) return false;",
                                  "if (!node_by_phandle(handle, &l->to) || !node_u32(l->to, \"#interrupt-cells\", &l->cells)) return false;"),
    "empty_place_is_the_last_ones": ("        l->to = DTB_NODE_NONE;          // an empty place in the list, with a handle of 0 and no more\n        l->cells = 0;\n", ""),
    "entry_cut": ("    if (l->cells > (u32)(l->end - l->at) / 4u) return false;\n", ""),
    "end_of_the_list_unseen": ("if (l->bad || l->at == l->end) return false;", "if (l->bad) return false;"),
    "line_by_place_alone": ("        if (named) {\n            if (!node_by_phandle", "        if (named && node == DTB_NODE_ROOT) {\n            if (!node_by_phandle"),
    "line_one_step_up": ("step < 2 * DTB_MAX_DEPTH", "step < 1"),
    "line_of_five_cells": ("return cells == DTB_GIC_INT_CELLS || (cells == DTB_GIC_INT_CELLS + 1u && dtb_node_compat(gic, \"arm,gic-v3\"));", "(void)gic; return cells >= DTB_GIC_INT_CELLS;"),
    "line_of_four_cells_on_any": (" && dtb_node_compat(gic, \"arm,gic-v3\"));", " && gic);"),
    "line_of_three_cells_alone": ("return cells == DTB_GIC_INT_CELLS || (cells == DTB_GIC_INT_CELLS + 1u && dtb_node_compat(gic, \"arm,gic-v3\"));", "(void)gic; return cells == DTB_GIC_INT_CELLS;"),
    "private_line": ("if (prop_be32(p) != DTB_GIC_SPI_TYPE || number", "if (number"),
    "line_past_the_last": (" || number >= DTB_GIC_SPI_COUNT) return false;", ") return false;"),
    "always_a_level": ("*out_level = flags == DTB_IRQ_LEVEL_HIGH;", "*out_level = true;"),
    "line_by_the_low_bits": ("flags = prop_be32(p + 8);", "flags = prop_be32(p + 8) & DTB_IRQ_SENSE_MASK;"),
    "fourth_cell_unseen": ("return l.cells > DTB_GIC_INT_CELLS && prop_be32(p + 12) != 0 ? NULL : p;", "return p;"),
    # What the whole tree says of a line, and the PCI host.
    "trigger_first_alone": ("while (own_line_next(&own, &p))", "if (own_line_next(&own, &p))"),
    "trigger_first_says_it": ("return said == DTB_LINE_UNNAMED || said == now ? now : DTB_LINE_DISPUTED;", "return said == DTB_LINE_UNNAMED ? now : said;"),
    "trigger_last_says_it": ("return said == DTB_LINE_UNNAMED || said == now ? now : DTB_LINE_DISPUTED;", "return now;"),
    "trigger_of_any_sense": ("flags == DTB_IRQ_EDGE_RISING ? DTB_LINE_EDGE : DTB_LINE_DISPUTED;", "DTB_LINE_EDGE;"),
    "trigger_always_an_edge": ("flags == DTB_IRQ_LEVEL_HIGH ? DTB_LINE_LEVEL :", "0 ? DTB_LINE_LEVEL :"),
    "trigger_of_what_is_off": ("            if (dtb_node_enabled(node) == (off != 0)) continue;\n", ""),
    "trigger_of_none_that_is_off": ("off < 2u && said == DTB_LINE_UNNAMED; off++", "off < 1u && said == DTB_LINE_UNNAMED; off++"),
    "trigger_of_one_off_beside_one_on": ("off < 2u && said == DTB_LINE_UNNAMED; off++", "off < 2u; off++"),
    "trigger_of_all_as_wide": ("    l->at += (size_t)l->cells * 4;\n", "    l->at += l->each && l->cells ? 12 : (size_t)l->cells * 4;\n"),
    "trigger_of_any_controller": ("if (own.to == gic) said", "if (own.cells >= 3) said"),
    "trigger_of_any_bridge": ("if (m.controller == gic) said", "if (child) said"),
    "trigger_without_bridges": ("while (leads == 1 && line_map_next(&m, &child, &p))", "while (leads == 7 && line_map_next(&m, &child, &p))"),
    "trigger_unread_in_silence": ("return said == DTB_LINE_UNNAMED && unread ? DTB_LINE_UNREADABLE : said;", "return said;"),
    "trigger_unread_list": ("if (own.bad || leads < 0", "if (leads < 0"),
    "trigger_unread_map": ("own.bad || leads < 0 || ", "own.bad || "),
    "trigger_cut_map": (" || (leads == 1 && m.bad)) unread", ") unread"),
    "trigger_unread_above_all": ("return said == DTB_LINE_UNNAMED && unread ?", "return unread ?"),
    "trigger_of_five_cells": ("|| !gic_cells(gic, counts)) return", ") return"),
    "private_line_is_shared": ("if (prop_be32(line) != DTB_GIC_SPI_TYPE || prop_be32(line + 4)", "if (prop_be32(line + 4)"),
    "map_of_like_rows": ("            m->up = has ? prop_be32(p) : 0u;\n", "            m->up = has ? prop_be32(p) : 2u;\n"),
    "map_of_one_controller": ("if (handle != m->handle || m->handle == 0) {", "if (m->handle == 0) {"),
    "map_row_cut": ("if (m->up > left - before || m->cells > left - before - m->up) return false;", ""),
    "map_mask_of_any_length": ("return masked == 1 && mask_len != m->child * 4u ? -1 : 1;", "return 1;"),
    "map_of_any_controller": ("if (!is_gic(m->controller) || !dtb_node_enabled(m->controller) || !gic_cells(m->controller, m->cells)) continue;", "if (m->cells < 2) continue;"),
    "map_mask_unasked": ("^ want[i]) & (m.mask ? prop_be32(m.mask + i * 4) : ~0u)) == 0", "^ want[i])) == 0"),
    "map_mask_has_to_be_there": ("if (masked < 0 || ", "if (masked != 1 || "),
    "map_no_mask_is_none": (": ~0u)) == 0", ": 0u)) == 0"),
    "map_pin_unasked": ("i < DTB_PCI_CHILD; i++)\n            same", "i < DTB_PCI_CHILD - 1u; i++)\n            same"),
    "window_of_another_space": ("& 3u) != space) continue;", "& 2u) != (space & 2u)) continue;"),
    "window_where_the_bus_has_it": (" || seen_by_cpu(bus, ac, sc, false, &size, &base, &cut) != DTB_REG_OK || base != there) return false;", " || (seen_by_cpu(bus, ac, sc, false, &size, &base, &cut) == DTB_REG_BAD && 0)) return false;"),
    "window_at_two_places": (" || base != there) return false;", " || (there && 0)) return false;"),
    "window_of_two_cells_always": ("u64 base = prop_cells(p + 12, ac), size", "u64 base = prop_cells(p + 12, 2), size"),
    "window_of_any_host": ("|| cells != 3 || !node_u32", "|| cells == 0 || !node_u32"),
    "cpu_that_is_off": ("!dtb_node_enabled(e.off) || node_prop(e.off, \"device_type\"", "node_prop(e.off, \"device_type\""),
    "cpu_anywhere": ('!k_streq(cpus.name, "cpus")', "0"),
    "cpu_of_any_type": (""" ||
                !prop_says(p, len, "cpu")) continue;""", ") continue;"),
    "cpus_in_the_tree's_order": ("g_cpus[i - 1].mpidr > cpu.mpidr", "0"),
    "cpus_like_ones_turned": ("g_cpus[i - 1].mpidr > cpu.mpidr", "g_cpus[i - 1].mpidr >= cpu.mpidr"),
    "cpus_past_eight_by_order": ("held < DTB_MAX_CPUS ? held++ : DTB_MAX_CPUS;", "held; if (held == DTB_MAX_CPUS) continue; held++;"),
    "cpus_eight_counted": ("            g_cpu_count++;\n", "            if (g_cpu_count < 8) g_cpu_count++;\n"),
    "cpu_number_of_one_cell": ("len == ac * 4 && (prop_cells", "len >= 4 && (prop_cells"),
    "cpu_number_any_bits": (" && (prop_cells(p, ac) & ~CPU_NUMBER_BITS) == 0", ""),
    "cpu_number_24_bits": ("0xff00ffffffull", "0xffffffull"),
    "cpu_default_width": ("bus_widths(bus, &ac, &sc, &usable) && (ac == 1 || ac == 2) && sc == 0", "((ac = 1), (void)sc, (void)usable, (void)bus, true)"),
    "cpu_sizes_in_cpus": (" && sc == 0 &&\n", " &&\n"),
    "cpu_method_first_word": ('prop_says(p, len, "spin-table")', 'k_streq((const char *)p, "spin-table")'),
    "cpu_method_unknown_is_none": ("    cpu.start = DTB_CPU_OTHER;\n", ""),
    "cpu_release_crooked": (" && (prop_cells(p, 2) & 7u) == 0) {", ") {"),
    "cpu_release_short": ('node_prop(node, "cpu-release-addr", &p, &len) == 1 && len == 8', 'node_prop(node, "cpu-release-addr", &p, &len) == 1 && len >= 4'),
    "cpu_release_twice": ('node_prop(node, "cpu-release-addr", &p, &len) == 1', 'node_prop(node, "cpu-release-addr", &p, &len) != 0'),
    "cpu_past_the_table": ("idx >= DTB_MAX_CPUS || idx >= g_cpu_count", "idx > DTB_MAX_CPUS || idx >= g_cpu_count"),
    "timer_first": ("#define DTB_TIMER_VIRTUAL    2u", "#define DTB_TIMER_VIRTUAL    0u"),
    "timer_second": ("#define DTB_TIMER_VIRTUAL    2u", "#define DTB_TIMER_VIRTUAL    1u"),
    "timer_shared": ("prop_be32(p) != DTB_GIC_PPI_TYPE || ", ""),
    "timer_past_the_last": (" || prop_be32(p + 4) >= DTB_GIC_PPI_COUNT", ""),
    "timer_by_place_despite_names": ('if (node_prop(node, "interrupt-names", &p, &len) != 0) return false;', ""),
    "every_entry_is_the_first": ("} while (idx-- != 0);", "} while (idx-- == 77u);"),
    "handle_twice": ("if (found++) return false;", "if (found++) continue;", "    return found == 1;\n", "    return found != 0;\n"),
    "clock_of_several": ("node_prop(node, prop, &p, &len) != 1 || len != 4u + cells * 4u)", "node_prop(node, prop, &p, &len) != 1 || len < 4u + cells * 4u)"),
    "clock_twice": ("node_prop(node, prop, &p, &len) != 1 || len != 4u + cells * 4u)", "node_prop(node, prop, &p, &len) == 0 || len != 4u + cells * 4u)"),
    "clock_of_any_width": ("if (!node_u32(from, counts, &own) || own != cells) return false;", "if (!node_u32(from, counts, &own)) return false;"),
    "clock_of_anybody": ("if (!node_u32(from, counts, &own) || own != cells) return false;", "(void)counts; (void)own;"),
    "clock_is_the_handle": ("    *which = p + 4;\n", "    *which = p;\n"),
    "clock_told_too_early": ("    if (!node_by_phandle(prop_be32(p), &from)) return false;\n    if (!node_u32(from, counts", "    if (!node_by_phandle(prop_be32(p), &from)) return false;\n    *provider = from;\n    if (!node_u32(from, counts"),
    "mailbox_with_a_number": ('provided(node, "mboxes", "#mbox-cells", 0,', 'provided(node, "mboxes", "#mbox-cells", 1,'),
    "mailbox_counted_as_a_clock": ('provided(node, "mboxes", "#mbox-cells", 0,', 'provided(node, "mboxes", "#clock-cells", 0,'),
    "handle_of_nobody": ("if (phandle == 0 || phandle == 0xffffffffu) return false;", ""),
    "handle_unreadable": ("if (has < 0 || (has && len != 4)) return false;", "if (has < 0 || (has && len != 4)) continue;"),
    "parent_unreadable": ("if (named < 0 || (named && len != 4)) return false;", "if (named < 0) return false;"),
    "cells_unreadable": ("if (counts < 0 || (counts && len != 4)) return false;", "if (counts < 0) return false;"),
    # The console.
    "stdout_twice": ("        if (here < 0 || (here && found)) return -1;", "        if (here < 0) return -1;\n        if (here && found) return 1;"),
    "stdout_twice_in_one": ("        if (here < 0 || (here && found)) return -1;", "        if (here < 0) continue;\n        if (here && found) return -1;"),
    "stdout_unended": ("if (named < 0 || !one_string(p, len)) return DTB_REG_BAD;", "if (named < 0 || len == 0) return DTB_REG_BAD;"),
    "alias_unended": ("n, &p, &len) != 1 || !one_string(p, len)) return", "n, &p, &len) != 1 || len == 0) return"),
    "options_are_the_name": ("while (n < len - 1 && p[n] != ':') n++;", "n = len - 1;"),
    "alias_that_begins_so": ("    return k_strneq(s, name, n) && s[n] == '\\0';", "    return k_strneq(s, name, n);"),
    "no_alias": ("    if (p[0] != '/') {\n        if (root_prop", "    if (p[0] != '/') return DTB_REG_BAD;\n    if (0) {\n        if (root_prop"),
    "path_without_a_root": ("if (n == 0 || path[0] != '/') return false;", "if (n == 0) return false;"),
    "empty_step": ("if (end == i || !child_named", "if (end != i && !child_named"),
    "address_is_needed": ("return whole == 1 || (whole == 0 && part == 1);", "return whole == 1;"),
    "first_of_two": ("return whole == 1 || (whole == 0 && part == 1);", "return whole || part;"),
    "part_beside_the_whole": ("return whole == 1 || (whole == 0 && part == 1);", "return whole + part == 1;"),
    "part_over_the_whole": ("} else if (whole == 0 && e.namelen > n", "} else if (e.namelen > n"),
    "any_letter_behind": (" && e.name[n] == '@' && ", " && "),
    "first_step_alone": ("i < n; i = end + 1) {", "i < n; i = n) {"),
    # Memory.
    "two_types": ("if (typed < 0) return DTB_REG_BAD;", "if (typed < 0) typed = 0;"),
    "type_of_any_length": ('!prop_says(type, len, "memory")', '!k_streq((const char *)type, "memory")'),
    "memory_all_ours": ("m->ours = dtb_node_enabled(e.off);", "m->ours = true;"),
    "memory_not_on_unseen": ("        m->ours = dtb_node_enabled(e.off);", "        m->ours = dtb_node_enabled(e.off);\n        if (!m->ours) m->node = DTB_NODE_NONE;"),
    "bad_bank_passed_over": ("if (r != DTB_REG_NONE) return r;", "if (r == DTB_REG_OK) return r;"),
    "bad_node_passed_over": ("            if (tuples < 0) return DTB_REG_BAD;\n            while (m->tuple < (u32)tuples) {", "            while ((int)m->tuple < tuples) {"),
    "first_bank_of_a_node": ("while (m->tuple < (u32)tuples) {", "while (m->tuple < 1 && m->tuple < (u32)tuples) {"),
    "empty_hold": ("if (*size != 0) return range_holds", "return range_holds"),
    "hold_wraps": ("return range_holds(*pa, *size) ? DTB_REG_OK : DTB_REG_BAD;", "return DTB_REG_OK;"),
    "first_kept_node_alone": ("        r->parent = e.off;", "        if (r->parent != DTB_NODE_ROOT) return false;\n        r->parent = e.off;"),
    "second_kept_node_from_its_middle": ("        r->at = 0;\n", ""),
    "kept_disabled": ("if (!e.is_node || dtb_node_state(e.off) == DTB_STATE_OFF) continue;", "if (!e.is_node) continue;"),
    "kept_only_when_on": ("if (!e.is_node || dtb_node_state(e.off) == DTB_STATE_OFF) continue;", "if (!e.is_node || !dtb_node_enabled(e.off)) continue;"),
    # The initial file system.
    "one_end_is_none": ("if (starts == 0 && ends == 0) continue;", "if (starts == 0 || ends == 0) continue;"),
    "second_pair": ("if (pair || starts != 1 || ends != 1)", "if (starts != 1 || ends != 1)"),
    "start_twice": ("if (pair || starts != 1 || ends != 1)", "if (pair || starts == 0 || ends != 1)"),
    "end_twice": ("if (pair || starts != 1 || ends != 1)", "if (pair || starts != 1 || ends == 0)"),
    "start_of_any_length": ("(alen != 4 && alen != 8) || ", "alen < 4 || "),
    "end_of_any_length": (" || (blen != 4 && blen != 8)", " || blen < 4"),
    "ends_first": ("if (from > to) return DTB_REG_BAD;", "if (from > to) return DTB_REG_NONE;"),
    "empty_files": ("if (from == to) return DTB_REG_NONE;", ""),
    "nomap_unseen": ('"no-map"', '"nomap"'),
}


def main() -> int:
    logs, mutants = hostc.arguments(__doc__, "dtc")
    trees = logs / "trees"
    trees.mkdir()
    want: dict[str, tuple[str, list[str]]] = {}      # the whole output, and lines that must be in it
    tally: collections.Counter = collections.Counter()
    words: collections.Counter = collections.Counter()
    for name, (blob, lines) in boards().items():
        (trees / f"{name}.dtb").write_bytes(blob)
        want[name] = model(*fdt.decode(blob))[0], [line for line in lines.splitlines() if line]
    for seed in range(100):
        blob, tokens, reserve = Random(seed).tree()
        (trees / f"random-{seed}.dtb").write_bytes(blob)
        text, seen = model(tokens, reserve)
        want[f"random-{seed}"] = text, []
        tally.update((min(depth, 3), answer) for depth, answer in seen)
        words.update(" ".join(line.split()[:2 if line.endswith("d bad") or line == "stdout bad" else 1]) for line in text.splitlines())
        words.update(f"reach {'a piece' if '+' in w else w}" for line in text.splitlines() if line.startswith("reach ") for w in line.split()[2:])
    for seed in range(300):
        tokens, said = lined(seed)
        (trees / f"lines-{seed}.dtb").write_bytes(fdt.encode(tokens))
        text = model(tokens, [])[0]
        want[f"lines-{seed}"] = text, said
        if said != [line for line in text.splitlines() if line.startswith("trigger ")]:
            print(f"FAIL: the model and the maker of lines-{seed} are of two opinions: {said}, {text}")
            return 1
        words.update(line.split()[0] if line[0] != "t" else f"lines {line.split()[-1]}" for line in text.splitlines() if line.startswith(("trigger ", "intx ", "window ")))
    for name in ("uconsole-cm4", "qemu-virt"):
        if "trigger unreadable" in want[name][0]:
            print(f"FAIL: there is something in {name} that cannot be read")
            return 1
    deep, stop = [("node", "" if i == 0 else f"n{i}") for i in range(16)] + [("end",)] * 16, [("stop",)]
    (trees / "sixteen-deep.dtb").write_bytes(fdt.encode(deep + stop))
    want["sixteen-deep"] = model(deep + stop, [])[0], []
    sound = list(want)
    # Both are as the specification has it, and dtc reads neither: a NOP behind the root's
    # end, and an entry of the reserve table that is empty and not its last.
    odd = [(0x1000, 0), (0x2000, 0x1000)]
    (trees / "not-for-dtc.dtb").write_bytes(fdt.encode(deep + [("nop",)] + stop, odd))
    want["not-for-dtc"] = model(deep + stop, odd)[0], ["hold 2000+1000"]
    lies = refused()
    for name, (health, blob) in lies.items():
        (trees / f"{name}.dtb").write_bytes(blob)
        want[name] = f"health {health}\n", []
    rare = [f"{answer} behind {depth} buses" for depth in range(4) for answer in ("ok", "bad", "none")
            if tally[depth, answer] < (10 if answer == "none" or depth == 0 else 100)]
    rare += [word for word in ("bank", "away", "keep", "hold", "initrd", "initrd bad", "stdout", "stdout bad", "line", "clock", "mailbox", "timer", "cpus", "cpu") if words[word] < 5]
    rare += [word for word in ("reach a piece", "reach bad", "reach none") if words[word] < 40]
    rare += [" ".join(kind) for kind in (("whole", "PCI"), ("cut", "PCI"), ("whole", "a bus"), ("cut", "a bus")) if CUT[kind] < 5]
    rare += [word for word in ("lines edge", "lines level", "lines disputed", "lines unreadable", "intx", "window") if words[word] < 20]
    if rare:
        print(f"FAIL: the random trees hardly ask for: {rare}: {dict(tally)} {dict(words)}")
        return 1

    # Each line that any of the trees names is asked of all of them, and some that none does.
    named = {int(line.split()[1]) for text, _ in want.values() for line in text.splitlines() if line.startswith("trigger ") and line != "trigger unreadable"}
    asked = [str(intid) for intid in sorted(named | {0, 27, 31, 32, 34, 1019, 1020, 1052, 4294967295})]

    # In parts, those written by hand first: a planted fault needs one that is red.
    parts = [list(want)[at:at + 48] for at in range(0, len(want), 48)]

    def part(exe: pathlib.Path, work: pathlib.Path, n: int) -> list[tuple[str, str]]:
        """Each of its trees, and what is wrong with the answer."""
        said = []
        codes = hostc.answers(exe, asked + KINDS, [f"{4 if name == 'MISPLACED' else 0} {trees / name}.dtb {work / name}.text" for name in parts[n]], work / f"stderr-{n}")
        for name, code in zip(parts[n], codes):
            text, lines = want[name]
            why = f"the program ends with {code}" if code else ""
            if not why:
                got = (work / f"{name}.text").read_text(errors="replace")
                missing = [line for line in lines if line not in got.splitlines()]
                if missing:
                    why = f"not said: {missing[0]}"
                elif got != text:
                    pairs = [(g, w) for g, w in zip(got.splitlines() + ["(end)"], text.splitlines() + ["(end)"]) if g != w]
                    why = f"it says {pairs[0][0]!r}, the model {pairs[0][1]!r}"
            said.append((name, why))
        return said

    def check(exe: pathlib.Path, work: pathlib.Path, say, side_by_side: int = 1) -> int:
        """With one at a time it ends behind the first part that has a red one."""
        work.mkdir()
        bad = 0
        with concurrent.futures.ThreadPoolExecutor(side_by_side) as pool:
            for said in (pool.map if side_by_side > 1 else map)(lambda n: part(exe, work, n), range(len(parts))):
                for name, why in said:
                    bad += bool(why)
                    say(f"{'FAIL' if why else 'ok  '} {name}{': ' + why if why else ''}")
                if bad and side_by_side == 1:
                    break
        return bad

    if check(hostc.build(PROGRAM, SRC, logs / "board-tree", *hostc.SANE), logs / "true", print, 4):
        print("FAIL")
        return 1
    if mutants:
        if not fdt.dtc_agrees([trees / f"{n}.dtb" for n in sound]) or hostc.unseen(PROGRAM, SRC, FAULTS, logs, check):
            print("FAIL")
            return 1
    print(f"PASS: {len(want) - len(lies)} trees with {sum(tally.values())} random registers, {len(lies)} refused ones"
          + (f", {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
