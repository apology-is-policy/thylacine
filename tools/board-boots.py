#!/usr/bin/env python3
"""The entry of the kernel, its console and its CPUs on boards that QEMU's `virt` is not.

usage: tools/board-boots.py --logs DIR [--jobs N] [--only NAME...] [--pi] [--list]
                                [--no-generator] [--seconds N] [--went REGEX] [--ends REASON] [--stop N]

Each case is one short boot of build/kernel under tools/run-vm.sh. QEMU writes down the
device tree it would hand over, the case changes it, and the first CPU is started by way
of the debugger's port: its x0 and its pc are the case's own, as a board's loader would
have set them. So a tree can lie anywhere, or nowhere, and the image too.

The names that begin with pi4 are QEMU's Raspberry Pi 4 (QEMU 9 or later, and dtc), whose
GIC-400, PL011, spin tables and EL2 are at the places they have on the uConsole's board.
They get that board's own tree (tools/host-tests/dtb/uconsole-cm4.dts), with less memory
behind it and with seeds. They are left out unless named or asked for with --pi. Only from
QEMU 11.2 on do they have the random number generator that such a board is seeded from. With
an older one say --no-generator: their tree is without it then, and the boot has to stop.

Some of these boards have no console that the kernel may use. Then nothing at all may come
out of the serial port, and what it prints is read from its memory (struct uart_kept,
arch/arm64/uart.h). Where there is one, that memory has the end of what the console got.

It is quickest with a kernel that has no tests in it and no file system beside it; such a
boot ends where the first program is missing. For the whole suite on one of the boards,
--seconds gives it the time and --went says how a good boot ends. A kernel built with
THYLACINE_FAULT_TEST=machine_off or machine_reboot asks for the end of the machine: --ends
guest-shutdown or guest-reset is what QEMU has to say of it then. One built with el2_trap ends
at EL2 on a board that is entered there: --stop 5.

A Raspberry Pi 4 can show what it prints on a monitor. QEMU's firmware does not answer all
that a board's does, so those cases want a kernel built with THYLACINE_FAULT_TEST=
screen_of_qemu, which makes a board's answers of them, and --screen. Their picture is read back as text.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import json
import os
import pathlib
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

import fdt
import hostc
import logpicture

ROOT = hostc.ROOT
RAM = 0x40000000
RAM_MIB = 2048
IMAGE = RAM + 0x80000                   # where QEMU loads the kernel
OTHER = 0x50080000                      # a second copy, in its 2 MiB as it has to be
TREE = 0xBFC00000                       # near the end of RAM, away from what QEMU loads
PI_IMAGE = 0x80000
PI_TREE = 0x2E000000
KEPT = struct.Struct("<8sIIQ16384s")
ENDS = re.compile(r"^EXTINCTION: .*|^Thylacine boot OK", re.M)
OFF = re.compile(ENDS.pattern + "|^power: (?:switching off|restarting)$", re.M)     # the kernel's own tests print it too
WENT = r"EXTINCTION: joey: bin/joey not found|Thylacine boot OK"


# A tree is changed as the list of its tokens.

def place(tokens: list[tuple], path: str) -> int:
    """The index behind the token that opens the node."""
    at, want = 1, [step for step in path.split("/") if step]
    depth = 0
    while want:
        kind, *rest = tokens[at]
        if kind == "node":
            if depth == 0 and rest[0] == want[0]:
                want.pop(0)
            else:
                depth += 1
        elif kind == "end":
            if depth == 0:
                raise KeyError(path)
            depth -= 1
        at += 1
    return at


def prop(tokens: list[tuple], path: str, name: str, value: bytes | None) -> None:
    """The property has this value, or is not there."""
    at = place(tokens, path)
    while tokens[at][0] == "prop":
        if tokens[at][1] == name:
            del tokens[at]
        else:
            at += 1
    if value is not None:
        tokens.insert(at, ("prop", name, value))


def node(tokens: list[tuple], path: str, name: str, *props: tuple[str, bytes]) -> None:
    """A new node, behind the ones that the node at `path` has."""
    at, depth = place(tokens, path), 0
    while depth or tokens[at][0] != "end":
        depth += {"node": 1, "end": -1}.get(tokens[at][0], 0)
        at += 1
    tokens[at:at] = [("node", name), *(("prop", *p) for p in props), ("end",)]


def gone(tokens: list[tuple], path: str) -> None:
    at = place(tokens, path)
    end, depth = at, 1
    while depth:
        depth += {"node": 1, "end": -1}.get(tokens[end][0], 0)
        end += 1
    del tokens[at - 1:end]


def cells(*pairs: int) -> bytes:
    return struct.pack(f">{len(pairs)}Q", *pairs)


UART = "pl011@9000000"
CLOCK = "pl031@9010000"
GIC = "intc@8000000"
NOWHERE = 0xFFFFFFFFFFFFF800     # with what is behind it, past the last address there is
MEMORY = "memory@40000000"


OTHER_WIRE = {"serial": "aux", "aux": "serial"}


class Case:
    """A board: what is changed in its tree, how it is entered, and what must come of it."""

    def __init__(self, change=None, *, says: list[str | re.Pattern], silent=False, reserve=(), entry=IMAGE, tree=TREE,
                 x0: int | None = None, cut: int | None = None, stop=0, pi=False, wire="serial", words=(), el2=False,
                 gic=3, never: list[str] | tuple = (), stay=(), screen=False, shows=""):
        self.screen, self.shows = screen, shows # for --screen; what the log on the monitor has: `before` the last words alone; or `all`, where a painter can go on behind them, and `first` where these begin at the first of two banners
        self.el2 = el2                          # QEMU's own board entered at EL2, with the tree of the one that is not
        self.gic = 0 if pi else gic             # which interrupt controller QEMU's own board has
        self.never, self.stay = never, stay     # how no line begins; which of the words are there at the end
        self.change, self.says, self.silent, self.reserve = change, says, silent, list(reserve)
        self.entry, self.tree, self.x0, self.cut, self.stop = entry, tree, tree if x0 is None else x0, cut, stop
        self.pi, self.words = pi, words         # words: (address, value) that lie in memory at the start
        self.wire = wire                        # of a Raspberry Pi: the port that is its console

    def blob(self, base: bytes, generator: bool) -> bytes:
        tokens, reserve = fdt.decode(base)
        if self.pi and not generator:
            gone(tokens, RNG)
        if self.change:
            self.change(tokens)
        blob = fdt.encode(tokens, reserve + self.reserve)
        if self.cut:                    # its header alone says that it is longer
            if self.cut >= len(blob):
                sys.exit(f"FAIL: a tree of {len(blob)} bytes cannot be cut to {self.cut}")
            blob = blob[:self.cut]
        return blob


def stdout(path: bytes | None):
    return lambda t: prop(t, "chosen", "stdout-path", path and path + b"\0")


def off(t: list[tuple]) -> None:
    prop(t, UART, "status", b"disabled\0")


def speed(t: list[tuple]) -> None:
    """By an alias, which not every QEMU's tree has."""
    if ("node", "aliases") not in t:
        node(t, "", "aliases")
    prop(t, "aliases", "serial0", b"/" + UART.encode() + b"\0")
    prop(t, "chosen", "stdout-path", b"serial0:115200n8\0")


