#!/usr/bin/env python3
"""A guest goes on while its memory is taken from it and given back (qemu-patches, target/arm/hvf: a vCPU
that macOS holds at a store). hvf_renew_memory() makes all of it read-only for a moment, whatever the vCPUs
store just then, and macOS holds one too seldom for a test to wait for. So this one builds the same QEMU with
one difference, its watch renews the memory every MS milliseconds, and has our kernel run its own suite on it.

  macrunner/helper/test/renew.py <a guest's build directory> [<the helper's build directory>]   exit 0 pass, 1 fail
"""
import os, pathlib, re, shlex, shutil, signal, subprocess, sys, tempfile, time

HERE = pathlib.Path(__file__).resolve()
REPO = HERE.parents[3]
MS, CPUS, PATIENCE = 10, 4, 300
WATCH = "#define HVF_WATCH_NS    (100 * SCALE_MS)"
AGAIN = "    last = now;\n    timer_mod(hvf_watch_timer, now + next);"
RENEW = """    {
        static unsigned long n;
        hvf_renew_memory();
        if (++n % 100 == 0) {
            fprintf(stderr, "[renewed %lu times]\\n", n);
        }
    }
"""


def once(text, old, new):
    if text.count(old) != 1:
        sys.exit(f"FAIL: hvf.c has {text.count(old)} times: {old}")
    return text.replace(old, new)


def build(out, work):
    made, tools = out / "src/qemu/_build", out / "tools/bin/ninja"
    env = dict(os.environ, SDKROOT=subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip())
    run = lambda what, **how: subprocess.run(what, cwd=made, env=env, check=True, **how)
    steps = subprocess.check_output([tools, "-C", made, "-t", "commands", "qemu-system-aarch64"], text=True).splitlines()
    [compile_] = [shlex.split(s) for s in steps if s.rstrip().endswith("target/arm/hvf/hvf.c")]
    [link] = [s for s in steps if re.search(r" -o qemu-system-aarch64(-unsigned)? ", s)]
    source = (made / compile_[-1]).resolve()
    text = once(source.read_text(), WATCH, f"#define HVF_WATCH_NS    ({MS} * SCALE_MS)")
    (work / "hvf.c").write_text(once(text, AGAIN, RENEW + AGAIN))
    at = compile_.index("-o") + 1
    usual, compile_[at], compile_[-1] = compile_[at], str(work / "hvf.o"), str(work / "hvf.c")
    compile_[compile_.index("-MF") + 1] = str(work / "hvf.d")
    run(compile_ + ["-iquote", str(source.parent)])
    qemu = work / "qemu-system-aarch64"
    link = once(link, f" {usual} ", f" {work}/hvf.o ")
    run(re.sub(r" -o qemu-system-aarch64\S* ", f" -o {qemu} ", link), shell=True)
    # Its libraries are the service's: the prefix they were built for is on no disk.
    libraries, change = out / "helper/thylacine-vmm.xpc/Contents/Frameworks", []
    for line in subprocess.check_output(["otool", "-l", qemu], text=True).split("Load command")[1:]:
        what = re.search(r"cmd (LC_LOAD_DYLIB|LC_RPATH)\n.*?\n +(?:name|path) (.*) \(offset", line, re.S)
        if what and what[1] == "LC_RPATH":
            change += ["-delete_rpath", what[2]]
        elif what and (libraries / os.path.basename(what[2])).exists():
            change += ["-change", what[2], "@rpath/" + os.path.basename(what[2])]
    run(["install_name_tool", *change, "-add_rpath", libraries, qemu], stderr=subprocess.DEVNULL)
    run(["codesign", "--force", "--sign", "-", "--entitlements", HERE.parents[1] / "helper.entitlements", qemu],
        stderr=subprocess.DEVNULL)
    return qemu


def suite(qemu, guest, work):
    shutil.copytree(REPO / "tools", work / "tools", symlinks=True)
    (work / "build/fixtures").mkdir(parents=True)
    for name in ("kernel", "ramfs.cpio", "disk.img", "fixtures/pool.img", "fixtures/system.key", "fixtures/system.img"):
        if name == "fixtures/system.img" and not (guest / name).exists():
            continue    # an image of before the system's files had a disk
        subprocess.run(["cp", "-cR", guest / name, work / "build" / name], check=True)
    log = work / "log"
    env = dict(os.environ, THYLACINE_QEMU=str(qemu), THYLACINE_ACCEL="hvf")
    began = time.monotonic()
    with open(log, "wb") as out:
        vm = subprocess.Popen([work / "tools/run-vm.sh", "--no-share", "--cpus", str(CPUS)], env=env, stdin=subprocess.DEVNULL,
                              stdout=out, stderr=subprocess.STDOUT, start_new_session=True)
    over = re.compile(rb"^EXTINCTION:|^Thylacine boot OK", re.M)
    while vm.poll() is None and time.monotonic() - began < PATIENCE and not over.search(log.read_bytes()):
        time.sleep(0.5)
    took = time.monotonic() - began
    if vm.poll() is None:
        os.killpg(vm.pid, signal.SIGTERM)
    vm.wait()
    said = log.read_text(errors="replace").replace("\r", "")
    verdict = re.findall(r"^  tests: (\d+)/(\d+) PASS", said, re.M)
    times = [int(n) for n in re.findall(r"\[renewed (\d+) times\]", said)]
    if not verdict or verdict[0][0] != verdict[0][1] or not re.search(r"^Thylacine boot OK", said, re.M):
        last = [l for l in said.splitlines() if re.search(r"FAIL|EXTINCTION|error", l)][:4] or said.splitlines()[-4:]
        print(f"FAIL: after {took:.0f} s and {times[-1:]} renewals:", *last, sep="\n  ")
        return False
    # Half of what the clock allows: less, and the guest was spared.
    if not times or times[-1] < took * 1000 / MS / 2:
        print(f"FAIL: renewed {times[-1:]} times in {took:.0f} s")
        return False
    print(f"PASS: {verdict[0][0]} tests of the kernel and a whole boot in {took:.0f} s, the memory renewed {times[-1]} times")
    return True


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    guest = pathlib.Path(sys.argv[1]).resolve()
    out = pathlib.Path(sys.argv[2] if len(sys.argv) > 2 else os.environ.get("THYLACINE_MACRUNNER_BUILD", REPO / "build/macrunner")).resolve()
    with tempfile.TemporaryDirectory() as work:
        work = pathlib.Path(work).resolve()
        if os.environ.get("KEEP"):
            work = pathlib.Path(os.environ["KEEP"]).resolve(); work.mkdir()
        good = suite(build(out, work), guest, work)
    sys.exit(0 if good else 1)
