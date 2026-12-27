#!/usr/bin/env python3
"""The firmware's seeds leave the device tree, and nothing else does.

The kernel computes its slide and its stack cookie from /chosen's kaslr-seed or
rng-seed, and /hw shows the tree to every program, so boot_main has lib/dtb.c turn
those properties into FDT_NOPs. This drives that code over trees of many shapes.
What must be left is not asked of lib/dtb.c alone: dtc reads the wiped blob, and its
answer must be the tree that was written without the seeds. The kernel's own reader
must then list what it lists for that tree, each entry by its own offset, for the
NOPs lie in front of the entry that follows.

Needs clang ($CC) and dtc. The code runs under the address and undefined-behaviour
sanitizers. --mutants plants faults in a copy of lib/dtb.c; each must be seen.
"""
import argparse
import concurrent.futures
import os
import pathlib
import platform
import struct
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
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
    "any_end": ("return depth == 0 && token != 0;", "return true;"),
    "end_not_asked": ("    return false;                               // the block ended", "    return true;                               // the block ended"),
    "token_not_known": ("        default:\n            return false;\n        }\n    }\n    return false;  ", "        default:\n            return true;\n        }\n    }\n    return false;  "),
    "closed_too_often": ("            if (depth == 0) return false;\n            depth--;", "            if (depth) depth--;"),
    "node_name_unended": ("if (l == size - at) return false;", ""),
    "header_unchecked": ("if (depth == 0 || size - at < 8) return false;", ""),
    "value_unchecked": ("if (len > size - at) return false;", ""),
    "name_unchecked": ("            if (nameoff >= nstrings) return false;\n            const char *name", "            const char *name"),
    "name_unended": ("            if (k_strnlen(name, nstrings - nameoff) == nstrings - nameoff) return false;\n", ""),
}