def aux(at: int, block: bool = True):
    """The uConsole's: the alias leads to an AUX UART, and a PL011 is on beside it. The page
    at `at` is another device's in truth, which has 0 where the block has its switch."""
    def change(t: list[tuple]) -> None:
        speed(t)
        node(t, "", f"serial@{at + 0x40:x}", ("compatible", b"brcm,bcm2835-aux-uart\0"), ("reg", cells(at + 0x40, 0x40)),
             *([("clocks", struct.pack(">2I", 0x99, 0))] if block else []))
        if block:
            node(t, "", f"aux@{at:x}", ("compatible", b"brcm,bcm2835-aux\0"), ("reg", cells(at, 8)),
                 ("#clock-cells", struct.pack(">I", 1)), ("phandle", struct.pack(">I", 0x99)))
        prop(t, "aliases", "serial0", f"/serial@{at + 0x40:x}".encode() + b"\0")
    return change


def two_clocks(t: list[tuple]) -> None:
    prop(t, CLOCK, "interrupts", None)
    node(t, "", "pl031@9050000", ("compatible", b"arm,pl031\0arm,primecell\0"), ("reg", cells(0x9050000, 0x1000)),
         ("interrupts", struct.pack(">3I", 0, 2, 4)))


def console_without_a_line(t: list[tuple]) -> None:
    prop(t, UART, "interrupts", None)
    node(t, "", "two-minds", ("interrupts", struct.pack(">6I", 0, 200, 1, 0, 200, 4)))


def frames(*areas: int):
    """What the interrupt controller's node says of its registers."""
    return lambda t: prop(t, GIC, "reg", cells(*areas))


def cpu(n: int, **props: bytes):
    """What the node of one CPU says: `enable_method` is its enable-method, and so on."""
    def change(t: list[tuple]) -> None:
        for name, value in props.items():
            prop(t, f"cpus/cpu@{n}", name.replace("_", "-"), value)
    return change


def spinning(at: int):
    return cpu(2, enable_method=b"spin-table\0", cpu_release_addr=cells(at))


def two_for_one_word(t: list[tuple]) -> None:
    """One of them is off, and waits there all the same."""
    spinning(RAM + 0x20000000)(t)
    cpu(3, status=b"disabled\0", cpu_release_addr=cells(RAM + 0x20000000))(t)


def cpus_turned_round(t: list[tuple]) -> None:
    for n in range(4):
        cpu(n, reg=struct.pack(">I", 3 - n))(t)


def another_uart(t: list[tuple]) -> None:
    node(t, "", "serial@9050000", ("compatible", b"arm,pl011\0arm,primecell\0"), ("reg", cells(NOWHERE, 0x1000)))


ITS = f"{GIC}/its@8080000"
FRAME = f"{GIC}/v2m@8020000"        # of a GICv2, whose messages are shared lines
SLOT = "virtio_mmio@a000000"
ROOT_COMPLEX = "pcie@10000000"
HOLE = 0x60000000                   # memory that nobody uses, and that firmware keeps, in some cases


def lines_of_messages(first: int, count: int, at: int = 0x8020000):
    def change(t: list[tuple]) -> None:
        prop(t, FRAME, "arm,msi-base-spi", struct.pack(">I", first))
        prop(t, FRAME, "arm,msi-num-spis", struct.pack(">I", count))
        prop(t, FRAME, "reg", cells(at, 0x1000))
    return change


RNG = "soc/rng@7e104000"


def pi4(console: bytes | None = None, words: bytes = b"", more=None):
    def change(t: list[tuple]) -> None:
        """The second bank ends where QEMU's memory does, there is no file system, and the words that
        tools/run-vm.sh gives a machine with more than one CPU are there."""
        prop(t, "chosen", "bootargs", b"thylacine.smp" + words + b"\0")
        prop(t, "memory@0", "reg", struct.pack(">6I", 0, 0, 0x3B400000, 0, 0x40000000, 0x40000000))
        prop(t, "chosen", "linux,initrd-start", None)
        prop(t, "chosen", "linux,initrd-end", None)
        prop(t, "chosen", "rng-seed", os.urandom(64))
        prop(t, "chosen", "kaslr-seed", os.urandom(8))
        if console:
            prop(t, "chosen", "stdout-path", console + b"\0")
        if more:
            more(t)
    return change


