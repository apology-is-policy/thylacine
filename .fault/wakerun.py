"""wakerun2.py = wakerun.py, but the boot goes on after the first red, to see what a red test does to those behind it: "+n" and their names. wakerun.py <i> <n> <cpus>: part i of n of wakes.py's calls (or of the names in .fault/only), each switched off in a kernel of its own, under the whole suite. The unchanged kernel comes first; a test that is red there catches nothing."""
import os, pathlib, re, signal, subprocess, sys, time
i, n, cpus = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
L, K = "/usr/lib/llvm-22", "build/kernel"; os.makedirs("build/f", exist_ok=True)
only = pathlib.Path(".fault/only"); sh = lambda c, **k: subprocess.run(c, shell=True, stdin=subprocess.DEVNULL, **k).returncode
names = only.read_text().split() if only.exists() else [l.split()[0] for l in subprocess.check_output([sys.executable, "-B", ".fault/wakes.py", "list", "."], text=True).splitlines()]
print(len(names), "calls,", len(names[i::n]), "here", flush=True)
def build(tag):
    pathlib.Path(f"{K}/thylacine.bin").unlink(missing_ok=True)
    return sh(f"cmake --build {K} -j4 > build/f/{tag}.make 2>&1 && LLVM_PREFIX={L} tools/regen-halls-symtab.sh {K} >> build/f/{tag}.make 2>&1") == 0 and os.path.getsize(f"{K}/thylacine.bin") > 0
def boot(tag, base):
    log = f"build/f/{tag}.log"; t0 = time.time(); grew, size, first = t0, 0, None
    p = subprocess.Popen(["tools/run-vm.sh", "--cpus", cpus], stdin=subprocess.DEVNULL, stdout=open(log, "wb"), stderr=subprocess.STDOUT, start_new_session=True, env={**os.environ, "THYLACINE_ACCEL": "tcg", "THYLACINE_NO_SHARE": "1", "QEMU": "qemu-system-aarch64"})
    try:
        while True:
            time.sleep(1); now = time.time(); t = open(log, errors="replace").read().replace("\r", "")
            if len(t) != size: grew, size = now, len(t)
            parts = re.findall(r"\[test\] (\S+) \.\.\. ((?:(?!\[test\]).)*)", t, re.S); over = re.search(r"tests: \d+/\d+", t); red = {a: (re.search(r"FAIL: ([^\n]*)", r) or ["", "no word"])[1] for a, r in (parts if over else parts[:-1]) if not re.search(r"\bPASS\b", r)}
            new = {a: w for a, w in red.items() if base is not None and a not in base}; last = parts[-1][0] if parts else "(before the tests)"
            if new and first is None: first = f"{next(iter(new))} ({next(iter(new.values()))[:70]}) at {now - t0:.0f} s"
            said = lambda end: (first or "nothing red") + f"; {end}; +{max(len(new) - 1, 0)} " + "; ".join(f"{a} ({w[:70]})" for a, w in list(new.items())[1:12])
            over2 = re.search(r"tests: (\d+)/(\d+)", t)
            if first and over2: return "CAUGHT", said(f"the suite ended {over2[1]}/{over2[2]}"), red, now - t0
            if e := re.search(r"tests: (\d+)/(\d+)", t): return "NOT CAUGHT", f"{e[1]}/{e[2]} " + " ".join(re.findall(r"TOOK [^\n]*", t))[:200], red, now - t0
            if e := re.search(r"EXTINCTION: ([^\n]*)\n", t): return "CAUGHT", said(f"EXTINCTION in {last}: {e[1][:90]}"), red, now - t0
            if now - grew > 150 or now - t0 > 600: return "CAUGHT", said(f"IT STANDS in {last}"), red, now - t0
            if p.poll() is not None: return "QEMU ENDED", t[-200:], red, now - t0
    finally:
        try: os.killpg(p.pid, signal.SIGKILL)
        except ProcessLookupError: pass
        sh("pkill -9 qemu-system"); time.sleep(1)
if sh(f"cmake -S . -B {K} -DCMAKE_TOOLCHAIN_FILE=$PWD/cmake/Toolchain-aarch64-thylacine.cmake -DLLVM_PREFIX={L} -DLLD_PREFIX={L} -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTHYLACINE_SANITIZE= -DKERNEL_TESTS=ON -DTHYLACINE_NO_TICKLESS=OFF > build/cfg 2>&1") or not build("none"): print("BAD the control does not build"); sys.exit(1)
v, why, base, s = boot("none", None); print(f"control: {v} {why} {len(base)} red, {s:.0f} s", flush=True)
print("reds of the control:", "; ".join(f"{a} ({w[:90]})" for a, w in sorted(base.items())), flush=True)
if v != "NOT CAUGHT": sys.exit(1)
for k, name in enumerate(names[i::n]):
    sh("git checkout -q -- kernel arch"); q = subprocess.run([sys.executable, "-B", ".fault/wakes.py", "plant", ".", name], capture_output=True, text=True)
    if q.returncode: print("BAD", name, "not planted", q.stderr[-200:], flush=True); continue
    if not build(f"m{k}"):
        e = [l for l in open(f"build/f/m{k}.make", errors="replace") if "error" in l][:2]; print("BAD", name, "does not build:", " ".join(e)[:300].replace("\n", " "), flush=True); continue
    v, why, _, s = boot(f"m{k}", set(base)); print(f"{v} {name} | {q.stdout.strip()} | {why} | {s:.0f} s", flush=True)
print("END", i, n)
