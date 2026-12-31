#!/usr/bin/env python3
# test-serial-bridge.py -- the #78 relay property tests (host-only; no QEMU).
#
# TWO properties, both host-only and fast, so this runs as a test-interactive.sh
# preflight: the relay is the carrier every LS-CI scenario depends on, and a
# harness that fails OPEN is the #74 lesson.
#
# ---------------------------------------------------------------------------
# Property 1 (the original #78 differential): no guest back-pressure.
#
# Proves the property the LS-CI relay MUST have: it drains the guest serial
# socket PROMPTLY even when the expect reader is stalled, so it never
# back-pressures the guest. A back-pressured guest hits the kernel #75 console
# TX-deadline and DROPS output (kernel/cons.c:518-542) -- silently losing the
# very completion token expect waits for, which surfaces as `stdout-broken`
# (the #78 flake; the guest is exonerated every time).
#
# Setup: a fake QEMU (a burst-blasting AF_UNIX server) <-> the relay under test
# <-> a PAUSED stdout reader (a pipe we hold and never read). We measure how
# many bytes the fake QEMU can push before its socket would block.
#   - A SPOOLING relay drains the socket into its own buffer continuously, so
#     the fake QEMU pushes the WHOLE burst.
#   - A BLOCKING-WRITE relay stalls on the paused pipe and stops draining, so
#     the fake QEMU stalls after ~one pipe + socket buffer (a few * 64 KiB).
#
# ---------------------------------------------------------------------------
# Property 2: the exit record DISCRIMINATES.
#
# `stdout-broken` is the relay's NORMAL end-of-session reason (a passing scenario
# ends with expect exiting, which closes the read end). So on a FAILING attempt
# the bare string carries almost no information -- yet it was read as a diagnosis
# across three sessions of #78. The relay must therefore split the two cases by
# whether expect had closed STDIN first (its teardown signal):
#     expect tearing down -> `stdout-broken`       (benign, expected)
#     expect still ALIVE   -> `stdout-broken-live`  (the anomaly worth chasing)
# This test drives both cases and fails if they do not separate -- i.e. it pins
# the discriminator as non-vacuous, so it cannot silently collapse back into one
# uninformative string.
#
# Usage: test-serial-bridge.py [path-to-relay]   (defaults to the sibling relay)
# Exit 0 = PASS (both properties), 1 = FAIL.

import atexit
import errno
import os
import re
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

RELAY = sys.argv[1] if len(sys.argv) > 1 else \
    os.path.join(os.path.dirname(os.path.abspath(__file__)), "serial-bridge.py")
BURST = 4 * 1024 * 1024   # 4 MiB -- >> any pipe/socket buffer
PAYLOAD = b"A" * 65536


def scratch(prefix):
    d = tempfile.mkdtemp(prefix=prefix)
    atexit.register(shutil.rmtree, d, ignore_errors=True)
    return d


def measure_pushed():
    d = scratch("sbtest-")
    sockpath = os.path.join(d, "q.sock")
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(sockpath)
    srv.listen(1)

    # The relay's stdout goes into a pipe whose read end WE hold and NEVER read
    # -- a permanently-stalled expect reader.
    rd, wr = os.pipe()
    proc = subprocess.Popen(
        [sys.executable, RELAY, sockpath],
        stdin=subprocess.DEVNULL, stdout=wr, stderr=subprocess.PIPE,
    )
    os.close(wr)  # the relay owns the write end now

    conn, _ = srv.accept()
    conn.setblocking(False)

    # Pace the sender to the relay's ACTUAL drain rate: wait for the socket to
    # become writable (no fixed sleep, which would rate-limit the sender itself).
    # A spooling relay keeps the socket writable (it drains continuously); a
    # blocking-write relay leaves it permanently full, so writability never
    # returns and we stall at the initial fill.
    pushed = 0
    deadline = time.monotonic() + 8.0
    while pushed < BURST and time.monotonic() < deadline:
        _, writable, _ = select.select([], [conn], [], 0.5)
        if not writable:
            continue  # relay isn't draining -- socket stays full (blocking relay)
        try:
            n = conn.send(PAYLOAD[: min(len(PAYLOAD), BURST - pushed)])
            pushed += n
        except BlockingIOError:
            pass

    conn.close()
    srv.close()
    proc.terminate()
    try:
        proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        proc.kill()
    os.close(rd)
    return pushed