def reached(start: int, size: int, cut: int = 0):
    """A bus whose devices reach this much of the CPU's addresses."""
    def change(t: list[tuple]) -> None:
        window = struct.pack(">IQI", 0xC0000000, start, size)
        node(t, "", "soc", ("#address-cells", struct.pack(">I", 1)), ("#size-cells", struct.pack(">I", 1)), ("dma-ranges", window[:len(window) - cut]))
    return change


def none(t: list[tuple]) -> None:
    gone(t, UART)
    prop(t, "chosen", "stdout-path", None)


def board(t: list[tuple]) -> None:
    """The uConsole's kind of memory: two banks, a page that a CPU must not even read ahead
    in, in the middle of 2 MiB, and one that is firmware's and mapped."""
    prop(t, MEMORY, "reg", cells(RAM, 0x3B400000, 0x80000000, 0x3C000000 + 0x3000))
    node(t, "", "reserved-memory", ("#address-cells", struct.pack(">I", 2)), ("#size-cells", struct.pack(">I", 2)), ("ranges", b""))
    node(t, "reserved-memory", "nvram@4def3000", ("reg", cells(0x4DEF3000, 0x1000)), ("no-map", b""))
    node(t, "reserved-memory", "log@90100000", ("reg", cells(0x90100000, 0x23000)))


UNPLACED = "EXTINCTION: gic_init: the device tree does not place all of the interrupt controller's registers"
FOREIGN = "EXTINCTION: redist_init_cpu: the redistributor at this CPU's place is not its own"
UNFIT = re.compile("EXTINCTION: gic_init: the GICv[23] distributor's registers cannot be used")
# A Raspberry Pi 4 takes its strong random bytes from here alone.
GENERATOR = "  random: BCM2711 generator reseed "
ALL_FOUR = re.compile(r"  smp:  4/4 cpus online \(boot \+ 3 secondaries via PSCI (HVC|SMC)\)$")
SPUN = "  smp:  4/4 cpus online (boot + 3 secondaries via spin tables)"
WATCHDOG = "  power: no PSCI; the BCM2835's watchdog ends this machine"
UNSTARTED = "EXTINCTION: smp: the device tree's CPUs cannot all be started"
UNSEEDED = "EXTINCTION: CSPRNG unseeded"
SHOWN = "  screen: what is printed is on the monitor too: a picture at 0x000000003c100000, 2560 bytes a line; "


def screen(word: bytes = b"firmware", more=None, screen: bool = True, **case) -> Case:
    """A Raspberry Pi 4 whose card says this behind thylacine.log-screen=."""
    return Case(pi4(b"/soc/serial@7e201000", b" thylacine.log-screen=" + word, more), pi=True, entry=PI_IMAGE, tree=PI_TREE, screen=screen,
                never=() if "shows" in case else ("  screen: what", "  kobj_mmio: reserved the display"), **case)


