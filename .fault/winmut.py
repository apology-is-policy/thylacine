"""winmut.py: futmut.py's twin for the kernel's window (branch ubsan-window); the same words on the command line."""
import os, sys, pathlib
M, C = "arch/arm64/mmu.c", "arch/arm64/kaslr.c"
W = "directmap.window_is_whole_in_both"
K = {
 "none": ([], ""),
 "half-of-the-window-is-wired": ([(M, "        for (u32 s = 0; s < KERNEL_L3_TABLES; s++)\n            l2_ttbr1[", "        for (u32 s = 0; s < KERNEL_L3_TABLES / 2; s++)\n            l2_ttbr1[")], W),
 "two-slices-are-crossed": ([(M, "make_table_pte(&l3_kernel[s * ENTRIES_PER_TABLE])", "make_table_pte(&l3_kernel[(s < 4u ? s : s ^ 1u) * ENTRIES_PER_TABLE])")], W),
 "two-slices-of-the-direct-map-are-crossed": ([(M, "make_table_pte(&l3_directmap_kernel[s * ENTRIES_PER_TABLE])", "make_table_pte(&l3_directmap_kernel[(s < 4u ? s : s ^ 1u) * ENTRIES_PER_TABLE])")], W),
 "the-alias-of-rodata-is-writable": ([(M, "                for (u64 p = te; p < re; p += PAGE_SIZE) {\n                    u32 i = (u32)((p - kernel_2mib_pa) >> PAGE_SHIFT);\n                    l3_directmap_kernel[i] = make_page_pte_l3(p, PTE_KERN_RO);", "                for (u64 p = te; p < re; p += PAGE_SIZE) {\n                    u32 i = (u32)((p - kernel_2mib_pa) >> PAGE_SHIFT);\n                    l3_directmap_kernel[i] = make_page_pte_l3(p, PTE_KERN_RW);")], W),
 "rodata-is-writable": ([(M, "            l3_kernel[i] = make_page_pte_l3(p, PTE_KERN_RO);", "            l3_kernel[i] = make_page_pte_l3(p, PTE_KERN_RW);")], W),
 "the-slide-is-zero": ([(C, "    g_kaslr_offset = offset;\n", "    offset = 0;\n    g_kaslr_offset = offset;\n")], W),
 "the-boot-guard-is-there": ([(M, "        l3_kernel[guard_idx] = 0;\n", "        (void)guard_idx;\n"), (M, "                l3_directmap_kernel[guard_idx] = 0;\n", "                (void)guard_idx;\n")], W),
 "a-page-is-missing": ([(M, "        l3_kernel[guard_idx] = 0;\n", "        l3_kernel[guard_idx] = 0;\n        l3_kernel[ENTRIES_PER_TABLE * KERNEL_L3_TABLES - 1] = 0;\n"), (M, "                l3_directmap_kernel[guard_idx] = 0;\n", "                l3_directmap_kernel[guard_idx] = 0;\n                l3_directmap_kernel[ENTRIES_PER_TABLE * KERNEL_L3_TABLES - 1] = 0;\n")], W),
 "the-firmware-is-mapped": ([(M, "            l3_kernel[i] = 0;\n", "            (void)i;\n"), (M, "                    l3_directmap_kernel[i] = 0;\n", "                    (void)i;\n")], W),
}
R = {}
F = {**K, **R}
def plant(tree, name):
    for f, a, b in F[name][0]:
        p = pathlib.Path(tree) / f; s = p.read_text(); n = s.count(a)
        assert n == 1, (name, f, a[:70], n)
        p.write_text(s.replace(a, b))
if sys.argv[1] == "list":
    for k, d in (("K", K), ("R", R)):
        if len(sys.argv) < 3 or sys.argv[2] == k:
            for m, (_, t) in d.items():
                if m in os.environ.get("ONLY", m).split(): print(m, k, t)
elif sys.argv[1] == "files": print("\n".join(sorted({f for m in F.values() for f, _, _ in m[0]})))
elif sys.argv[1] == "check":
    bad = 0
    for m, (es, _) in F.items():
        for f, a, _ in es:
            n = (pathlib.Path(sys.argv[2]) / f).read_text().count(a)
            if n != 1: bad += 1; print("ANCHOR", m, f, n, repr(a[:60]))
    print(len(K) - 1, "faults;", bad, "bad anchors"); sys.exit(bad != 0)
else: plant(sys.argv[1], sys.argv[2])