def run_exit_case(stdin_open: bool) -> str:
    # Drive the relay to a BrokenPipeError on stdout with expect either still
    # alive (stdin held open) or tearing down (stdin closed first), and return
    # its stderr exit record.
    d = scratch("sbtest-exit-")
    sockpath = os.path.join(d, "q.sock")
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(sockpath)
    srv.listen(1)

    out_rd, out_wr = os.pipe()   # relay stdout; we hold the read end
    in_rd, in_wr = os.pipe()     # our write end feeds the relay's stdin
    proc = subprocess.Popen(
        [sys.executable, RELAY, sockpath],
        stdin=in_rd, stdout=out_wr, stderr=subprocess.PIPE,
    )
    os.close(out_wr)
    os.close(in_rd)

    conn, _ = srv.accept()
    conn.send(b"hello-from-guest\n")   # one successful stdout write first
    time.sleep(0.4)
    os.read(out_rd, 4096)

    if not stdin_open:
        os.close(in_wr)               # expect closes stdin (teardown signal)
        time.sleep(0.4)               # let the relay observe the EOF

    os.close(out_rd)                  # the reader vanishes
    time.sleep(0.3)
    conn.send(b"more-after-reader-gone\n")   # force the next stdout write

    try:
        _, err = proc.communicate(timeout=8)
    except subprocess.TimeoutExpired:
        proc.kill()
        _, err = proc.communicate()
    if stdin_open:
        os.close(in_wr)
    conn.close()
    srv.close()
    return err.decode().strip()


def run_stall_case(stop_s: float) -> str:
    # Property 3 (#125): drive the relay OFF-CPU for `stop_s` and read back its
    # own record. SIGSTOP is the exact condition that freezes the VM in the wild
    # -- a relay that is not running is not draining QEMU's serial socket, whose
    # capacity is only 8192 bytes (macOS; governed by QEMU's SO_SNDBUF, which we
    # cannot raise from this side). stop_s=0 is the CONTROL.
    d = scratch("sbtest-stall-")
    sockpath = os.path.join(d, "q.sock")
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(sockpath)
    srv.listen(1)

    out_rd, out_wr = os.pipe()
    proc = subprocess.Popen(
        [sys.executable, RELAY, sockpath],
        stdin=subprocess.DEVNULL, stdout=out_wr, stderr=subprocess.PIPE,
    )
    os.close(out_wr)

    conn, _ = srv.accept()
    conn.send(b"boot-line-from-guest\n")
    time.sleep(0.5)
    os.read(out_rd, 4096)

    if stop_s > 0:
        proc.send_signal(signal.SIGSTOP)
        time.sleep(stop_s)          # nothing drains the socket in this window
        proc.send_signal(signal.SIGCONT)
        time.sleep(0.5)             # let the resumed loop notice the gap

    conn.close()                    # socket EOF -> the relay exits with its record
    srv.close()
    try:
        _, err = proc.communicate(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        _, err = proc.communicate()
    os.close(out_rd)
    return err.decode().strip()


LISTEN = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                      "serial-listen.py")

# Runs UNDER serial-listen.py, so it inherits the listening socket and stands in
# for qemu. It writes into the accepted connection until that write would block:
# the total it reaches IS the capacity a stalled console reader buys the guest
# before qemu's serial write blocks and the whole VM suspends (#125).
# {SERIALFD} is substituted by serial-listen.py -- keep this a plain string.
_WRITER_PROG = (
    "import errno,socket,sys\n"
    "s=socket.socket(fileno={SERIALFD})\n"
    "c,_=s.accept()\n"
    "c.setblocking(False)\n"
    "t=0\n"
    "b=b'x'*65536\n"
    "while True:\n"
    "    try: t+=c.send(b)\n"
    "    except BlockingIOError: break\n"
    "    except OSError as e:\n"
    "        if e.errno==errno.ENOBUFS: sys.exit(errno.ENOBUFS)\n"
    "        raise\n"
    "sys.stdout.write(str(t))\n"
)
# macOS can be short of network memory for a moment, for the whole machine
# (`netstat -m`, "requests for memory denied"). A send then fails with ENOBUFS,
# which says nothing of the buffer that is measured: it is measured again.
_NO_MEMORY_TRIES = 5
_NO_MEMORY_REST_S = 2.0


def measure_capacity(sndbuf: int) -> int:
    """Bytes a non-reading peer can absorb, with the listener at `sndbuf`."""
    for n in range(1, _NO_MEMORY_TRIES + 1):
        got = _measure_capacity_once(sndbuf)
        if got is not None:
            return got
        print(f"[4] sndbuf {sndbuf}: the host had no network memory (ENOBUFS), "
              f"measurement {n} of {_NO_MEMORY_TRIES}")
        if n < _NO_MEMORY_TRIES:
            time.sleep(_NO_MEMORY_REST_S)
    print(f"[4] sndbuf {sndbuf}: NO READING -- ENOBUFS each time")
    return -1