NO_CONSOLE = "  uart: none: {}; what is printed stays in memory"
CASES = {
    "as_it_is": Case(says=["  uart: 0xffff8", "  uart: as firmware left it: PL011 control ", "  dtb:  0x00000000bfc00000 (parsed)",
                           re.compile(r"  timer: \d+ kHz freq, 1000 Hz tick \(virtual timer, INTID 27\)$"), "  virtio: 32 MMIO slots probed", ALL_FOUR, WENT]),
    "console_not_named": Case(stdout(None), says=["  uart: 0xffff8", WENT]),
    "console_with_a_speed": Case(speed, says=["  uart: 0xffff8", WENT]),
    # Nothing may come out, though a PL011 is there.
    "no_console": Case(none, silent=True, says=[NO_CONSOLE.format("the device tree names none"), WENT]),
    "console_off": Case(off, silent=True, says=[NO_CONSOLE.format("the one that the device tree names is not on"), WENT]),
    "console_nowhere": Case(stdout(b"/none"), silent=True, says=[NO_CONSOLE.format("the device tree names one that is not there"), WENT]),
    "console_unknown": Case(stdout(b"/pl031@9010000"), silent=True, says=[NO_CONSOLE.format("no driver for the one that the device tree names"), WENT]),
    "aux_uart_without_a_switch": Case(aux(0x9050000, block=False), silent=True, says=[NO_CONSOLE.format("its registers cannot be used"),
                                      "  cons:  no input: there is no console", WENT]),
    "aux_uart_is_off": Case(aux(0x9030000), silent=True, says=[NO_CONSOLE.format("firmware left the one that the device tree names switched off"),
                            "  cons:  no input: there is no console", WENT]),
    "console_over_memory": Case(lambda t: prop(t, UART, "reg", cells(0x60000000, 0x1000)), silent=True,
                                says=[NO_CONSOLE.format("its registers lie over memory"), WENT]),
    # A console that prints and cannot receive, and a machine that does not know the time. The first has
    # a line besides that is an edge and a level, for the kernel's own tests to ask for.
    "console_without_a_line": Case(console_without_a_line,
                                   says=["  cons:  no input: the console has no interrupt that we can take", WENT]),
    "console_on_a_private_line": Case(lambda t: prop(t, UART, "interrupts", struct.pack(">3I", 1, 1, 4)),
                                      says=["  cons:  no input: the console has no interrupt that we can take", WENT]),
    "no_clock": Case(lambda t: gone(t, CLOCK), says=["  clock: no clock chip to compare it with", WENT]),
    "clock_over_memory": Case(lambda t: prop(t, CLOCK, "reg", cells(0x60000000, 0x1000)),
                              says=["  clock: no clock chip to compare it with", WENT]),
    # The registers of one chip never go with the line of another, and a line has one owner.
    "second_clock_has_the_line": Case(two_clocks, says=["  clock: compared with the clock chip once a minute (no alarm)", WENT]),
    "one_line_for_two": Case(lambda t: prop(t, UART, "interrupts", struct.pack(">3I", 0, 2, 4)),
                             says=["  cons:  UART RX live (INTID 34)", "  clock: compared with the clock chip once a minute (no alarm)", WENT]),
    "clock_at_an_odd_place": Case(lambda t: prop(t, CLOCK, "reg", cells(0x9010002, 0x1000)),
                                  says=["  clock: no clock chip to compare it with", WENT]),
    # Registers that cannot be placed. Those of the interrupt controller stop the boot, whoever
    # would use them, for no driver could be kept from them.
    "another_uart_is_nowhere": Case(another_uart, says=["  mmio: not held, for the device tree does not place them: registers of arm,pl011", WENT]),
    "a_frame_is_nowhere": Case(frames(0x8000000, 0x10000, 0x80A0000, 0xF60000, NOWHERE, 0x1000), says=[UNPLACED]),
    "one_frame_alone": Case(frames(0x8000000, 0x10000), says=[UNPLACED]),
    "a_frame_too_short": Case(frames(0x8000000, 4, 0x80A0000, 0xF60000), says=[UNFIT]),
    "a_frame_at_an_odd_place": Case(frames(0x8000200, 0x10000, 0x80A0000, 0xF60000), says=[UNFIT]),
    "a_frame_of_another_cpu": Case(frames(0x8000000, 0x10000, 0x80C0000, 0xF40000), says=[FOREIGN]),
    # Of a GICv4 each has two frames more, so that the second CPU's lie where the third's are looked for.
    "frames_of_a_gicv4": Case(gic=4, el2=True, says=[FOREIGN]),
    # Interrupts that come as messages. Their lines are never the kernel's own, and their
    # controllers are out of a driver's reach though the tree says less of them than it has to.
    "gicv2": Case(gic=2, says=["  gic:  v2 dist PA=0x0000000008000000", "gic-msi: v2m first=80 count=64", "  cons:  UART RX live (INTID 33)",
                               "  clock: compared with the clock chip once a minute (its alarm is INTID 34)", ALL_FOUR, WENT]),
    "messages_on_the_consoles_line": Case(lines_of_messages(33, 1), gic=2, says=["  cons:  UART RX live (INTID 33)", WENT], never=["gic-msi: v2m"]),
    "messages_on_a_devices_lines": Case(lines_of_messages(48, 64), gic=2, says=["gic-msi: no messages from the frame of the lines from 48 on: line 48 is somebody else's", WENT],
                                        never=["gic-msi: v2m"]),
    "messages_on_the_clocks_line": Case(lines_of_messages(34, 1), gic=2, says=["  clock: compared with the clock chip once a minute (its alarm is INTID 34)", WENT],
                                        never=["gic-msi: v2m"]),
    "its_says_too_little": Case(lambda t: prop(t, ITS, "#msi-cells", None), says=["  kobj_mmio: reserved kernel range arm,gic-v3-its PA=0x0000000008080000 ", WENT]),
    # Registers that the tree puts over memory are nobody's, and the memory stays as it is.
    "messages_over_memory": Case(lines_of_messages(100, 8, HOLE), gic=2, says=[ALL_FOUR, WENT], never=["gic-msi: v2m"]),
    "its_over_memory": Case(lambda t: prop(t, ITS, "reg", cells(HOLE, 0x20000)), reserve=[(HOLE, 0x20000)], words=[(HOLE, 0x1122334455667788)], stay=[HOLE],
                            says=["gic-msi: ITS unavailable devices=0", WENT]),
    "pci_over_memory": Case(lambda t: prop(t, ROOT_COMPLEX, "reg", cells(0x50000000, 0x10000000)),
                            says=["  virtio_pci: the PCIe root complex's registers cannot be used (skip)", WENT]),
    "virtio_over_memory": Case(lambda t: prop(t, SLOT, "reg", cells(HOLE + 0x200, 0x200)), reserve=[(HOLE, 0x1000)], words=[(HOLE + 0x200, 0x274726976)],
                               says=["  virtio: 31 MMIO slots probed", WENT]),
    # The CPUs. Their numbers count and not their order, and all of them are started or none.
    "cpus_turned_round": Case(cpus_turned_round, says=[ALL_FOUR, WENT]),
    "a_cpu_is_off": Case(cpu(3, status=b"disabled\0"), says=["  smp:  3/3 cpus online", WENT]),
    "a_cpu_out_of_line": Case(cpu(3, reg=struct.pack(">I", 5)), says=["  smp: cpu 3 cannot be started: the CPUs are not numbered from 0 on", UNSTARTED]),
    "a_cpu_of_another_kind": Case(cpu(2, enable_method=b"other\0"), says=["  smp: cpu 2 cannot be started: nobody knows how to start it", UNSTARTED]),
    "a_cpu_waits_nowhere": Case(spinning(0x9050000), says=["  smp: cpu 2 cannot be started: the word that it waits for is in no memory of ours", UNSTARTED]),
    "a_cpu_let_go_before": Case(spinning(RAM + 0x20000000), words=[(RAM + 0x20000000, 0x80000)], says=["  smp: cpu 2 cannot be started: the word that it waits for is taken", UNSTARTED]),
    "two_for_one_word": Case(two_for_one_word, says=["  smp: cpu 2 cannot be started: another one waits for the same word", UNSTARTED]),
    "no_cpu_is_on": Case(lambda t: [cpu(n, status=b"disabled\0")(t) for n in range(4)], says=["  smp: CPUs that are on in the device tree: 0", "EXTINCTION: smp: the device tree has no CPU that is on"]),
    "a_cpu_does_not_come": Case(spinning(RAM + 0x20000000), says=["  smp: cpu 2 did not leave its spin table (stage 0", "EXTINCTION: smp: secondary bring-up incomplete"]),
    # A tree that counts on a hypervisor, which we were ourselves until we left EL2.
    "psci_by_hvc_from_el2": Case(el2=True, says=["  el-entry: EL2 -> EL1", "  psci:  not used: the device tree asks for HVC, and nobody is at EL2 since we left it",
                                                 "  smp: cpu 1 cannot be started: it is PSCI's to start, and there is no PSCI", UNSTARTED]),
    # Other places.
    "tree_below_image": Case(tree=RAM + 0x10000, says=["  dtb:  0x0000000040010000 (parsed)", WENT]),
    "image_elsewhere": Case(entry=OTHER, says=["  uart: 0xffff8", WENT]),
    "devices_reach_a_part": Case(reached(RAM, 0x40000000), says=[re.compile(r"  ram:  64 MiB at 0x0000000040[0-9a-f]{6} are for the buffers of devices$"), ALL_FOUR, WENT]),
    "devices_reach_the_end": Case(reached(RAM + 0x70000000, 0x8000000), says=["  ram:  64 MiB at 0x00000000b0000000 are for the buffers of devices", WENT]),
    "devices_reach_too_little": Case(reached(RAM + 0x70000000, 0x3FFF000), says=["  ram:  no room for the buffers of devices where all of them reach: no driver gets one", WENT]),
    "devices_reach_who_knows_what": Case(reached(RAM, 0x40000000, cut=4), says=["  ram:  the device tree contradicts itself about what devices reach: no driver gets a buffer", WENT]),
    "board": Case(board, entry=OTHER, tree=0xA0000000, reserve=[(RAM, 0x1000)], says=["  uart: 0xffff8", WENT]),
    # What is refused, and by whom.
    "no_tree": Case(x0=0, silent=True, says=["EXTINCTION: the device tree cannot be read, for the reason 0x0000000000000001"]),
    "crooked_tree": Case(x0=TREE + 4, silent=True, says=["EXTINCTION: the device tree cannot be read, for the reason 0x0000000000000002"]),
    "not_a_tree": Case(x0=TREE + 8, silent=True, says=["EXTINCTION: the device tree cannot be read, for the reason 0x0000000000000003"]),
    "image_is_reserved": Case(reserve=[(IMAGE + 0x1000, 0x1000)],
                              says=["  mem:  the kernel lies over memory that firmware keeps (0x0000000040080000 + ", "EXTINCTION: this board's memory cannot be laid out"]),
    "memory_is_nonsense": Case(lambda t: prop(t, MEMORY, "reg", cells(RAM, 0x80000000)[:12]), silent=True,
                               says=["  mem:  a bank of memory contradicts itself in the device tree", "EXTINCTION: this board's memory cannot be laid out"]),
    # Before the first line of C, with a number alone. (3 and 4, an entry at EL3 and a CPU whose EL2 is a
    # host's for good, are on no machine that this can start.)
    "image_misplaced": Case(entry=0x50200000, silent=True, says=[], stop=1),
    "tree_in_image": Case(x0=IMAGE + 0x4000, silent=True, says=[], stop=2),
    "tree_into_image": Case(tree=IMAGE - 0x1000, cut=0x1000, silent=True, says=[], stop=2),
    # The Raspberry Pi 4. As the uConsole's stock firmware has it, its console is the AUX UART.
    "pi4": Case(pi4(b"/soc/serial@7e201000"), pi=True, entry=PI_IMAGE, tree=PI_TREE,
                says=["  el-entry: EL2 -> EL1", "  bank: 0x0000000040000000 to 0x0000000080000000", "  uart: 0xffff8",
                      "  uart: as firmware left it: PL011 control ", "  kobj_mmio: reserved kernel range brcm,bcm2836-l1-intc PA=0x00000000ff800000 ",
                      "  gic:  v2 dist PA=0x00000000ff841000", GENERATOR, SPUN, WATCHDOG, WENT], never=("  screen:",)),
    "pi4_screen_misspelt": screen(b"hdmi", says=["  screen: off: thylacine.log-screen is there more than once, or is not firmware", WENT], screen=False),
    "pi4_screen_of_no_board": screen(says=["  screen: no picture: the firmware does not know a question", WENT], screen=False),
    # A kernel for these alone.
    "pi4_screen": screen(says=[SHOWN, "  kobj_mmio: reserved kernel range the monitor's picture PA=0x000000003c100000 ",
                               re.compile(r"  kobj_mmio: reserved the display's registers, ranges: 37$"), SPUN, WENT], shows="all"),
    "pi4_screen_stops_early": screen(more=cpu(2, enable_method=b"by-hand\0"), says=[SHOWN, UNSTARTED], shows="before"),
    # The other ends: a fault, with the registers left out of its last words; one more behind its banner, which stands below it;
    # and one too many, told by whoever comes last.
    "pi4_screen_fault": screen(b"firmware thylacine.test-firmware=fault", says=[SHOWN, "EXTINCTION: unhandled kernel translation fault 0xffff999900000000", "HALLS:  x0 "], shows="all"),
    "pi4_screen_fault_again": screen(b"firmware thylacine.test-firmware=fault-again",
                                     says=[SHOWN, "EXTINCTION: unhandled kernel translation fault 0xffff999900000000", "EXTINCTION: (recursive on cpu 0; halls dump suppressed) "], shows="first"),
    "pi4_screen_runaway": screen(b"firmware thylacine.test-firmware=runaway",
                                 says=[SHOWN, "EXTINCTION: recursive kernel fault (handler re-entered) 0xdead000000000000", "EXTINCTION: el1-sync recursion, cpu 0 "], shows="all"),
    "pi4_screen_lost": screen(b"firmware thylacine.test-firmware=lost",
                              says=["  screen: no picture: the firmware does not answer", "  screen: the firmware may still answer, so nobody asks it again: this start has no card",
                                    "  kobj_mmio: reserved kernel range the firmware's mailbox PA=0x00000000fe00b880 ", SPUN, WENT]),
    "pi4_screen_unknown": screen(b"firmware thylacine.test-firmware=unknown",
                                 says=["  screen: no picture: no good answer to the question for a picture",
                                       "EXTINCTION: the monitor may be showing memory of ours: the firmware does not say what became of a picture"]),
    "pi4_screen_refused": screen(b"firmware thylacine.test-firmware=refused", says=["  screen: no picture: another form", SPUN, WENT]),
    "pi4_as_the_uconsole": Case(pi4(), pi=True, entry=PI_IMAGE, tree=PI_TREE, wire="aux",
                                says=["  uart: 0xffff8", re.compile(r"  uart: as firmware left it: AUX UART control 0x[0-9a-f]{16}, line 0x[0-9a-f]{16}, divisor \d+$"),
                                      "  gic:  v2 dist PA=0x00000000ff841000", GENERATOR, SPUN, WATCHDOG,
                                      "  cons:  UART RX live (INTID 125); console_mgr kthread up",
                                      "  cons:  this wire knows no break: no secure attention from it", WENT]),
}


