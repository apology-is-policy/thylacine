"""wakes2.py list <tree> | plant <tree> <name>: what wakes.py does not know: the functions that wake for their callers, the calls to another CPU, and the flags that ask for a wake behind a lock. A name is file:function:which."""
import pathlib, re, sys
WAKES = """poll_walk srvconn_ring_bell proc_exec_live_dropped_locked seat_moved_locked proc_note_direct_rouse note_rouse_fatal_locked caught_rouse_locked pressure_deliver loom_private_close_changed
loom_private_close_notify engine_changed smp_resched_others sched_notify_cpu sched_notify_idle_peer gic_send_ipi client_handoff_reader_locked client_send_progress_signal wb_ager_arm
proc_exit_notify_parent_locked loom_note_reaps proc_caught_note_walk proc_caught_note_walk_locked notes_drop_families notes_handoff_target notes_exit_drop_locked""".split()
FLAG = r"(?P<flag>(?:\*|fx->)?\b(?:wake_mgr|wake_data)) *= *true"
SITE = re.compile(r"[{}]|\b(?P<call>%s)\(|%s" % ("|".join(sorted(WAKES, key=len, reverse=True)), FLAG))
def blank(s):    # comments and strings become blanks of the same length
    return re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', lambda m: re.sub(r"[^\n]", " ", m[0]), s, flags=re.S)
def owner(seg):  # the name before the last balanced pair: the function that this body belongs to
    seg = seg.rstrip(); i = len(seg) - 1; d = 0
    if not seg.endswith(")"): return "?"
    while i >= 0:
        d += (seg[i] == ")") - (seg[i] == "(")
        if d == 0: break
        i -= 1
    m = re.search(r"(\w+)\s*$", seg[:i]); return m[1] if m else "?"
def sites(tree):
    tree = pathlib.Path(tree); out = []
    for p in sorted([*tree.glob("kernel/*.c"), *tree.glob("arch/arm64/*.c")]):
        s = p.read_text(); t = blank(s); n = {}; depth = 0; fn = "?"; head = 0
        for m in SITE.finditer(t):
            if m[0] == "{":
                if depth == 0: fn = owner(t[head:m.start()])
                depth += 1; continue
            if m[0] == "}": depth -= 1; head = m.end() if depth == 0 else head; continue
            what = m["call"] or m["flag"].split(">")[-1].lstrip("*")
            if depth == 0 or "test" in fn or fn == what: continue
            i = m.end()
            if m["call"]:
                d = 1
                while d: d += (t[i] == "(") - (t[i] == ")"); i += 1
            before = t[:m.start()].rstrip(); word = re.search(r"\w+$", before)
            stmt = before[-1] in ";{})" or bool(word and word[0] == "else")
            k = (fn, what); n[k] = n.get(k, 0) + 1
            out.append((f"{p.relative_to(tree)}:{fn}:{what}:{n[k]}", p, m.start(), i, stmt, bool(m["flag"]), s.count("\n", 0, m.start()) + 1))
    return out
if sys.argv[1] == "list":
    for name, *_, line in sites(sys.argv[2]): print(name, line)
else:
    [(name, p, a, b, stmt, flag, line)] = [x for x in sites(sys.argv[2]) if x[0] == sys.argv[3]]
    s = p.read_text(); call = s[a:b]; new = "(void)0" if flag else ("(void)" if stmt else "") + f"(0 ? ({call}, 0) : 0)"
    p.write_text(s[:a] + new + s[b:]); print(line, s[s.rfind("\n", 0, a) + 1:s.find("\n", b)].strip()[:150])
