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

import argparse
import concurrent.futures
import os
import pathlib
import platform
import shutil
import struct
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import fdt  # noqa: E402

SRC = ROOT / "lib/dtb.c"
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
# Each: a text that lib/dtb.c has once and what takes its place, and so on.
FAULTS = {
    "one_name": ('k_streq(name, "kaslr-seed") || k_streq(name, "rng-seed")', 'k_streq(name, "kaslr-seed")'),
    "copy_only": ("                *(volatile uint32_t *)(orig + w) = host_to_be32(FDT_NOP);\n", ""),
    "value_only": ("for (u32 w = token; w < at; w += 4)", "for (u32 w = token + FDT_PROP_HDR; w < at; w += 4)"),
    "a_word_short": ("for (u32 w = token; w < at; w += 4)", "for (u32 w = token; w + 4 < at; w += 4)"),
    "a_word_long": ("for (u32 w = token; w < at; w += 4)", "for (u32 w = token; w <= at; w += 4)"),
    "first_only": ("if (!is_seed_name(name)) continue;", "static bool once; if (once || !is_seed_name(name)) continue; once = true;"),
    "file_from_its_nops": ("(u32)(propdata - base) - FDT_PROP_HDR;", "*cursor ? *cursor : (u32)(propdata - base) - FDT_PROP_HDR;"),
    "node_from_its_nops": ("u32 child_off = ", "u32 child_off = *cursor ? *cursor : "),
    "parent_from_its_nops": ("uint32_t tok = walker_next(&w, &name, NULL, NULL, NULL);", "const uint8_t *was = w.cur;\n        uint32_t tok = walker_next(&w, &name, NULL, NULL, NULL);",
                             "u32 off = (u32)((const uint8_t *)name - base) - 4u;", "u32 off = (u32)(was - base);"),
    "struct_unchecked": ("tree + size > g_dtb.totalsize", "false"),
    "strings_unchecked": ("names + nstrings > g_dtb.totalsize", "false"),
    "overlap_unchecked": ("tree < names + nstrings && names < tree + size", "false"),
    "alignment_unchecked": ("((tree | size) & 3u) != 0", "false"),
    "any_end": ("return depth == 0 && at == size;", "return true;"),
    "words_behind_the_end": ("return depth == 0 && at == size;", "return depth == 0;"),
    "root_not_first": ("be32_load(copy) != FDT_BEGIN_NODE", "false"),
    "two_roots": ("            if (depth == 0 && token != 0) return false;\n", ""),
    "nops_refused": ("        case FDT_NOP:\n            continue;\n        case FDT_END:\n            return", "        case FDT_END:\n            return"),
    "not_so_deep": ("if (!is_seed_name(name)) continue;", "if (depth > 6 || !is_seed_name(name)) continue;"),
    "long_value_refused": ("if (len > size - at) return false;", "if (len > size - at || len > 4096) return false;"),
    "strings_must_follow": ("tree < names + nstrings && names < tree + size", "names < tree + size"),
    "blob_too_long": ("if (tree + size > g_dtb.totalsize", "if (g_dtb.totalsize > 65536 || tree + size > g_dtb.totalsize"),
    "names_wiped_on_refusal": ("            if (nameoff >= nstrings) return false;\n            const char *name", "            if (nameoff >= nstrings) { *(volatile char *)(uintptr_t)strings = 0; *(volatile char *)(orig - tree + names) = 0; return false; }\n            const char *name"),
    "end_not_asked": ("    return false;                               // the block ended", "    return true;                               // the block ended"),
    "token_not_known": ("        default:\n            return false;\n        }\n    }\n    return false;  ", "        default:\n            return true;\n        }\n    }\n    return false;  "),
    "closed_too_often": ("            if (depth == 0) return false;\n            depth--;", "            if (depth) depth--;"),
    "node_name_unended": ("if (l == size - at) return false;", ""),
    "header_unchecked": ("if (depth == 0 || size - at < 8) return false;", ""),
    "value_unchecked": ("if (len > size - at) return false;", ""),
    "name_unchecked": ("            if (nameoff >= nstrings) return false;\n            const char *name", "            const char *name"),
    "name_unended": ("            if (k_strnlen(name, nstrings - nameoff) == nstrings - nameoff) return false;\n", ""),
}


def compiler() -> str:
    ours = pathlib.Path(os.environ.get("LLVM_PREFIX", "/opt/homebrew/opt/llvm")) / "bin/clang"
    return os.environ.get("CC") or (str(ours) if ours.exists() else "clang")


