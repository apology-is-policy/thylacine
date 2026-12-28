"""plant.py apply|judge: takes out the checks of the registers' places, all at once, and says whether exactly the boards that are there for them turn red."""
import pathlib, re, sys
EDITS = {'arch/arm64/gic.c': [('    if (!frames_placed()) extinction(', '    if (0) extinction('),
                              ('!= DTB_REG_OK || size < used || (*pa & (align - 1)) != 0) return 0;', '!= DTB_REG_OK) return 0;')],
         'arch/arm64/rtc.c': [(' || (pa & 3u) != 0) return 0;', ') return 0;')]}
WANT = {'a_frame_is_nowhere', 'one_frame_alone', 'a_frame_too_short', 'a_frame_at_an_odd_place', 'clock_at_an_odd_place'}
if sys.argv[1] == 'seeded':     # a rehearsal: the firmware's seed counts as a strong one
    p = pathlib.Path('kernel/random.c'); t = p.read_text(); x = '    bool seeded = __atomic_load_n(&g_rng_seeded, __ATOMIC_ACQUIRE);\n    spin_unlock'
    assert t.count(x) == 1; p.write_text(t.replace(x, '    __atomic_store_n(&g_rng_seeded, true, __ATOMIC_RELEASE);\n' + x))
elif sys.argv[1] == 'apply':
    for f, pairs in EDITS.items():
        p = pathlib.Path(f); s = p.read_text()
        for a, b in pairs:
            assert s.count(a) == 1, (f, a, s.count(a)); s = s.replace(a, b)
        p.write_text(s)
    p = pathlib.Path('arch/arm64/gic.c'); s = p.read_text()
    p.write_text(s.replace('static bool frames_placed(void) {', '__attribute__((unused)) static bool frames_placed(void) {'))
else:
    red = set(re.findall(r'^FAIL (\w+):', pathlib.Path('out').read_text(), re.M))
    print(f"SUMMARY {'OK  ' if red == WANT else 'MISS'} plant: red {sorted(red)}, not red though planted {sorted(WANT - red)}")
    sys.exit(red != WANT)
