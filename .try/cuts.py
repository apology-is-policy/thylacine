"""cuts.py TREE FILES LOGS N PART/PARTS [WORKERS [half|lost]]: a cut behind every request of start N (docs/BOARD-STORAGE-DESIGN.md section 14). LOGS has what rehearse-pool.py leaves of a start that was logged: the card before it (N.before.img),
QEMU's log of every write (N.log, blklogwrites), its trace of the commands (N.trace), and how many writes there were when the program said which step comes (N.marks). From the card before and the first n requests a card is put
together, n from 0 to all, and the Mac's judge says of each one whether it is a place that the list has, no lower than what was saved by then and no higher than what was asked for.
`half`: the same within each request that has several blocks, where a third, a half or two thirds of them are there, in turn. `lost`: the control. Each request is left out by itself, and the card is judged where the commit that it belongs to has just ended. None is under way there, and nothing of it is replaced yet: what the next one frees would be missed by nobody, and rightly. Every
request has to be missed, and with none left out that place has to be in order. The last line is "CUTS PASS" or "CUTS FAIL why"."""
import contextlib, importlib.util, io, json, multiprocessing, os, pathlib, re, shutil, struct, subprocess, sys, tempfile, time
MAGIC, WRITES = 0x6a736677736872, (24, 25)


class Write:
    __slots__ = ("sector", "at", "count")

    def __init__(self, sector, at, count): self.sector, self.at, self.count = sector, at, count


def counted(log):
    """How many entries the log has now. QEMU keeps that number up to date, with log-super-update-interval=1."""
    with open(log, "rb") as f: head = f.read(28)
    if not any(head): return 0                                  # nothing was written yet: the file is empty, or its first entry is there and the count is not
    magic, version, n, size = struct.unpack("<QQQI", head)
    if (magic, version, size) != (MAGIC, 1, 512): raise ValueError("this is no such log")
    return n


def entries(log):
    """Every write with its place in the log. A flush is an entry without sectors, and it stays one, for the marks count entries."""
    out, at = [], 512
    with open(log, "rb") as f:
        for _ in range(counted(log)):
            f.seek(at); sector, count, flags, length = struct.unpack("<QQQQ", f.read(32))
            if flags & ~1 or length or (count == 0) != (flags == 1): raise ValueError(f"an entry with flags {flags}, {count} sectors and a length of {length}")
            out.append(Write(sector, at + 512, count)); at += 512 + count * 512
    if at != os.path.getsize(log): raise ValueError(f"the log has {os.path.getsize(log)} bytes, and its entries {at}")
    return out


def requests(trace, all_of_them):
    """Behind how many entries each request of the card's server ends: one command that writes, with all its blocks. The blocks of the trace have to be the entries of the log, one by one."""
    ends, blocks, command = [], [e for e in all_of_them if e.count], None
    places = [i for i, e in enumerate(all_of_them) if e.count]; n = 0
    with open(trace, errors="replace") as f:
        for line in f:
            if m := re.search(r"sdcard_normal_command .*CMD(\d+) arg 0x([0-9a-f]+)", line):
                if int(m[1]) in WRITES: command = int(m[2], 16)
                elif int(m[1]) in (17, 18): command = None
            elif m := re.search(r"sdcard_write_block addr 0x([0-9a-f]+) size 0x([0-9a-f]+)", line):
                addr, size = int(m[1], 16), int(m[2], 16)
                if n == len(blocks) or (blocks[n].sector * 512, blocks[n].count * 512) != (addr, size): raise ValueError(f"block {n} of the trace, {size} bytes at {addr}, is not that of the log")
                if command is not None:
                    if command != blocks[n].sector: raise ValueError(f"a command for sector {command} begins with {blocks[n].sector}")
                    ends.append(None); command = None
                if not ends: raise ValueError("a block without a command")
                ends[-1] = places[n] + 1; n += 1
    if n != len(blocks): raise ValueError(f"the trace has {n} blocks, and the log {len(blocks)}")
    return ends


def play(card, log, some):
    for e in some:
        log.seek(e.at); card.seek(e.sector * 512); card.write(log.read(e.count * 512))


def copy(a, b):
    subprocess.run(["cp", "-c" if sys.platform == "darwin" else "--sparse=always", str(a), str(b)], check=True)
    os.chmod(b, 0o600)                                          # the one that it is a copy of may be for reading alone


def whole(before, log, after, work):
    """Whether the card before the start and everything of the log are the card behind it, byte for byte."""
    copy(before, work)
    with open(work, "r+b") as f, open(log, "rb") as g: play(f, g, entries(log))
    same = subprocess.run(["cmp", str(work), str(after)], capture_output=True, text=True); os.unlink(work)
    return same.returncode == 0


def load(name, path):
    s = importlib.util.spec_from_file_location(name, path); m = importlib.util.module_from_spec(s); s.loader.exec_module(m); return m


