"""plant.py apply|judge: takes out the checks of the CPUs' start, all at once, and says whether exactly the boards that are there for them turn red."""
import pathlib, re, sys
EDITS = {'kernel/smp.c': [('    if (cpu->mpidr != idx) return "the CPUs are not numbered from 0 on, one by one";\n', '    (void)idx;\n'),
                          ('    if (cpu->start != DTB_CPU_SPIN) return "nobody knows how to start it";\n', '    if (cpu->start != DTB_CPU_SPIN) return NULL;\n'),
                          ('    if (!waits_alone(cpu->release)) return "another one waits for the same word";\n', '    (void)waits_alone;\n'),
                          ('    if (!word) return "the word that it waits for is in no memory of ours";\n', '    if (!word) return NULL;\n'),
                          ('    return *word == 0 ? NULL : "the word that it waits for is taken";\n', '    return NULL;\n')],
         'lib/dtb.c': [('g_cpus[i - 1].mpidr > cpu.mpidr', '0'), ('!dtb_node_enabled(e.off) || node_prop(e.off, "device_type"', 'node_prop(e.off, "device_type"')]}
WANT = {'cpus_turned_round', 'a_cpu_is_off', 'a_cpu_out_of_line', 'a_cpu_of_another_kind', 'a_cpu_waits_nowhere', 'a_cpu_let_go_before', 'two_for_one_word', 'no_cpu_is_on'}
if sys.argv[1] == 'apply':
    for f, pairs in EDITS.items():
        p = pathlib.Path(f); s = p.read_text()
        for a, b in pairs:
            assert s.count(a) == 1, (f, a, s.count(a)); s = s.replace(a, b)
        p.write_text(s)
else:
    red = set(re.findall(r'^FAIL (\w+):', pathlib.Path('out').read_text(), re.M))
    print(f"SUMMARY {'OK  ' if red == WANT else 'MISS'} plant: red {sorted(red)}, not red though planted {sorted(WANT - red)}")
    sys.exit(red != WANT)
