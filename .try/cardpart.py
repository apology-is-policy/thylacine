# cardpart.py I N LOGS, in a tree: every I-th of N of the planted faults of tools/test-card.py, by its own main, after all of them have found their text. The last line has the count.
import importlib.util, sys
sys.path.insert(0, "tools"); spec = importlib.util.spec_from_file_location("tc", "tools/test-card.py"); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
i, n, logs = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]; every = dict(m.FAULTS); text = {}
for name, (f, *p) in every.items():
    t = text.setdefault(f, f.read_text()); assert len(p) % 2 == 0 and all(t.count(o) == 1 for o in p[::2]), name
part = dict(list(every.items())[i::n]); m.FAULTS.clear(); m.FAULTS.update(part); sys.argv = ["test-card.py", "--logs", logs, "--mutants"]
r = m.main(); print(f"SUMMARY part {i} of {n}: {len(part)} of {len(every)} faults, rc {r}"); sys.exit(r)