def build(src: pathlib.Path, out: pathlib.Path, *more: str) -> pathlib.Path:
    gc = "-Wl,-dead_strip" if platform.system() == "Darwin" else "-Wl,--gc-sections"
    cmd = [os.environ.get("CC", "clang"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-DKERNEL_TESTS", *more,
           "-I", str(ROOT / "kernel/include"),
           "-iquote", str(SRC.parent), "-ffunction-sections", "-fdata-sections", gc,
           str(ROOT / "tools/host-tests/dtb-seeds.c"), str(src), "-o", str(out)]
    run = subprocess.run(cmd, text=True, capture_output=True)
    if run.returncode != 0:
        sys.exit(f"FAIL: {src} does not compile\n{run.stderr[:3000]}")
    return out


def dtc(kind: str, src: pathlib.Path) -> bytes:
    """The tree in `src`, a text ("dts") as a blob or a blob ("dtb") as a text."""
    run = subprocess.run(["dtc", "-q", "-f", "-I", kind, "-O", "dtb" if kind == "dts" else "dts", str(src)],
                         capture_output=True)
    if run.returncode != 0 or not run.stdout:
        return b"dtc refuses " + src.name.encode() + b": " + run.stderr[:200]
    return run.stdout


def compiled(text: str, out: pathlib.Path) -> bytes:
    out.with_suffix(".dts").write_text(text)
    blob = dtc("dts", out.with_suffix(".dts"))
    if blob[:4] != bytes.fromhex("d00dfeed"):
        sys.exit(f"FAIL: {out.name}: {blob!r}")
    out.write_bytes(blob)
    return blob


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
    memory = blob.index(b"memory@40000000\0")
    model = blob.index(b"m\0\0\0") - 12       # two bytes, and two of padding
    end = tree + size - 4
    past = (len(blob) + 3) & ~3     # aligned, or that check would answer first
    assert blob[end - 4:end + 4] == struct.pack(">2I", 2, 9), "the last node's end, then the tree's"

    def put(*pairs) -> bytes:
        out = bytearray(blob)
        for where, value in zip(pairs[::2], pairs[1::2]):
            out[where:where + 4] = struct.pack(">I", value)
        return bytes(out)
    return {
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
        "block_ends_in_node_name": put(36, memory + 12 - tree),
        "block_ends_in_property": put(36, seed + 8 - tree),
        "block_ends_in_value": put(36, seed + 16 - tree),
        "value_past_end": put(seed + 4, size),
        "value_wraps": put(seed + 4, 0xfffffffd),
        "name_past_end": put(seed + 8, len(blob)),
        "name_not_ended": put(32, nnames - 1),
    }


def prepare(work: pathlib.Path) -> None:
    """The blobs, and what dtc says of each tree without its seeds: once for all faults."""
    work.mkdir()
    for name, tree in TREES.items():
        whole, without = split(tree)
        compiled(whole, work / f"{name}.dtb")
        compiled(without, work / f"{name}-plain.dtb")
        (work / f"{name}-plain.text").write_bytes(dtc("dtb", work / f"{name}-plain.dtb"))
    for name, blob in broken((work / "seeds_last.dtb").read_bytes()).items():
        (work / f"broken-{name}.dtb").write_bytes(blob)


def check(exe: pathlib.Path, trees: pathlib.Path, work: pathlib.Path, say) -> int:
    bad = 0
    work.mkdir()
    refused = sorted(trees.glob("broken-*.dtb"))
    todo = [("wipe", trees / f"{n}.dtb", work / f"{n}.dtb") for n in TREES]
    todo += [("list", work / f"{n}.dtb", work / f"{n}.text") for n in TREES]
    todo += [("list", trees / f"{n}-plain.dtb", work / f"{n}-plain.text") for n in TREES]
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

    for name in TREES:
        whole, plain, out = trees / f"{name}.dtb", trees / f"{name}-plain.dtb", work / f"{name}.dtb"
        if rc := status["wipe", whole]:
            verdict(name, f"the wipe ends with {rc}")
            continue
        before, after = whole.read_bytes(), out.read_bytes()
        start, size = struct.unpack(">I", before[8:12])[0], struct.unpack(">I", before[36:40])[0]
        listed = (work / f"{name}-plain.text").read_bytes()
        why = ""
        if any(a != b and (b != 4 or not start <= 4 * i < start + size)
               for i, (a, b) in enumerate(zip(words(before), words(after)))):
            why = "something other than a NOP was written, or outside the structure block"
        elif bytes.fromhex("5eed") in after:
            why = "bytes of a seed are left"
        elif (text := dtc("dtb", out)) != plain.with_suffix(".text").read_bytes() or b"/dts-v1/" not in text:
            why = "dtc does not read the tree without its seeds"
        elif status["list", plain] or not listed:
            why = f"the reader ends with {status['list', plain]} on the plain tree"
        elif status["list", out] or (work / f"{name}.text").read_bytes() != listed:
            why = f"the reader does not list the tree without its seeds: {status['list', out]}"
        verdict(name, why)
    for src in refused:
        rc = status["wipe", src]
        verdict(src.stem, "" if rc == 3 else f"the wipe ends with {rc}")
    return bad


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--logs", required=True, type=pathlib.Path, help="a new directory")
    ap.add_argument("--mutants", action="store_true", help="also plant faults; each must be seen")
    args = ap.parse_args()
    logs = args.logs.absolute()
    logs.mkdir(parents=True, exist_ok=False)
    trees = logs / "trees"
    prepare(trees)
    sane = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    if check(build(SRC, logs / "dtb-seeds", *sane), trees, logs / "true", print):
        print("FAIL")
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
        check(build(src, logs / f"{name}.exe"), trees, logs / name, lines.append)
        (logs / name / "lines").write_text("\n".join(lines) + "\n")
        return name, [line for line in lines if line.startswith("FAIL")]

    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for name, reds in pool.map(plant, FAULTS if args.mutants else ()):
            print(f"{'seen' if reds else 'NOT SEEN'} fault {name}: {len(reds)} red, {reds[0][:110] if reds else ''}")
            unseen += not reds
    print("FAIL" if unseen else f"PASS: {len(TREES)} trees, {len(list(trees.glob('broken-*')))} broken ones" + (f", {len(FAULTS)} faults seen" if args.mutants else ""))
    return 1 if unseen else 0


if __name__ == "__main__":
    sys.exit(main())
