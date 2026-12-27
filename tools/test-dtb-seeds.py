#!/usr/bin/env python3
"""The firmware's seeds leave the device tree, and nothing else does.

The kernel computes its slide and its stack cookie from /chosen's kaslr-seed or
rng-seed, and /hw shows the tree to every program, so boot_main has lib/dtb.c turn
those properties into FDT_NOPs. This drives that code over trees of many shapes.
What must be left is not asked of lib/dtb.c alone: dtc reads the wiped blob, and its
answer must be the tree that was written without the seeds. The kernel's own reader
must then list what it lists for that tree, each entry by its own offset, for the
NOPs lie in front of the entry that follows.

Needs clang ($CC) and dtc. --mutants plants faults in a copy of lib/dtb.c; each must be seen.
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
    "copy_only": ("            *(volatile uint32_t *)(orig + at) = host_to_be32(FDT_NOP);\n", ""),
    "value_only": ("for (u32 at = off; at < off + FDT_PROP_HDR + len; at += 4)", "for (u32 at = off + FDT_PROP_HDR; at < off + FDT_PROP_HDR + len; at += 4)"),
    "a_word_short": ("at < off + FDT_PROP_HDR + len; at += 4", "at + 4 < off + FDT_PROP_HDR + len; at += 4"),
    "a_word_long": ("at < off + FDT_PROP_HDR + len; at += 4", "at <= off + FDT_PROP_HDR + len; at += 4"),
    "first_only": ("        for (u32 at = off; at < off + FDT_PROP_HDR + len; at += 4) {", "        static bool once; if (once) continue;\n        once = true;\n        for (u32 at = off; at < off + FDT_PROP_HDR + len; at += 4) {"),
    "file_from_its_nops": ("(u32)(propdata - base) - FDT_PROP_HDR;", "*cursor ? *cursor : (u32)(propdata - base) - FDT_PROP_HDR;"),
    "node_from_its_nops": ("u32 child_off = ", "u32 child_off = *cursor ? *cursor : "),
    "parent_from_its_nops": ("uint32_t tok = walker_next(&w, &name, NULL, NULL, NULL);", "const uint8_t *was = w.cur;\n        uint32_t tok = walker_next(&w, &name, NULL, NULL, NULL);",
                             "u32 off = (u32)((const uint8_t *)name - base) - 4u;", "u32 off = (u32)(was - base);"),
    "struct_unchecked": ("(u64)g_dtb.off_struct + g_dtb.size_struct > g_dtb.totalsize", "false"),
    "strings_unchecked": ("(u64)g_dtb.off_strings + g_dtb.size_strings > g_dtb.totalsize", "false"),
    "alignment_unchecked": ("((g_dtb.off_struct | g_dtb.size_struct) & 3u) != 0", "false"),
    "property_unchecked": ("if (!dtb_prop_at(off, &name, NULL, &len)) return false;", "name = dtb_strings_base() + be32_load(copy + off + 8); len = be32_load(copy + off + 4);"),
}


def build(src: pathlib.Path, out: pathlib.Path) -> pathlib.Path:
    gc = "-Wl,-dead_strip" if platform.system() == "Darwin" else "-Wl,--gc-sections"
    cmd = [os.environ.get("CC", "clang"), "-std=gnu11", "-g", "-O1", "-Wall", "-Wextra", "-Werror", "-DKERNEL_TESTS",
           "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", str(ROOT / "kernel/include"),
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
    off_struct, off_strings = struct.unpack(">2I", blob[8:16])
    size_strings, size_struct = struct.unpack(">2I", blob[32:40])
    at = blob.index(bytes.fromhex(SECRET.replace(" ", ""))) - 12

    def put(where: int, value: int) -> bytes:
        return blob[:where] + struct.pack(">I", value) + blob[where + 4:]
    past = (len(blob) + 3) & ~3     # aligned, or that check would answer first
    return {
        "struct_past_end": put(36, past),
        "struct_starts_past_end": put(8, past + 64),
        "strings_past_end": put(32, len(blob)),
        "struct_not_aligned": put(8, off_struct + 2),
        "struct_size_not_aligned": put(36, size_struct - 2),
        "value_past_end": put(at + 4, size_struct),
        "value_wraps": put(at + 4, 0xfffffffd),
        "name_past_end": put(at + 8, size_strings),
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

    def verdict(name: str, why: str) -> None:
        nonlocal bad
        bad += bool(why)
        say(f"{'FAIL' if why else 'ok  '} {name}{': ' + why if why else ''}")

    def go(*args) -> subprocess.CompletedProcess:
        return subprocess.run([str(exe), *map(str, args)], capture_output=True, timeout=20)

    for name in TREES:
        whole, plain, out = trees / f"{name}.dtb", trees / f"{name}-plain.dtb", work / f"{name}-out.dtb"
        run = go("wipe", whole, out)
        if run.returncode != 0:
            verdict(name, f"wipe exits {run.returncode} {run.stderr[:300]!r}")
            continue
        before, after = whole.read_bytes(), out.read_bytes()
        start, size = struct.unpack(">I", before[8:12])[0], struct.unpack(">I", before[36:40])[0]
        why = ""
        if any(a != b and (b != 4 or not start <= 4 * i < start + size)
               for i, (a, b) in enumerate(zip(words(before), words(after)))):
            why = "something other than a NOP was written, or outside the structure block"
        if bytes.fromhex("5eed") in after:
            why = "bytes of a seed are left"
        if (text := dtc("dtb", out)) != plain.with_suffix(".text").read_bytes() or b"/dts-v1/" not in text:
            why = "dtc does not read the tree without its seeds"
        a, b = go("list", out), go("list", plain)
        if b.returncode != 0 or not b.stdout:
            why = f"the reader fails on the plain tree: {b.returncode}"
        elif (a.returncode, a.stdout) != (0, b.stdout):
            why = f"the reader does not list the tree without its seeds: {a.returncode}"
        verdict(name, why)

    for src in sorted(trees.glob("broken-*.dtb")):
        run = go("wipe", src, work / f"{src.stem}.out")
        verdict(src.stem, "" if run.returncode == 4 else f"exits {run.returncode} {run.stderr[:300]!r}")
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
    if check(build(SRC, logs / "dtb-seeds"), trees, logs / "true", print):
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
