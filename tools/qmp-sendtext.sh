#!/usr/bin/env bash
# tools/qmp-sendtext.sh -- type text on the VM's virtio keyboard over QMP
# (G-4; the ls-gfx graphical-input leg). Sends per-char key press+release
# `input-send-event`s UN-TARGETED (no `device=`), so QEMU routes them to the
# console's input -- which under `-nographic` reaches the PCI keyboard
# tapestryd owns (device-targeting needs a QemuConsole binding that
# -nographic does not create; the un-targeted route is the one that
# delivers). The keystrokes enter tapestryd -> Aurora -> /dev/consfeed ->
# the LS-8 line discipline, exactly as a human at the graphical console. A
# trailing newline in TEXT sends Enter ("ret").
#
#   tools/qmp-sendtext.sh [-s QMP_SOCK] "whoami\n"
#   tools/qmp-sendtext.sh [-s QMP_SOCK] -k "meta_l+left"
#   tools/qmp-sendtext.sh [-s QMP_SOCK] -c "alt+p" "typed after the chord"
#   tools/qmp-sendtext.sh [-s QMP_SOCK] -p "abs 16000 16000"
#   tools/qmp-sendtext.sh [-s QMP_SOCK] -p "btn left down|up"
#   tools/qmp-sendtext.sh [-s QMP_SOCK] -p "wheel up|down"
#   tools/qmp-sendtext.sh [-s QMP_SOCK] -p "dblclick left|right|middle"
#   tools/qmp-sendtext.sh [-s QMP_SOCK] -p "drag left X0 Y X1 N MS"
#
# Printable US-ASCII and '\n' (Enter): uppercase letters and the shifted
# punctuation go under a held shift (the SHIFTED table). Anything else -- a
# tab, a '\r', a non-ASCII character -- is a hard error, not a silent skip.
# -k sends a chord: '+'-separated qcodes pressed in order, released in
# reverse (the G-6c Super-chord leg; qcodes pass through verbatim, e.g.
# meta_l, shift, left/right/up/down, letters). A trailing @MS holds the
# chord down for MS milliseconds first: -k "ctrl+alt+f10@6500". A trailing *N
# sends the last key's press N times more, 30 ms apart, as a keyboard that is
# held does it: -k "meta_l+h*8". Several, with spaces between them, go one
# after the other in the SAME QMP session. `wheel-up` and `wheel-down` are keys
# here too: one notch, 60 ms at most from the key before or behind it.
# -c CHORD types TEXT after one chord in the SAME QMP session, so nothing but
# the pacing lies between them (two processes put a start-up between them).
# -p sends ONE pointer op to the virtio tablet (G-7c): `abs X Y` moves
# (QEMU's absolute axis range is 0..32767, scaled by the guest to the
# display), `btn left|right|middle down|up` clicks, `wheel up|down`
# scrolls one notch. THYLACINE_QMP_PACE_MS sets the gap between typed characters (default 30).
# THYLACINE_QMP_TIMES=<file> writes when each typed character was sent, one to a line, in
# milliseconds since 1970: for a scenario that has to know what was typed while something ran.
# THYLACINE_QMP_GO=<file> has it type once that file is there. It is connected, and the file
# of the times is made, before it waits: from then on the first key takes no start-up.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

sock="${THYLACINE_QMP_SOCK:-$REPO_ROOT/build/qmp.sock}"
mode="text"
prechord=""