class Lines:
    """A connection to one of QEMU's sockets, which it has made or is about to."""

    def __init__(self, path: pathlib.Path, until: float):
        self.s, self.got, self.all = socket.socket(socket.AF_UNIX), b"", b""
        self.s.settimeout(20)
        while True:
            try:
                self.s.connect(str(path))
                return
            except OSError:
                if time.time() > until:
                    raise
                time.sleep(0.05)

    def until(self, pattern: bytes) -> re.Match:
        while not (m := re.search(pattern, self.got, re.S)):
            more = self.s.recv(65536)
            if not more:
                raise OSError("QEMU closed the connection")
            self.got += more
            self.all += more
        self.got = self.got[m.end():]
        return m


class Debugger(Lines):
    def ask(self, text: str) -> None:
        self.s.sendall(f"${text}#{sum(text.encode()) & 0xff:02x}".encode())
        answer = self.until(rb"\$([^#]*)#..")[1]
        self.s.sendall(b"+")
        if answer != b"OK":
            raise OSError(f"the debugger's port answers {answer!r} to {text}")

    def start(self, x0: int, pc: int) -> None:
        self.ask(f"P0={x0.to_bytes(8, 'little').hex()}")
        self.ask(f"P20={pc.to_bytes(8, 'little').hex()}")
        self.ask("D")