def window(judge, marks, row, e):
    """What may be there behind so many entries: the last sync of all steps that were over by then, and the last call of the step that was begun by then."""
    begun = max((int(k) for k, n in marks.items() if k.isdigit() and n <= e), default=0)
    last = lambda what, to: max((c for c, call in enumerate(row, 1) if call.step <= to and what(call)), default=0)
    return judge.Numbers(last(lambda call: call.what == "sync", begun - 1), last(lambda call: True, begun), None, False)


def table(card):
    """The first sector of partition 3, and how many it has."""
    with open(card, "rb") as f: return struct.unpack_from("<II", f.read(512), 446 + 32 + 8)


def kind(sector, begin, sectors):
    """What of Stratum's stands there, and for a label which of its blocks: two labels of 64 blocks are at either end, then the two heads and maps of the bootstrap, its nodes, and the data."""
    b, blocks = (sector - begin) // 8, sectors // 8
    if b < 128 or b >= blocks - 128: return "label", (b if b < 128 else b - blocks) % 64
    return ("?" if b < 256 else "head" if b < 258 else "map" if b < 286 else "?" if b < 288 else "node" if b < 256 + 16384 else "data"), None


def commits(kinds):
    """From which request to which each commit goes: its last four are the four copies of one label, and behind them comes something that is none."""
    out, a = [], 0
    for b in range(4, len(kinds) + 1):
        if kinds[b - 1][0] == "label" and len(set(kinds[b - 4:b])) == 1 and (b == len(kinds) or kinds[b][0] != "label"): out.append((a, b)); a = b
    if a != len(kinds): raise ValueError(f"{len(kinds) - a} requests behind the last commit")
    return out


def held(f, e):
    f.seek(e.sector * 512); return f.read(e.count * 512)