def build(src: pathlib.Path, out: pathlib.Path, *more: str) -> pathlib.Path:
    gc = "-Wl,-dead_strip" if platform.system() == "Darwin" else "-Wl,--gc-sections"
    cmd = [compiler(), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-DKERNEL_TESTS", *more,
           "-I", str(ROOT / "kernel/include"),
           "-iquote", str(SRC.parent), "-ffunction-sections", "-fdata-sections", gc,
           str(ROOT / "tools/host-tests/dtb-seeds.c"), str(src), "-o", str(out)]
    run = subprocess.run(cmd, text=True, capture_output=True)
    if run.returncode != 0:
        sys.exit(f"FAIL: {src} does not compile\n{run.stderr[:3000]}")
    return out


def same_tree(one: bytes, other: bytes) -> bool:
    """tools/fdt.py reads both, `other` being sound, and finds one tree."""
    try:
        return fdt.decode(one) == fdt.decode(other)
    except (ValueError, IndexError, struct.error):
        return False


def dtc_agrees(blob: pathlib.Path) -> bool:
    """dtc reads the blob, and what it writes is for tools/fdt.py the same tree."""
    run = subprocess.run(["dtc", "-q", "-f", "-I", "dtb", "-O", "dtb", str(blob)], capture_output=True)
    return run.returncode == 0 and same_tree(run.stdout, blob.read_bytes())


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


def broken(blob: bytes) -> dict[str, bytes]:
    """The tree seeds_last with one lie each. The wipe refuses it, and stays inside."""
    tree, names = struct.unpack(">2I", blob[8:16])
    nnames, size = struct.unpack(">2I", blob[32:40])
    seed = blob.index(bytes.fromhex(SECRET.replace(" ", ""))) - 12
    memory, chosen = blob.index(b"memory@40000000\0"), blob.index(b"chosen\0")
    model = blob.index(b"m\0\0\0") - 12       # two bytes, and two of padding
    end = tree + size - 4
    past = (len(blob) + 3) & ~3     # aligned, or that check would answer first
    assert blob[end - 4:end + 4] == struct.pack(">2I", 2, 9), "the last node's end, then the tree's"

    def put(*pairs) -> bytes:
        out = bytearray(blob)
        for where, value in zip(pairs[::2], pairs[1::2]):
            out[where:where + 4] = struct.pack(">I", value)
        return bytes(out)
    tokens, reserve = fdt.decode(blob)
    nops, stop, late = [("nop",)] * 4, tokens[-1:], [("prop", "kaslr-seed", bytes.fromhex(SECRET))]

    def other(*lists) -> bytes:
        return fdt.encode([token for some in lists for token in some], reserve)
    return {
        "no_root": other(nops, stop),
        "nothing": other(stop),
        "root_behind_nops": other(nops, tokens),
        "second_root": other(tokens[:-1], tokens),
        "property_behind_the_root": other(tokens[:-1], late, stop),
        "seed_behind_the_end": other(tokens, late),
        "word_behind_the_end": other(tokens, [("word", 0)]),
        "second_end": other(tokens, stop),
        "struct_past_end": put(36, past),
        "struct_starts_past_end": put(8, past + 64),
        "strings_past_end": put(32, len(blob)),
        "strings_over_struct": put(12, tree + 8, 32, nnames + names - tree - 8),
        "struct_not_aligned": put(8, tree + 2, 36, size - 4),
        "struct_size_not_aligned": put(36, model + 14 - tree),
        "no_end": put(end, 4),
        "end_in_a_node": put(end - 4, 9),
        "ends_at_once": put(tree, 9),
        "closed_twice": put(*(x for i in range(5) for x in (memory - 4 + 4 * i, 4))),
        "unknown_token": put(end - 4, 7),
        "block_ends_in_node_name": put(36, chosen + 4 - tree),     # the seeds lie behind it
        "block_ends_in_property": put(36, seed + 8 - tree),
        "block_ends_in_value": put(36, seed + 16 - tree),
        "value_past_end": put(seed + 4, size),
        "value_wraps": put(seed + 4, 0xfffffffd),
        "name_past_end": put(seed + 8, len(blob)),
        "name_not_ended": put(32, nnames - 1),
    }