class Monitor(Lines):
    def ask(self, what: str, **arguments) -> None:
        self.s.sendall(json.dumps({"execute": what, "arguments": arguments}).encode() + b"\n")
        m = self.until(rb'\{"(return|error)": .*?\}\r?\n')
        if m[1] == b"error":
            raise OSError(f"{what}: {m[0].decode()}")

    def memory(self, at: int, size: int, to: pathlib.Path) -> bytes:
        to.unlink(missing_ok=True)
        self.ask("pmemsave", val=at, size=size, filename=str(to))
        return to.read_bytes()


def symbols() -> dict[str, int]:
    """Where in the image they are."""
    elf = ROOT / "build/kernel/thylacine.elf"
    nm = shutil.which("llvm-nm", path=f"{pathlib.Path(hostc.compiler()).parent}:{os.environ['PATH']}") or "llvm-nm"
    at: dict[str, list[int]] = {"_kernel_start": [], "g_kept": [], "_boot_stop": []}
    for line in subprocess.run([nm, str(elf)], text=True, capture_output=True, check=True).stdout.splitlines():
        value, _, name = line.split()[-3:] if len(line.split()) >= 3 else ("0", "", "")
        if name in at:
            at[name].append(int(value, 16))
    if any(len(v) != 1 for v in at.values()):
        sys.exit(f"FAIL: these are not in {elf} once: {[k for k, v in at.items() if len(v) != 1]}")
    return {name: v[0] - at["_kernel_start"][0] for name, v in at.items()}


def guest(work: pathlib.Path, sockets: pathlib.Path, *more: str, gic: int, el2: bool = False) -> subprocess.Popen:
    env = dict(os.environ, **({"THYLACINE_EL2": "1"} if el2 else {}), THYLACINE_GIC=str(gic), THYLACINE_ACCEL="tcg", THYLACINE_NO_SHARE="1", THYLACINE_MEM_MIB=str(RAM_MIB),
               THYLACINE_SERIAL=f"file:{work / 'serial'}", THYLACINE_QMP_SOCK=str(sockets / "q"), THYLACINE_QMP_SOCK2=str(sockets / "r"))
    with (work / "qemu").open("wb") as log:
        return subprocess.Popen([str(ROOT / "tools/run-vm.sh"), "--", *more], cwd=ROOT, env=env,
                                stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)


