#!/usr/bin/env python3
"""The firmware's seeds leave the device tree, and nothing else does.

The kernel computes its slide and its stack cookie from /chosen's kaslr-seed or
rng-seed, and /hw shows the tree to every program, so boot_main has lib/dtb.c turn
those properties into FDT_NOPs. This drives that code over trees of many shapes.
What must be left is not asked of lib/dtb.c alone: tools/fdt.py reads the wiped blob,
and must find the tree that was written without the seeds. The kernel's own reader
must then list what it lists for that tree, each entry by its own offset, for the
NOPs lie in front of the entry that follows.

Needs clang ($CC, or $LLVM_PREFIX's). The code runs under the address and undefined-
behaviour sanitizers. --mutants plants faults in a copy of lib/dtb.c; each must be
seen. It also needs dtc, which must say the same of every blob as tools/fdt.py.
"""
from __future__ import annotations

import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import fdt  # noqa: E402
import hostc  # noqa: E402

SRC = hostc.ROOT / "lib/dtb.c"
PROGRAM = hostc.ROOT / "tools/host-tests/dtb-seeds.c"
SECRET = "5e ed ca fe 5e ed f0 0d"
CELLS = "0x5eedcafe 0x5eedf00d"

HEAD = '/dts-v1/;\n/ { #address-cells = <2>; #size-cells = <2>; model = "m";\n'
MEM = ' memory@40000000 { device_type = "memory"; reg = <0 0x40000000 0 0x80000000>; };\n};\n'
K, R = f"kaslr-seed = <{CELLS}>;", f"rng-seed = <{CELLS} {CELLS} {CELLS} 7 8>;"
# Each: a tree with @...@ around what the wipe has to take out.
TREES = {
    "seeds_last": HEAD + f' chosen {{ stdout-path = "/uart"; bootargs = "a b"; @{R}@ @{K}@ }};\n' + MEM,
    "seeds_first": HEAD + f' chosen {{ @{K}@ @{R}@ bootargs = "a b"; stdout-path = "/uart"; }};\n' + MEM,
    "seeds_between": HEAD + f' chosen {{ stdout-path = "/uart"; @{K}@ bootargs = "a b"; @{R}@ linux,initrd-start = <1>; }};\n' + MEM,
    "node_after_seeds": HEAD + f' chosen {{ @{K}@ @{R}@ framebuffer {{ @{R}@ reg = <1>; inner {{ v = <2>; }}; }}; }};\n' + MEM,
    "odd_lengths": HEAD + f' chosen {{ @kaslr-seed = [{SECRET} 01];@ a = <1>; @rng-seed = [{SECRET} 01 02 03];@ b = <2>; }};\n' + MEM,
    "empty_seeds": HEAD + ' chosen { @kaslr-seed;@ a = <1>; @rng-seed;@ b; };\n' + MEM,
    "elsewhere": HEAD + f' @{R}@ chosen {{ a = <1>; }}; soc {{ rng {{ @{K}@ c = <3>; chosen {{ @{K}@ d; }}; }}; }};\n' + MEM,
    "like_a_seed": HEAD + f' chosen {{ kaslr-seed2 = <1>; my-rng-seed = <2>; rng-see = <3>; @{K}@ kaslr-seed-x {{ y; }}; }};\n' + MEM,
    "node_of_that_name": HEAD + f' chosen {{ @{K}@ rng-seed {{ y = <1>; }}; }};\n' + MEM,
    "none": HEAD + ' chosen { stdout-path = "/uart"; };\n' + MEM,
    "no_chosen": HEAD + MEM,
    "deep": HEAD + "".join(f" a{i} {{\n" for i in range(12)) + f" @{K}@ z = <1>; }};\n" + " };\n" * 11 + f" chosen {{ @{R}@ y; }};\n" + MEM,
    "after_a_long_one": HEAD + f' chosen {{ blob = <{"0x01020304 " * 2000}>; @{K}@ @{R}@ end; }};\n' + MEM,
}
# The same trees laid out otherwise. "nops": some already lie between the tokens.
# "late_nop": one lies behind the root's end, where dtc alone reads none.
LAYOUTS = {
    "seeds_between-nops": ("seeds_between", {"nops": True}),
    "node_after_seeds-nops": ("node_after_seeds", {"nops": True}),
    "seeds_last-late_nop": ("seeds_last", {"late_nop": True}),
    "seeds_first-strings_first": ("seeds_first", {"strings_first": True}),
    "seeds_last-gaps": ("seeds_last", {"gap": 24}),
    "seeds_last-padded": ("seeds_last", {"pad": 1 << 20}),
}
FAULTS = {
    "one_name": ('k_streq(name, "kaslr-seed") || k_streq(name, "rng-seed")', 'k_streq(name, "kaslr-seed")'),
    "copy_only": ("            *(volatile uint32_t *)(orig + at) = host_to_be32(FDT_NOP);\n", "            (void)orig;\n"),
    "value_only": ("for (u32 at = from; at <", "for (u32 at = from + FDT_PROP_HDR; at <"),
    "a_word_short": ("for (u32 at = from; at <", "for (u32 at = from; at + 4 <"),
    "a_word_long": ("for (u32 at = from; at <", "for (u32 at = from; at <="),
    "first_only": ("if (tok != FDT_PROP || !is_seed_name(name)) continue;", "static bool once; if (once || tok != FDT_PROP || !is_seed_name(name)) continue; once = true;"),
    "file_from_its_nops": ("(u32)(propdata - base) - FDT_PROP_HDR;", "*cursor ? *cursor : (u32)(propdata - base) - FDT_PROP_HDR;"),
    "node_from_its_nops": ("u32 child_off = ", "u32 child_off = *cursor ? *cursor : "),
    "not_so_deep": ("if (tok != FDT_PROP || !is_seed_name(name)) continue;", "if (w.depth > 6 || tok != FDT_PROP || !is_seed_name(name)) continue;"),
    "parent_from_its_nops": ("        uint32_t tok = walker_next(&w, &name, NULL, NULL, NULL);\n        if (tok == FDT_END) break;\n        if (tok != FDT_BEGIN_NODE) continue;\n\n        int d", "        const uint8_t *was = w.cur;\n        uint32_t tok = walker_next(&w, &name, NULL, NULL, NULL);\n        if (tok == FDT_END) break;\n        if (tok != FDT_BEGIN_NODE) continue;\n\n        int d",
                             "u32 off = (u32)((const uint8_t *)name - base) - 4u;", "u32 off = (u32)(was - base);"),
}


