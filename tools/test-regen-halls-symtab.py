#!/usr/bin/env python3
"""tools/regen-halls-symtab.sh, on the host: what it says about the kernel it leaves.

The script runs from a scratch tree with a stand-in llvm-nm and cmake. A table that
settles and a missing llvm-nm are a success, a re-link that fails is not: lld takes
the ELF of the first link away, so there is no kernel then.
"""
from pathlib import Path
import argparse
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
NM = '#!/bin/sh\nprintf "ffffa00000080000 T _start\\nffffa00000080040 t boot_main\\n"\n'
KEEPS, FAILS, LOSES = 'exit 0', 'rm -f "$2/thylacine.elf"; exit 2', 'rm -f "$2/thylacine.elf"; exit 0'
CASES = [  # name, the re-link, llvm-nm is there, exit, re-links, a kernel is left
    ("settles", KEEPS, True, 0, 1, True),
    ("no-nm", KEEPS, False, 0, 0, True),
    ("relink-fails", FAILS, True, 1, 1, False),
    ("relink-leaves-no-elf", LOSES, True, 1, 1, False),
]


def tool(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    path.chmod(0o755)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--logs', type=Path, required=True)
    a = p.parse_args()
    a.logs.mkdir(parents=True, exist_ok=True)
    report = []
    for name, relink, nm, want, links, kernel in CASES:
        with tempfile.TemporaryDirectory(prefix="regen-symtab-") as tmp:
            work = Path(tmp)
            (work / "tools").mkdir()
            for f in ("regen-halls-symtab.sh", "gen-halls-symtab.py"):
                shutil.copy2(ROOT / "tools" / f, work / "tools" / f)
            (work / "kernel").mkdir()
            (work / "kernel/thylacine.elf").write_text("elf")
            if nm:
                tool(work / "llvm/bin/llvm-nm", NM)
            tool(work / "bin/cmake", f'#!/bin/sh\necho "$1 $2" >> "{work}/links"\n{relink}\n')
            r = subprocess.run([str(work / "tools/regen-halls-symtab.sh"), str(work / "kernel")],
                               env={"PATH": f"{work / 'bin'}:{os.environ['PATH']}", "LLVM_PREFIX": str(work / "llvm")},
                               capture_output=True, text=True, timeout=30)
            ran = (work / "links").read_text().splitlines() if (work / "links").exists() else []
            assert ran == [f"--build {work / 'kernel'}"] * links, f"{name}: re-links {ran}, want {links}\n{r.stderr}"
            assert (work / "kernel/thylacine.elf").exists() == kernel, name
            assert r.returncode == want, f"{name}: exit {r.returncode}, want {want}\n{r.stdout}{r.stderr}"
            assert ("there is no kernel" in r.stderr) == (want == 1), f"{name}: {r.stderr}"
            report.append(f"PASS {name}: exit {r.returncode}, re-links {len(ran)}")
    (a.logs / "summary.txt").write_text("\n".join(report) + "\n")
    print("\n".join(report))
    print(f"test-regen-halls-symtab: ALL {len(report)} PASS")


if __name__ == "__main__":
    main()