def pi_guest(work: pathlib.Path, sockets: pathlib.Path, *more: str) -> subprocess.Popen:
    command = [os.environ.get("THYLACINE_QEMU", "qemu-system-aarch64"), "-M", "raspi4b", "-kernel", str(ROOT / "build/kernel/thylacine.bin"),
               "-display", "none", "-monitor", "none", "-qmp", f"unix:{sockets / 'q'},server=on,wait=off",
               "-serial", f"file:{work / 'serial'}", "-serial", f"file:{work / 'aux'}"]
    with (work / "qemu").open("wb") as log:
        return subprocess.Popen([*command, *more], stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)


def scanned() -> bytes:
    """The tree of a real board."""
    return subprocess.run(["dtc", "-q", "-I", "dts", "-O", "dtb", str(ROOT / "tools/host-tests/dtb/uconsole-cm4.dts")],
                          capture_output=True, check=True).stdout


def dumped(work: pathlib.Path, gic: int) -> bytes:
    """The tree that QEMU makes for this guest."""
    work.mkdir()
    with tempfile.TemporaryDirectory() as sockets:
        guest(work, pathlib.Path(sockets), "-machine", f"dumpdtb={work / 'tree'}", gic=gic, el2=gic == 4).wait(60)    # which QEMU has with EL2 alone
    if not (work / "tree").is_file():
        sys.exit(f"FAIL: QEMU wrote no tree\n{(work / 'qemu').read_text(errors='replace')[-2000:]}")
    return (work / "tree").read_bytes()


class Kept:
    """What the kernel has printed. It keeps the last 16 KiB, so they are put together as the
    guest runs; the newest bytes wait, for one is counted before it is stored."""

    def __init__(self):
        self.raw, self.seen, self.wrong = b"", 0, ""

    def add(self, record: bytes, last: bool = False) -> None:
        mark, size, zero, written, text = KEPT.unpack(record)
        if not any(record):
            return
        if (mark, size, zero) != (b"THYLOG 1", len(text), 0):
            self.wrong = f"no record: {record[:24]!r}"
            return
        upto = written if last else max(self.seen, written - 64)
        start = max(self.seen, written - size, 0)
        if start > self.seen:
            self.raw += f"\n[{start - self.seen} bytes not seen]\n".encode()
        self.raw += (text + text)[start % size:][:upto - start]
        self.seen = upto

    def text(self) -> str:
        return self.raw.decode(errors="replace").replace("\r", "")


def monitor_shows(work: pathlib.Path, text: str, shows: str) -> list[str]:
    """What is wrong with the picture on the monitor, for all that was printed."""
    got = logpicture.read((work / "picture.ppm").read_bytes())
    (work / "picture.txt").write_text("\n".join(got) + "\n")
    before, banner, behind = (text.partition if shows == "first" else text.rpartition)("\nEXTINCTION: ")
    if not banner:
        return ["there are no last words to look for on the monitor"]
    log = logpicture.log(before)
    if shows != "before" and got[1:33] != log:      # its painter lives, on a CPU that does not lie still
        log = logpicture.log(text)
    want = log + logpicture.last_words(banner + behind)
    bad = [] if got[0].startswith(" Thylacine: a copy of the console. ") else [f"the monitor's label is {got[0]!r}"]
    return bad + [f"line {n} of the monitor is {g!r}, not {w!r}" for n, (g, w) in enumerate(zip(got[1:], want), 1) if g != w][:3]