def within(es, ends):
    """A place inside of each request that has several blocks."""
    out = []
    for i, (a, b) in enumerate(zip(ends, ends[1:])):
        at = [k for k in range(a, b) if es[k].count]
        if len(at) > 1: out.append(at[max(1, min(len(at) - 1, len(at) * (2 + i % 3) // 6))])
    return [0, *out]


def some(what):
    tree, files, logs, n, first, last, work, how = what
    judge = load("judge", tree / "tools/board-pool-judge.py"); start = int((logs / f"{n}.start").read_text()); line = (files / f"start-{start}.card").read_bytes(); _, salt, sectors = judge.told(line)
    marks = json.loads((logs / f"{n}.marks").read_text()); log = logs / f"{n}.log"; es = entries(log); ends = [0, *requests(logs / f"{n}.trace", es)]
    if how == "half": ends = within(es, ends)
    pool = judge.found_by(start, salt); row, _ = judge.calls(start, salt, pool); card = work / f"{first}.img"; copy(logs / f"{n}.before.img", card); out, before = [], 0
    tick = time.time()

    def verdict(e, under_way=1):
        d = pathlib.Path(tempfile.mkdtemp(dir=work))
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                try: seen = judge.look(card, files / "system.key", sectors, d, under_way if e < marks["saved"] else 0)
                except judge.Bad as x: return "NOT ALLOWED", [str(x)]
                if e >= marks["saved"]:
                    why = judge.differ(seen, whole_list); return ("NOT ALL OF THE LIST", [why]) if why else ("IN ORDER", [f"behind call {len(row)},"])
                return judge.grade(seen, start, salt, row, dict(pool), window(judge, marks, row, e))
        finally: shutil.rmtree(d)
    _, whole_list = judge.calls(start, salt, pool)
    if how == "lost":
        kinds = [kind(next(e.sector for e in es[a:b] if e.count), *table(logs / f"{n}.before.img")) for a, b in zip(ends, ends[1:])]
        with card.open("r+b") as f, log.open("rb") as g:
            before = []                                                  # what the labels of the commit before have replaced
            for a, b in commits(kinds):                                  # requests a to b - 1, the first one of all is 0
                if a >= last: break
                mine, old = range(max(a, first), min(b, last)), {}
                for r in range(a, b):
                    if r in mine or kinds[r][0] == "label": old[r] = [(e.sector, held(f, e)) for e in es[ends[r]:ends[r + 1]]]
                    play(f, g, es[ends[r]:ends[r + 1]])
                if not mine: before = [(r, old[r]) for r in old if kinds[r][0] == "label"]; continue
                if first <= a:
                    f.flush(); out.append((a, "none", *verdict(ends[b], 0)))
                    if before:
                        for r, there in before:
                            for sector, was in there: f.seek(sector * 512); f.write(was)
                        f.flush(); out.append((a, "the commit before in no label", *verdict(ends[b], 1)))
                        for r, _ in before: play(f, g, es[ends[r]:ends[r + 1]])
                for r in mine:
                    for sector, was in old[r]: f.seek(sector * 512); f.write(was)
                    play(f, g, es[ends[r + 1]:ends[b]]); f.flush(); out.append((r, kinds[r][0], *verdict(ends[b], 0)))
                    # The same as an early end. Without the last copy of all it is a place where a cut may be.
                    if kinds[r][0] in ("label", "map", "head"): out.append((r, "none, as a cut" if r == b - 1 and ends[b] < marks["saved"] else kinds[r][0] + ", early", *verdict(ends[b], 1)))
                    play(f, g, es[ends[r]:ends[b]])
                before = [(r, old[r]) for r in old if kinds[r][0] == "label"]
        card.unlink(); return out, None, time.time() - tick
    with card.open("r+b") as f, log.open("rb") as g:
        for k in range(first, last):
            play(f, g, es[before:ends[k]]); before = ends[k]; f.flush(); grade, fits = verdict(before); at = [int(m[1]) if (m := re.match(r"behind call (\d+),", s)) else 0 for s in fits] if grade == "IN ORDER" else []
            if out and out[-1][2] and at and max(at) < min(out[-1][2]): grade, fits = "IT WENT BACK", [f"from {out[-1][2]} to {at}"]
            out.append((k, grade, at, fits[0] if fits else "", window(judge, marks, row, before)[:2]))
        # And one request less, with all behind it: whether the judge would see that at the end.
        less = first + (last - first) // 2
        if 0 < less < len(ends):
            f.close(); copy(logs / f"{n}.before.img", card)
            with card.open("r+b") as f2: play(f2, g, es[:ends[less - 1]] + es[ends[less]:])
            lost = (less, verdict(len(es))[0])
        else: lost = None
    card.unlink(); return out, lost, time.time() - tick


def main():
    tree, files, logs = (pathlib.Path(a).resolve() for a in sys.argv[1:4]); n = sys.argv[4]; part, parts = map(int, sys.argv[5].split("/")); workers = int(sys.argv[6]) if len(sys.argv) > 6 else 4; how = sys.argv[7] if len(sys.argv) > 7 else "all"
    sys.path.insert(0, str(tree / "tools")); es = entries(logs / f"{n}.log"); places = [0, *requests(logs / f"{n}.trace", es)]; total = len(within(es, places)) if how == "half" else len(places) - (how == "lost")
    cut = lambda i, of, a, b: a + (b - a) * i // of
    a, b = cut(part - 1, parts, 0, total), cut(part, parts, 0, total); bad = []
    with tempfile.TemporaryDirectory(dir=os.environ.get("RUNNER_TEMP")) as d, multiprocessing.get_context("spawn").Pool(workers) as pool:
        got = pool.map(some, [(tree, files, logs, n, cut(i, workers, a, b), cut(i + 1, workers, a, b), pathlib.Path(d), how) for i in range(workers)], 1)
    if how == "lost":
        them = [x for g in got for x in g[0]]; whole_ones = [x for x in them if x[1].startswith("none")]; out = [x for x in them if not x[1].startswith("none")]; each = sum(x[1] in ("label", "map", "head", "node", "data") for x in out); kinds = sorted({x[1] for x in out})
        bad = [x for x in whole_ones if x[2] != "IN ORDER"] + [x for x in out if x[2] == "IN ORDER"]
        for x in bad[:20]: print("   ", *x)
        print(f"start {n}, part {part} of {parts}: requests {a + 1} to {b} left out one by one, each judged behind its commit; " + "; ".join(f"{k}: {sum(x[2] != 'IN ORDER' for x in out if x[1] == k)} of {sum(x[1] == k for x in out)} are missed" for k in kinds) + f"; with none left out {sum(x[2] == 'IN ORDER' for x in whole_ones)} of {len(whole_ones)} in order; {max(g[2] for g in got):.0f} s")
        good = not bad and each == b - a and whole_ones; print("CUTS PASS" if good else f"CUTS FAIL {len(bad)}"); return int(not good)
    all_of = [x for g in got for x in g[0]]; bad = [x for x in all_of if x[1] != "IN ORDER"]; lost = [g[1] for g in got if g[1]]
    for x in bad[:20]: print("   ", *x)
    print(f"start {n}, part {part} of {parts}: cuts {a} to {b - 1} of {total - 1} requests, {len(all_of)} judged, {len(all_of) - len(bad)} IN ORDER, from call {min((min(x[2]) for x in all_of if x[2]), default='-')} to {max((max(x[2]) for x in all_of if x[2]), default='-')}, "
          f"{sum(1 for x in all_of if x[3].endswith('bytes of call') or ' bytes of call ' in x[3])} inside of a write; a request less is seen at the end {sum(v != 'IN ORDER' for _, v in lost)} of {len(lost)} times; {max(g[2] for g in got):.0f} s")
    print(f"CUTS FAIL {len(bad)} of {len(all_of)}" if bad or len(all_of) != b - a else "CUTS PASS"); return int(bool(bad) or len(all_of) != b - a)


if __name__ == "__main__":
    sys.exit(main())
