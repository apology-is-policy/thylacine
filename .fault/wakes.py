"""wakes.py list <tree> | plant <tree> <name>: every call in the kernel that wakes somebody, by itself. A fault leaves the call in the text and never makes it. A name is file:function:which."""
import pathlib, re, sys
WAKES = """wakeup poll_waiter_list_wake poll_waiter_list_wake_from poll_wake_deferred proc_wake_or_owe proc_caught_note_wake proc_interrupt_terminate_wake pts_interaction_wake pti_wake
pti_wake_later dev9p_poll_kick cons_tx_kick kobj_irq_wake cons_episode_wake_all sched_kick_thread cons_pollwake_store drain_pollwake_store devsrv_connect_wake wake_rendez_waiter
proc_stop_wake_sleepers_locked proc_death_wake_locked cons_tx_poll_wake closer_kick_locked proc_stop_wake_cascade_locked loom_closeq_kick caught_wake_unwinders torpor_wake""".split()
CALL = re.compile(r"\b(%s)\(" % "|".join(sorted(WAKES, key=len, reverse=True)))
def blank(s):    # comments and strings become blanks of the same length
    return re.sub(r'//[^\n]*|/\*.*?\*/|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', lambda m: re.sub(r"[^\n]", " ", m[0]), s, flags=re.S)
def sites(tree):
    tree = pathlib.Path(tree); out = []
    for p in sorted([*tree.glob("kernel/*.c"), *tree.glob("arch/arm64/*.c")]):
        s = p.read_text(); t = blank(s); n = {}; depth = 0; at = 0; fn = "?"; head = 0
        for m in re.finditer(r"[{}]|" + CALL.pattern, t):
            if m[0] == "{":
                if depth == 0:
                    names = re.findall(r"\b([a-z_][a-z0-9_]*)\(", t[head:m.start()]); fn = names[0] if names else "?"
                depth += 1; continue
            if m[0] == "}": depth -= 1; head = m.end() if depth == 0 else head; continue
            if depth == 0 or "test" in fn or fn == m[1]: continue
            i = m.end(); d = 1
            while d: d += (t[i] == "(") - (t[i] == ")"); i += 1
            if m[1].endswith("pollwake_store") and "false" in t[m.end():i]: continue
            before = t[:m.start()].rstrip(); word = re.search(r"\w+$", before)
            stmt = before[-1] in ";{})" or (word and word[0] == "else")
            k = (fn, m[1]); n[k] = n.get(k, 0) + 1
            out.append((f"{p.relative_to(tree)}:{fn}:{m[1]}:{n[k]}", p, m.start(), i, stmt, s.count("\n", 0, m.start()) + 1))
    return out
if sys.argv[1] == "list":
    for name, *_, line in sites(sys.argv[2]): print(name, line)
else:
    [(name, p, a, b, stmt, line)] = [x for x in sites(sys.argv[2]) if x[0] == sys.argv[3]]
    s = p.read_text(); call = s[a:b]; new = f"(0 ? ({call}, 0) : 0)"
    p.write_text(s[:a] + ("(void)" if stmt else "") + new + s[b:]); print(line, s[s.rfind("\n", 0, a) + 1:s.find("\n", b)].strip()[:150])