def blob_of(text: str, *, nops=False, late_nop=False, **layout) -> bytes:
    tokens, reserve = fdt.parse(text)
    if nops:            # behind the root's own token: in front of it there may be none
        tokens = [x for token in tokens[:-2] for x in (token, ("nop",))] + tokens[-2:]
    if late_nop:
        tokens = tokens[:-1] + [("nop",)] + tokens[-1:]
    return fdt.encode(tokens, reserve, **layout)


def split(tree: str) -> tuple[str, str]:
    parts = tree.split("@")
    # '@' also separates a unit address; a seed's part always ends in ';'.
    whole, without, i = parts[0], parts[0], 1
    while i < len(parts):
        if "-seed" in parts[i] and parts[i].endswith(";") and i + 1 < len(parts):
            whole += parts[i] + parts[i + 1]
            without += parts[i + 1]
            i += 2
        else:
            whole += "@" + parts[i]
            without += "@" + parts[i]
            i += 1
    return whole, without


def words(blob: bytes) -> list[int]:
    return list(struct.unpack(f">{len(blob) // 4}I", blob[:len(blob) // 4 * 4]))


def prepare(work: pathlib.Path) -> list[str]:
    """The blobs, once for all faults. The names of the trees that are whole."""
    work.mkdir()
    shapes = {name: (name, {}) for name in TREES} | LAYOUTS
    for name, (tree, layout) in shapes.items():
        for text, end in zip(split(TREES[tree]), ("", "-plain")):
            (work / f"{name}{end}.dtb").write_bytes(blob_of(text, **layout))
    return list(shapes)


def touched(before: bytes, after: bytes) -> bool:
    """Whether anything was written but NOPs, or outside the structure block."""
    start, size = struct.unpack(">I", before[8:12])[0], struct.unpack(">I", before[36:40])[0]
    end = start + size
    if len(before) != len(after) or before[:start] != after[:start] or before[end:] != after[end:]:
        return True
    return any(a != b and b != 4 for a, b in zip(words(before[start:end]), words(after[start:end])))


def check(exe: pathlib.Path, trees: pathlib.Path, whole_ones: list[str], work: pathlib.Path, say) -> int:
    bad = 0
    work.mkdir()
    todo = [("wipe", trees / f"{n}.dtb", work / f"{n}.dtb") for n in whole_ones]
    todo += [("list", work / f"{n}.dtb", work / f"{n}.text") for n in whole_ones]
    todo += [("list", trees / f"{n}-plain.dtb", work / f"{n}-plain.text") for n in whole_ones]
    codes = hostc.answers(exe, [], [f"{c} {a} {b}" for c, a, b in todo], work / "stderr")
    status = {(c, a): code for (c, a, _), code in zip(todo, codes)}

    def verdict(name: str, why: str) -> None:
        nonlocal bad
        bad += bool(why)
        say(f"{'FAIL' if why else 'ok  '} {name}{': ' + why if why else ''}")

    for name in whole_ones:
        whole, plain, out = trees / f"{name}.dtb", trees / f"{name}-plain.dtb", work / f"{name}.dtb"
        if rc := status["wipe", whole]:
            verdict(name, f"the wipe ends with {rc}")
            continue
        before, after = whole.read_bytes(), out.read_bytes()
        listed = (work / f"{name}-plain.text").read_bytes()
        why = ""
        if touched(before, after):
            why = "something other than a NOP was written, or outside the structure block"
        elif bytes.fromhex("5eed") in after[struct.unpack(">I", after[8:12])[0]:]:
            why = "bytes of a seed are left"
        elif not fdt.same_tree(after, plain.read_bytes()):
            why = "what is left is not the tree without its seeds"
        elif status["list", plain] or not listed:
            why = f"the reader ends with {status['list', plain]} on the plain tree"
        elif status["list", out] or (work / f"{name}.text").read_bytes() != listed:
            why = f"the reader does not list the tree without its seeds: {status['list', out]}"
        verdict(name, why)
    return bad


def main() -> int:
    logs, mutants = hostc.arguments(__doc__, "dtc")
    trees = logs / "trees"
    whole = prepare(trees)
    if check(hostc.build(PROGRAM, SRC, logs / "dtb-seeds", *hostc.SANE), trees, whole, logs / "true", print):
        print("FAIL")
        return 1
    if mutants:
        known = [n for n in whole if not n.endswith("-late_nop")]
        blobs = [trees / f"{n}{end}.dtb" for n in known for end in ("", "-plain")]
        if not fdt.dtc_agrees(blobs + [logs / "true" / f"{n}.dtb" for n in known]):
            return 1
        if hostc.unseen(PROGRAM, SRC, FAULTS, logs, lambda exe, work, say: check(exe, trees, whole, work, say)):
            print("FAIL")
            return 1
    print(f"PASS: {len(whole)} trees" + (f", {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