def prepare(work: pathlib.Path) -> list[str]:
    """The blobs, once for all faults. The names of the trees that are whole."""
    work.mkdir()
    shapes = {name: (name, {}) for name in TREES} | LAYOUTS
    for name, (tree, layout) in shapes.items():
        for text, end in zip(split(TREES[tree]), ("", "-plain")):
            (work / f"{name}{end}.dtb").write_bytes(blob_of(text, **layout))
    for name, blob in broken((work / "seeds_last.dtb").read_bytes()).items():
        (work / f"broken-{name}.dtb").write_bytes(blob)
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
    refused = sorted(trees.glob("broken-*.dtb"))
    todo = [("wipe", trees / f"{n}.dtb", work / f"{n}.dtb") for n in whole_ones]
    todo += [("list", work / f"{n}.dtb", work / f"{n}.text") for n in whole_ones]
    todo += [("list", trees / f"{n}-plain.dtb", work / f"{n}-plain.text") for n in whole_ones]
    todo += [("wipe", src, work / src.name) for src in refused]
    run = subprocess.run([str(exe)], input="".join(f"{c} {a} {b}\n" for c, a, b in todo),
                         text=True, capture_output=True, timeout=60)
    (work / "stderr").write_text(run.stderr)
    if len(run.stdout.split()) != len(todo):
        sys.exit(f"FAIL: {exe} answers {len(run.stdout.split())} of {len(todo)} commands, rc {run.returncode}")
    status = {(c, a): int(x) for (c, a, _), x in zip(todo, run.stdout.split())}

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
        elif not same_tree(after, plain.read_bytes()):
            why = "what is left is not the tree without its seeds"
        elif status["list", plain] or not listed:
            why = f"the reader ends with {status['list', plain]} on the plain tree"
        elif status["list", out] or (work / f"{name}.text").read_bytes() != listed:
            why = f"the reader does not list the tree without its seeds: {status['list', out]}"
        verdict(name, why)
    for src in refused:
        rc = status["wipe", src]
        why = "" if rc == 4 else f"the wipe ends with {rc}"
        if not why and touched(src.read_bytes(), (work / src.name).read_bytes()):
            why = "a refused tree was written to outside its structure block"
        verdict(src.stem, why)
    return bad


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--logs", required=True, type=pathlib.Path, help="a new directory")
    ap.add_argument("--mutants", action="store_true", help="also plant faults; each must be seen")
    args = ap.parse_args()
    logs = args.logs.absolute()
    logs.mkdir(parents=True, exist_ok=False)
    if args.mutants and not shutil.which("dtc"):
        sys.exit("FAIL: --mutants needs dtc (the device tree compiler) on PATH")
    trees = logs / "trees"
    whole = prepare(trees)
    sane = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    if check(build(SRC, logs / "dtb-seeds", *sane), trees, whole, logs / "true", print):
        print("FAIL")
        return 1
    if args.mutants:
        known = [n for n in whole if not n.endswith("-late_nop")]
        blobs = [trees / f"{n}{end}.dtb" for n in known for end in ("", "-plain")]
        blobs += [logs / "true" / f"{n}.dtb" for n in known]
        if odd := [b.name for b in blobs if not dtc_agrees(b)]:
            print(f"FAIL: dtc and tools/fdt.py read these differently: {odd}")
            return 1
    unseen = 0
    text = SRC.read_text()
    if lost := [name for name, pairs in FAULTS.items() if any(text.count(old) != 1 for old in pairs[::2])]:
        print(f"FAIL: these faults do not find their text once: {lost}")
        return 1

    def plant(name: str) -> tuple[str, list[str]]:
        src, planted = logs / f"{name}.c", text
        for old, new in zip(FAULTS[name][::2], FAULTS[name][1::2]):
            planted = planted.replace(old, new)
        src.write_text(planted)
        lines: list[str] = []
        check(build(src, logs / f"{name}.exe"), trees, whole, logs / name, lines.append)
        (logs / name / "lines").write_text("\n".join(lines) + "\n")
        return name, [line for line in lines if line.startswith("FAIL")]

    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for name, reds in pool.map(plant, FAULTS if args.mutants else ()):
            print(f"{'seen' if reds else 'NOT SEEN'} fault {name}: {len(reds)} red, {reds[0][:110] if reds else ''}")
            unseen += not reds
    print("FAIL" if unseen else f"PASS: {len(whole)} trees, {len(list(trees.glob('broken-*')))} broken ones" + (f", {len(FAULTS)} faults seen" if args.mutants else ""))
    return 1 if unseen else 0


if __name__ == "__main__":
    sys.exit(main())