def _measure_capacity_once(sndbuf: int):
    """The same, once: -1 for no reading, None where the host was out of
    network memory."""
    # /tmp, not tempfile.gettempdir(): AF_UNIX paths cap at 104 bytes and
    # macOS's per-user temp dir is long enough to blow that on its own.
    path = f"/tmp/lsci-cap-{os.getpid()}-{sndbuf}.sock"
    # A file left by an earlier process of the same pid would be "seen" before
    # the listener exists; lib.exp deletes its path before booting for the same
    # reason.
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass
    proc = subprocess.Popen(
        [sys.executable, LISTEN, "--sock", path, "--sndbuf", str(sndbuf),
         "--", sys.executable, "-c", _WRITER_PROG],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        for _ in range(100):
            if os.path.exists(path):
                break
            time.sleep(0.05)
        else:
            print(f"[4] the listener never published {path}")
            return -1
        peer = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        # No retry: the path is published only once it listens, so a refused
        # connect here means the listener is gone -- a failure, not a wait.
        peer.connect(path)
        try:
            # Deliberately never read: that is the condition being measured.
            out, err = proc.communicate(timeout=30)
        finally:
            peer.close()
        text = out.decode(errors="replace").strip()
        if proc.returncode == 0 and text.isdigit():
            return int(text)
        if proc.returncode == errno.ENOBUFS:
            return None
        # A writer that died before its count measured nothing; reading its
        # empty output as 0 bytes would blame the buffer for the crash.
        why = err.decode(errors="replace").strip().splitlines()
        print(f"[4] sndbuf {sndbuf}: NO READING -- the measurement exited "
              f"rc={proc.returncode}, stdout {text[:40]!r}, "
              f"stderr {why[-1] if why else 'empty'!r}")
        return -1
    finally:
        if proc.poll() is None:
            proc.kill()
        try:
            os.unlink(path)
        except FileNotFoundError:
            pass


_ACCEPT_ONE = (
    "import socket\n"
    "s=socket.socket(fileno={SERIALFD})\n"
    "c,_=s.accept()\n"
    "c.close()\n"
)


def connect_at_first_sight(hold: float):
    """Poll for serial-listen.py's path and connect the instant it appears,
    with bind and listen `hold` seconds apart. Returns (outcome, seconds from
    spawn to first sight)."""
    path = f"/tmp/lsci-pub-{os.getpid()}.sock"
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass
    t0 = time.monotonic()
    proc = subprocess.Popen(
        [sys.executable, LISTEN, "--sock", path, "--hold-before-listen", str(hold),
         "--", sys.executable, "-c", _ACCEPT_ONE],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        while not os.path.exists(path):
            if time.monotonic() - t0 > hold + 10:
                return "never-published", None
            time.sleep(0.002)
        seen = time.monotonic() - t0
        peer = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            peer.connect(path)
        except ConnectionRefusedError:
            return "refused", seen
        finally:
            peer.close()
        return "connected", seen
    finally:
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        try:
            os.unlink(path)
        except FileNotFoundError:
            pass


def _field(record: str, name: str):
    m = re.search(rf"\b{name}=([0-9.]+)", record)
    return float(m.group(1)) if m else None


def main():
    pushed = measure_pushed()
    # A spooling relay accepts essentially the whole burst; a blocking one stalls
    # at a few buffers. Half the burst is a wide, unambiguous threshold.
    spool_ok = pushed >= BURST // 2
    print(f"[1] relay={os.path.basename(RELAY)} pushed={pushed} of {BURST} "
          f"({'spooled' if spool_ok else 'BACK-PRESSURED'})")

    live = run_exit_case(stdin_open=True)
    tear = run_exit_case(stdin_open=False)
    # The trailing space pins `stdout-broken` exactly -- without it the benign
    # case would also match the `-live` string and the check would be vacuous.
    exit_ok = ("stdout-broken-live" in live) and ("reason=stdout-broken " in tear)
    print(f"[2] expect-alive    -> {live}")
    print(f"[2] expect-teardown -> {tear}")
    print(f"[2] exit record {'DISCRIMINATES' if exit_ok else 'IS VACUOUS'}")

    STOP_S = 2.5
    stalled = run_stall_case(STOP_S)
    quiet = run_stall_case(0.0)
    # The CONTROL is what makes this non-vacuous: a detector that always fired
    # would "pass" the stalled arm while saying nothing. Demand both directions.
    n_stall, max_stall = _field(stalled, "stalls"), _field(stalled, "max_stall")
    n_quiet = _field(quiet, "stalls")
    stall_ok = (n_stall is not None and n_stall >= 1
                and max_stall is not None and max_stall >= STOP_S * 0.7
                and "bridge STALL" in stalled      # survives a kill (immediate)
                and n_quiet == 0)                  # and does not fire spuriously
    print(f"[3] stopped {STOP_S}s -> stalls={n_stall} max_stall={max_stall}")
    print(f"[3] never stopped -> stalls={n_quiet}")
    print(f"[3] stall report {'DETECTS + CONTROLS' if stall_ok else 'IS BROKEN'}")

    # [4] The capacity serial-listen.py buys. A stalled reader suspends the
    # guest once qemu's serial write blocks, so this number IS the harness's
    # tolerance for a host hiccup. The NARROW arm is the control: it proves we
    # are measuring the setting we set rather than something ambient -- and it
    # is also the pre-#125 behaviour, so the gap between the two arms is the
    # whole value of the fix, asserted rather than assumed.
    cap_wide = measure_capacity(8 << 20)
    cap_narrow = measure_capacity(8192)
    for label, cap in (("8 MiB", cap_wide), ("8 KiB", cap_narrow)):
        got = f"{cap} bytes absorbed" if cap >= 0 else "no reading"
        print(f"[4] listener sndbuf {label} -> {got}" + (" (control)" if label == "8 KiB" else ""))
    # serial-listen.py's mechanism (widen the LISTENER's SO_SNDBUF, inherited by
    # QEMU's write socket) governs capacity on BSD/macOS. On Linux, AF_UNIX flow
    # control is governed by the RECEIVER's SO_RCVBUF instead (capped at
    # net.core.rmem_max, ~208 KiB), so the sndbuf widening is inert here -- exactly
    # as serial-listen.py's own header documents ("Linux caps at net.core.wmem_max
    # ... LS-CI uses the pty transport off Darwin anyway"). That does NOT weaken
    # the real run: serial-bridge.py drains the socket NON-BLOCKING and spools at
    # the application level ([1] above, which passes on Linux), so the app spool --
    # not the OS socket buffer -- is the real burst-absorber. The OS-buffer arm is
    # therefore a macOS-specific safety-margin check: strict on Darwin, informational
    # on Linux (where the preflight rests on [1]-[3] + the spool). A fuller Linux
    # win (reader SO_RCVBUF + a raised rmem_max) is a noted follow-up, not needed
    # for correctness.
    if cap_wide < 0 or cap_narrow < 0:
        cap_ok = sys.platform != "darwin"
        print("[4] console capacity NOT MEASURED (the reason is above)")
    elif sys.platform == "darwin":
        cap_ok = cap_wide >= (1 << 20) and cap_narrow <= (128 << 10)
        print(f"[4] console capacity {'WIDENS + CONTROLS' if cap_ok else 'IS BROKEN'}")
    else:
        cap_ok = True
        print(f"[4] console capacity OS-buffer ~{cap_wide}B "
              f"(non-Darwin: AF_UNIX is rcvbuf-governed; real capacity is the [1] app spool -- informational)")

    # [5] The listener's path appears only once it listens. Waiters connect the
    # moment it exists (lib.exp then starts the relay); a refused connect there
    # reads as a qemu that died at startup. The hold is the control: it opens
    # the bind-to-listen window for long enough that a listener publishing at
    # bind() is refused every time, and first sight after the hold shows the
    # window was really open rather than too short to hit.
    HOLD_S = 0.5
    outcome, seen = connect_at_first_sight(HOLD_S)
    pub_ok = outcome == "connected" and seen is not None and seen >= HOLD_S * 0.7
    print(f"[5] bind and listen {HOLD_S}s apart -> {outcome} at first sight "
          f"({'-' if seen is None else f'{seen:.2f}'}s after spawn)")
    print(f"[5] listener path {'PUBLISHED ONLY ONCE LISTENING' if pub_ok else 'PUBLISHED EARLY'}")

    ok = spool_ok and exit_ok and stall_ok and cap_ok and pub_ok
    # Name the subject. A bare "PASS" here is indistinguishable from a SCENARIO
    # verdict, and it prints immediately above the scenario run -- which is
    # exactly how a mistyped `test-interactive.sh ls-3` (the real names are
    # ls-3a/3b/3c) got read as a scenario that passed, when the run had in fact
    # stopped at "scenario not found" and exited 2. The caller keys on the exit
    # code, not on this string, so it is safe to change but must stay specific.
    print("PASS: serial-bridge preflight" if ok else "FAIL: serial-bridge preflight")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