while getopts "s:kphc:" opt; do
    case "$opt" in
        s) sock="$OPTARG" ;;
        c) [[ -n "$OPTARG" ]] || { echo "qmp-sendtext: -c needs a chord" >&2; exit 2; }
           prechord="$OPTARG" ;;
        k) mode="chord" ;;
        p) mode="pointer" ;;
        *) echo "usage: qmp-sendtext.sh [-s SOCK] [-k|-p|-c CHORD] TEXT|CHORD|PTR" >&2; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[[ $# -eq 1 ]] || { echo "usage: qmp-sendtext.sh [-s SOCK] [-k|-p|-c CHORD] TEXT|CHORD|PTR" >&2; exit 2; }
[[ -z "$prechord" || "$mode" == text ]] || { echo "qmp-sendtext: -c goes with text only" >&2; exit 2; }

exec python3 - "$sock" "$mode" "$1" "$prechord" <<'PYEOF'
import json, os, socket, sys, time

sock_path, mode, text = sys.argv[1], sys.argv[2], sys.argv[3]

QCODE = {**{c: c for c in "abcdefghijklmnopqrstuvwxyz"},
         **{c: c for c in "0123456789"},
         " ": "spc", "-": "minus", ".": "dot", "/": "slash", "\n": "ret",
         ";": "semicolon", ",": "comma", "=": "equal", "'": "apostrophe",
         "[": "bracket_left", "]": "bracket_right", "\\": "backslash",
         "`": "grave_accent"}
# Shifted characters: the SAME qcode under a held shift (the compositor's
# keymap resolves the rune from keycode + shift, keymap.rs); uppercase
# letters likewise. US layout, like the unshifted table above.
SHIFTED = {**{c.upper(): c for c in "abcdefghijklmnopqrstuvwxyz"},
           ">": "dot", "<": "comma", ":": "semicolon", "_": "minus",
           '"': "apostrophe", "?": "slash", "+": "equal", "{": "bracket_left",
           "}": "bracket_right", "|": "backslash", "~": "grave_accent",
           "!": "1", "@": "2", "#": "3", "$": "4", "%": "5", "^": "6",
           "&": "7", "*": "8", "(": "9", ")": "0"}

s = None
buf = b""


def connect():
    """(Re)open the QMP session. QEMU serves ONE client per monitor socket, so
    a helper that sleeps with the connection open blocks every other QMP user
    (a screenshot, another key) for the whole sleep: the held chord drops the
    connection while it waits and reopens it to release."""
    global s, buf
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10)
    s.connect(sock_path)
    buf = b""
    msg()  # greeting
    cmd("qmp_capabilities")



def msg():
    global buf
    while True:
        nl = buf.find(b"\n")
        if nl >= 0:
            line = buf[:nl].strip()
            buf = buf[nl + 1:]
            if not line:
                continue
            return json.loads(line)
        chunk = s.recv(65536)
        if not chunk:
            raise RuntimeError("QMP EOF")
        buf += chunk


def cmd(name, **args):
    m = {"execute": name}
    if args:
        m["arguments"] = args
    s.sendall((json.dumps(m) + "\n").encode())
    while True:
        r = msg()
        if "event" in r:
            continue
        if "error" in r:
            raise RuntimeError(f"{name}: {r['error'].get('desc')}")
        return r


def key(qcode, down):
    if qcode in ("wheel-up", "wheel-down"):
        return send_events([{"type": "btn", "data": {"down": down, "button": qcode}}])
    cmd("input-send-event",
        events=[{"type": "key",
                 "data": {"down": down,
                          "key": {"type": "qcode", "data": qcode}}}])


def send_events(events):
    cmd("input-send-event", events=events)


def chord(codes, hold_ms=0, repeats=0):
    # Whatever went down comes up, even when a later qcode is refused. A
    # release that fails fails the helper, unless an earlier failure is
    # already on its way out; with no session (the reconnect after a hold
    # failed) there is nothing to release on, so the held keys are named.
    pressed = []
    connected = True
    failure = None
    try:
        for q in codes:
            key(q, True)
            pressed.append(q)
            time.sleep(0.03)
        for _ in range(repeats):
            key(codes[-1], True)
            time.sleep(0.03)
        if hold_ms:
            s.close()
            connected = False
            time.sleep(hold_ms / 1000.0)
            connect()
            connected = True
    except BaseException as e:
        failure = e
        raise
    finally:
        released = None
        if not connected:
            if pressed:
                print("qmp-sendtext: no QMP session to release " + " ".join(pressed) + " on",
                      file=sys.stderr)
        else:
            for q in reversed(pressed):
                try:
                    key(q, False)
                except Exception as e:
                    if released is None:
                        released = e
                time.sleep(0.03)
        if released is not None and failure is None:
            raise released


connect()
if mode == "pointer":
    parts = text.split()
    if parts and parts[0] == "abs" and len(parts) == 3:
        x, y = int(parts[1]), int(parts[2])
        send_events([
            {"type": "abs", "data": {"axis": "x", "value": x}},
            {"type": "abs", "data": {"axis": "y", "value": y}},
        ])
    elif parts and parts[0] == "btn" and len(parts) == 3 and \
            parts[1] in ("left", "right", "middle") and parts[2] in ("down", "up"):
        send_events([{"type": "btn",
                      "data": {"down": parts[2] == "down", "button": parts[1]}}])
    elif parts and parts[0] == "dblclick" and len(parts) == 2 and \
            parts[1] in ("left", "right", "middle"):
        # Two clicks in one QMP session, milliseconds apart -- the guest's
        # double-click window (HALCYON-INSTRUMENT 9.2) is far wider than one
        # process spawn per edge could promise under load.
        for down in (True, False, True, False):
            send_events([{"type": "btn",
                          "data": {"down": down, "button": parts[1]}}])
    elif parts and parts[0] == "wheel" and len(parts) == 2 and \
            parts[1] in ("up", "down"):
        b = "wheel-up" if parts[1] == "up" else "wheel-down"
        send_events([{"type": "btn", "data": {"down": True, "button": b}}])
        send_events([{"type": "btn", "data": {"down": False, "button": b}}])
    elif parts and parts[0] == "drag" and len(parts) == 7 and \
            parts[1] in ("left", "right", "middle"):
        # A held-button drag in ONE QMP session: press at (X0, Y), then N
        # moves alternating between X1 and X0 at MS ms apart, then release
        # where the last move left the pointer. One process per move would
        # spend the step budget on spawns and make the rate the host's, not
        # the scenario's (the dblclick reasoning, for a long drag).
        b = parts[1]
        x0, y, x1, n, ms = (int(v) for v in parts[2:])
        send_events([
            {"type": "abs", "data": {"axis": "x", "value": x0}},
            {"type": "abs", "data": {"axis": "y", "value": y}},
        ])
        time.sleep(0.2)
        send_events([{"type": "btn", "data": {"down": True, "button": b}}])
        time.sleep(0.2)
        for i in range(n):
            send_events([{"type": "abs",
                          "data": {"axis": "x", "value": x1 if i % 2 == 0 else x0}}])
            time.sleep(ms / 1000.0)
        send_events([{"type": "btn", "data": {"down": False, "button": b}}])
    elif parts and parts[0] == "rel" and len(parts) == 3:
        # Routed to the relative device (virtio-mouse) uniquely: the
        # tablet's handler masks BTN|ABS only, so no targeting is needed.
        dx, dy = int(parts[1]), int(parts[2])
        send_events([
            {"type": "rel", "data": {"axis": "x", "value": dx}},
            {"type": "rel", "data": {"axis": "y", "value": dy}},
        ])
    else:
        print(f"qmp-sendtext: bad pointer op {text!r}", file=sys.stderr)
        sys.exit(1)
    print(f"qmp-sendtext: pointer {text!r}")
    sys.exit(0)
if mode == "chord":
    # CHORD@MS holds the whole chord for MS milliseconds before releasing it
    # (the held-attention leg: a chord kept down past the seat's deadline).
    chords = []
    for one in text.split():
        one, at, ms = one.partition("@")
        one, star, n = one.partition("*")
        if at and not ms.isdigit() or star and not n.isdigit():
            print(f"qmp-sendtext: bad hold {ms or n!r}", file=sys.stderr)
            sys.exit(1)
        chords.append(([c for c in one.split("+") if c], int(ms) if at else 0, int(n) if star else 0))
    if not chords or not all(codes for codes, _, _ in chords):
        print("qmp-sendtext: empty chord", file=sys.stderr)
        sys.exit(1)
    for codes, hold_ms, repeats in chords:
        chord(codes, hold_ms, repeats)
    print(f"qmp-sendtext: chorded {text!r}")
    sys.exit(0)
text = text.replace("\\n", "\n")
PACE_S = int(os.environ.get("THYLACINE_QMP_PACE_MS", "30")) / 1000.0
times = open(os.environ.get("THYLACINE_QMP_TIMES") or os.devnull, "w", buffering=1)
cue, until = os.environ.get("THYLACINE_QMP_GO"), time.monotonic() + 300
while cue and not os.path.exists(cue):
    if time.monotonic() > until:    # who was to give it has gone
        sys.exit("qmp-sendtext: no cue within 300 s")
    time.sleep(0.001)
prechord = sys.argv[4] if len(sys.argv) > 4 else ""
if prechord:
    codes = [c for c in prechord.split("+") if c]
    if not codes:
        print("qmp-sendtext: empty chord", file=sys.stderr)
        sys.exit(1)
    chord(codes)
    time.sleep(PACE_S)
for ch in text:
    q = QCODE.get(ch)
    shifted = q is None and ch in SHIFTED
    if shifted:
        q = SHIFTED[ch]
    if q is None:
        print(f"qmp-sendtext: unsupported char {ch!r}", file=sys.stderr)
        sys.exit(1)
    if shifted:
        key("shift", True)
    key(q, True)
    key(q, False)
    if shifted:
        key("shift", False)
    print(time.time_ns() // 1000000, file=times)
    time.sleep(PACE_S)  # keystroke pacing (the guest drains per FRAME tick)
print(f"qmp-sendtext: typed {text!r}")
PYEOF