def boot(name: str, base: bytes, at: dict[str, int], work: pathlib.Path, seconds: int, went: str,
         generator: bool, ends_as: str, stops: int) -> tuple[list[str], str]:
    """What is wrong with this boot, and the last line it printed."""
    case = CASES[name]
    ends = OFF if ends_as else ENDS
    work.mkdir()
    (work / "tree").write_bytes(case.blob(base, generator))
    more = ["-S", "-device", f"loader,file={work / 'tree'},addr={case.tree:#x},force-raw=on"]
    if ends_as:         # and stays to be asked
        more += ["-action", "shutdown=pause,reboot=shutdown"]
    for where, value in case.words:
        more += ["-device", f"loader,addr={where:#x},data={value:#x},data-len=8"]
    if case.entry not in (IMAGE, PI_IMAGE):
        more += ["-device", f"loader,file={ROOT / 'build/kernel/thylacine.bin'},addr={case.entry:#x},force-raw=on"]
    said, wrong, serial, quiet, ended, lost = Kept(), "", "", 0, [], []
    stop, began = 0, time.time()
    with tempfile.TemporaryDirectory() as directory:
        sockets = pathlib.Path(directory)
        more += ["-gdb", f"unix:{sockets / 'g'},server=on,wait=off"]
        vm = pi_guest(work, sockets, *more) if case.pi else guest(work, sockets, *more, el2=case.el2, gic=case.gic)
        try:
            monitor = Monitor(sockets / "q", began + 30)
            monitor.until(rb'\{"QMP": .*?\}\r?\n')
            monitor.ask("qmp_capabilities")
            Debugger(sockets / "g", began + 30).start(case.x0, case.entry)
            was = None
            while time.time() - began < seconds and quiet < 3 and not said.wrong:
                time.sleep(0.5)
                stop, = struct.unpack("<Q", monitor.memory(case.entry + at["_boot_stop"], 8, work / "stop"))
                record = monitor.memory(case.entry + at["g_kept"], KEPT.size, work / "kept")
                said.add(record)
                serial = (work / case.wire).read_text(errors="replace").replace("\r", "")
                now = (serial, record)
                quiet = quiet + 1 if stop or (ends.search(serial or said.text()) and was == now) else 0
                was = now
            said.add(record, last=True)
            wrong = said.wrong
            lost = [hex(where) for where, value in case.words if where in case.stay and monitor.memory(where, 8, work / "word") != struct.pack("<Q", value)]
            if case.shows:
                monitor.ask("screendump", filename=str(work / "picture.ppm"))
            ended = [m.decode() for m in re.findall(rb'"event": "SHUTDOWN", "data": \{[^}]*"reason": "([a-z-]+)"', monitor.all)]
        except (OSError, ValueError) as e:
            wrong = f"{e}: {(work / 'qemu').read_text(errors='replace')[-300:]}"
        finally:
            vm.kill()
            vm.wait()
    text = said.text() if case.silent else serial
    (work / "text").write_text(text)
    bad = [wrong] if wrong else []
    if stop & 0xffffffff != (case.stop or stops):       # the upper half is what the CPU says of a trap
        bad.append(f"the stop without a console is {stop:#x}, not {case.stop or stops}")
    if ends_as and ended != [ends_as]:
        bad.append(f"the machine's end is {ended or 'none'}, not {ends_as}")
    if lost:
        bad.append(f"memory was written to at {', '.join(lost)}")
    lines = text.splitlines()
    bad += [f"it says {line!r}" for line in lines if line.startswith(tuple(case.never))]
    says = case.says
    if case.pi and not generator:       # what comes before that stop, and it
        went, says = UNSEEDED, ["  random: virtio-rng reseed FAILED: no-device", *(want for want in says if want not in (SPUN, GENERATOR, WATCHDOG) and not getattr(want, "pattern", want).startswith(("  cons:", "  kobj_mmio:", "EXTINCTION: ")))]
        if GENERATOR in text:
            bad.append("it has a generator that is not there")
    for want in says:
        pattern = {WENT: went, GENERATOR: GENERATOR + "OK$"}.get(want) or (want if isinstance(want, re.Pattern) else re.escape(want))
        if not any(re.match(pattern, line) for line in lines):
            bad.append(f"it does not say {want.pattern if isinstance(want, re.Pattern) else went if want is WENT else want!r}")
    if WENT in case.says and (other := [line for line in lines if ends.match(line) and not re.match(went, line)]):
        bad.append(f"it ends otherwise: {other[0]!r}")
    if case.pi and (other := (work / OTHER_WIRE[case.wire]).read_bytes()):
        bad.append(f"{OTHER_WIRE[case.wire]}, which is not its console, has {len(other)} characters")
    if not case.says and text:
        bad.append("it printed something")
    if case.silent and serial:
        bad.append(f"the serial port has {len(serial)} characters")
    if not case.silent and not stop and quiet >= 3:
        last = Kept()
        last.add(record, last=True)
        _, cut, kept = last.text().rpartition(" bytes not seen]\n")
        if cut:         # the oldest line, and a character in it, may be so as well
            kept = kept.partition("\n")[2]
        if not kept or not serial.endswith(kept):
            bad.append(f"its memory has another end than its console: {kept[-80:]!r}")
    if case.shows and not wrong:
        bad += monitor_shows(work, text, case.shows)
    end = ends.search(text)
    return bad, f"{time.time() - began:.0f} s, " + (end[0][:100] if end else f"stop {stop}" if stop else "no end")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--logs", type=pathlib.Path, help="a new directory")
    ap.add_argument("--jobs", type=int, default=1, help="guests at a time (default 1)")
    ap.add_argument("--only", nargs="+", choices=CASES, metavar="NAME", help="these cases alone")
    ap.add_argument("--pi", action="store_true", help="those of the Raspberry Pi 4 as well")
    ap.add_argument("--screen", action="store_true", help="those with a monitor alone, for a kernel built with THYLACINE_FAULT_TEST=screen_of_qemu")
    ap.add_argument("--no-generator", action="store_true", help="the Raspberry Pi 4 is without its random number generator, as QEMU's is before 11.2")
    ap.add_argument("--seconds", type=int, default=120, help="for one boot (default 120)")
    ap.add_argument("--went", default=WENT, metavar="REGEX", help="the line that ends a good boot")
    ap.add_argument("--ends", default="", metavar="REASON", help="what QEMU has to say of the machine's end: guest-shutdown or guest-reset")
    ap.add_argument("--stop", type=int, default=0, metavar="N", help="the number that the kernel leaves in _boot_stop")
    ap.add_argument("--list", action="store_true", help="name the cases")
    args = ap.parse_args()
    if args.list:
        print("\n".join(CASES))
        return 0
    if not args.logs:
        ap.error("--logs is wanted")
    logs = args.logs.absolute()
    logs.mkdir(parents=True, exist_ok=False)
    names = args.only or [n for n, case in CASES.items() if case.screen == args.screen and (args.pi or args.screen or not case.pi)]
    if args.no_generator and (early := [n for n in names if CASES[n].shows and any(want is not WENT and str(want).startswith("EXTINCTION: ") for want in CASES[n].says)]):
        print(f"not started, for without a generator they end before what they are for: {' '.join(early)}")
        names = [n for n in names if n not in early]
    at = symbols()
    base = {gic: dumped(logs / f"base-{gic}", gic) if gic else scanned() for gic in {CASES[n].gic for n in names}}
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for name, (bad, end) in zip(names, pool.map(lambda n: boot(n, base[CASES[n].gic], at, logs / n, args.seconds, args.went, not args.no_generator, args.ends, args.stop), names)):
            print(f"{'FAIL' if bad else 'ok  '} {name}: {'; '.join(bad) + ' | ' if bad else ''}{end}", flush=True)
            failed += bool(bad)
    print(f"{'FAIL' if failed else 'PASS'}: {len(names) - failed} of {len(names)} boards")
    return bool(failed)


if __name__ == "__main__":
    sys.exit(main())
