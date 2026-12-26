# lva.py va|bits: THROWAWAY. C and the linker script are given two different values; the link must be refused.
import sys
def sub(p, a, b):
    t = open(p).read(); assert t.count(a) == 1, (p, t.count(a)); open(p, 'w').write(t.replace(a, b))
if sys.argv[1] == 'va': sub('arch/arm64/kaslr.h', '#define KASLR_LINK_VA  0xFFFFA00000080000ull', '#define KASLR_LINK_VA  0xFFFFA00000280000ull')
else: sub('kernel/CMakeLists.txt', '-Wl,--defsym=KERNEL_WINDOW_BITS=${KERNEL_WINDOW_BITS}', '-Wl,--defsym=KERNEL_WINDOW_BITS=24')
