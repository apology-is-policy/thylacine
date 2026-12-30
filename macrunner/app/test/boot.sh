#!/usr/bin/env bash
# A guest of ours in the app as it is given to a person: Thylacine.app starts the machine in its hidden
# helper, and what becomes of the helper, the app and their files is looked at from outside.
#   boot      the guest boots, its display comes up at the size the window told, and its picture is
#             in the window at that size; its line to the Mac is up; macOS has run it as it runs an
#             app, and not as work in the background; SIGTERM ends the app as Quit does: the guest saves,
#             shuts down and powers off, and the helper and the line's directory go with the app. The
#             guest's console is in the log. Every leg with a guest that has booted ends so;
#   hidden    the app is hidden as Command-H does it, and the guest boots no slower: macOS puts an app that
#             nobody sees, and its helper, in the background after some 40 s, unless the app asks it not to;
#   gl        the same guest drawing by OpenGL (--gl): its frames come on surfaces and nothing copies
#             them, and the picture is the one the guest draws without, the right way up and with its
#             colours in their places;
#   gl-memory the same where a frame cannot come on a surface: it comes through memory;
#   restart   the helper is killed: the app says that the machine stopped and asks, Restart is pressed, and
#             the second guest boots, is shown, and is not run in the background either;
#   stopped   the same with nobody to answer: the app ends with 3, soon, and says why. With a question
#             that nobody has answered yet, SIGHUP ends it as Quit does;
#   orphan    the app is killed: the helper ends by itself, and the next app removes what the killed one
#             left in the temporary directory. SIGINT ends that one as Quit does, and a second one at once: its
#             guest is not up yet;
#   twice     a second app on the same disk is refused in QEMU's words, and the first one goes on, its logs
#             where they were. The first is a person's run, with no end of its own, and SIGTERM is its
#             Quit too;
#   refused   a disk that cannot be opened: the app says so and ends with 1, and leaves nothing. SIGINT
#             ends the one that says it to a person, in an alert, too;
#   full      the guest's disk is on a volume with no room left: the app says that the machine is paused.
#             SIGTERM ends one that is; another is told to go on before there is room, and is paused still,
#             and once there is, and boots;
#   lost      the helper is killed while the app asks about a full disk: it says that the machine stopped,
#             and asks about that. The question that went has not been answered with Quit;
#   deaf      a guest that does not shut down when it is asked: the app waits for 20 s and cuts its power;
#             with somebody to answer it asks, waits as long again when it is told to, and asks again; and a
#             second signal does not wait;
#   stuck     a guest whose shutdown stands still, as its console says: the app says why at once and cuts its
#             power; with somebody to answer it presses the guest's button when it is told to, and says it again;
#   off       a guest that powers off closes the app;
#   line      no machine and no window, the line to the Mac alone: SIGTERM ends it as any program;
#   snarf     the same line with a guest's end that a script plays: the clipboard's two processes (snarf.py);
#   keymap    the same for the keyboard's layout, with some of macOS's own and the guest's parser (keymap.py).
# And with a guest in the bundle (bundle.sh --guest), on a person's own system in a directory of the test's:
#   first     the first run makes the system and boots it, with a disk and a key of its own; the app hears that the
#             guest asks for a name; a second app is told that it is running; the next run boots the same one;
#   update    a system of an older version: the next start puts this version in and keeps a copy, and the guest goes
#             on with its disk. The System menu goes back to the copy, updates after all, and removes what is kept,
#             and with the last of them the older version goes;
#   back      the app is killed before the guest of a new version has asked for a name: the next start asks whether
#             to go back, starts the same with nobody to answer, and with Go Back the system from before;
#   change    the System menu makes an empty system beside the one that is there once the guest has shut down, and
#             starts it, and then changes back. Each is whole all the time, and neither is lost;
#   unchanged the same where the new system cannot be made: the app says so, and the old one starts again. With
#             a machine that stopped, Cancel brings the question about that back. A Quit while the guest shuts
#             down for a change is a Quit, and nothing is changed;
#   cut       the app is killed while it makes the system: none is there, and the next run makes it;
#   close     the window is closed: the app ends by itself and the guest is on the disk, sealed, with one key; the
#             next run goes on with it, in a window where the last one was, whose size it hears of, and it saves and
#             powers off. A copy of all of it from before that, put back, does not go on a second time: its key is gone;
#   anew      a saved guest that belongs to another helper, one whose file was changed, and one whose disk was: the
#             app says so, and the guest starts from the beginning. A Quit that comes while the machine is saved ends
#             the app with it;
#   later     the key cannot be read now: the app asks, and with Quit, or nobody to ask, the saved guest is there as
#             before, and so without the disk that it has the system's files from. Once both can be read it goes on, and
#             is saved again. A person may start without it;
#   killed    the app is killed while it saves: nothing waits, the guest starts from the beginning and the person
#             hears why. It is killed while it loads: the guest goes on at the next start;
#   ended     the helper is killed while the machine is saved: the person hears that what was open is gone, at once or,
#             with a Quit that waits, at the next start. It is killed while it loads: the saved guest is there as before;
#   stays     the disk has no room for the guest's memory, and then not for all of it: the window is there again, the
#             app says why, nothing is left on the disk, and the guest runs on;
#   close-gl  a guest that draws by OpenGL waits in memory with its window closed, takes no processor's time, and
#             a Quit has it go on and shut down;
#   noroom    a disk it does not fit on: the app says so and ends with 1, and leaves nothing of it. SIGTERM
#             ends the one that says it to a person, in an alert.
# A window opens for each but `line`, `snarf` and `keymap` and does not take focus. One guest at a time, but for `twice`.
# `boot`, `hidden`, the two of `gl`, `restart`, `full`, `first`, `update`, `back`, `change`, `unchanged`, `cut` and those that close the window wait for a guest to have booted, which takes one that runs its tests
# at each boot a minute or two, and `lost` for one that writes.
#
#   macrunner/app/test/boot.sh <build directory> [<leg>...]    exit 0 pass, 1 fail, 3 the bundle has no guest: not all was run
#   THYLACINE_MAC_BUNDLE=<Thylacine.app>   (default: build/macrunner/Thylacine.app)
# The images are cloned: the build directory's are not written to.
set -u
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../../.." && pwd)
bundle=${THYLACINE_MAC_BUNDLE:-$repo/build/macrunner/Thylacine.app}
app=$bundle/Contents/MacOS/Thylacine
helper=$bundle/Contents/XPCServices/thylacine-vmm.xpc/Contents/MacOS/thylacine-vmm
build=${1:?usage: boot.sh <build directory> [<leg>...]}; shift
legs=${*:-boot hidden gl gl-memory restart stopped orphan twice refused full lost deaf stuck off line snarf keymap}
packed=$bundle/Contents/Resources/guest/data
unrun=
if [ $# = 0 ]; then
    own="first update back change unchanged cut noroom close anew later killed ended stays close-gl"
    if [ -f "$packed" ]; then legs="$legs $own"; else unrun="NOT RUN: $own: the bundle has no guest (bundle.sh --guest)"; fi
fi
BOOT=${THYLACINE_BOOT_WAIT:-240}    # seconds a guest may take to say that it has booted
LONG=$((2 * BOOT + 60))             # what no run of the app takes: its own end if this test is gone
SOON=5  # seconds the app may take to say that its machine is gone, which it hears at once: one that kept
        # an end of the machine's sockets would wait out its own limits first, and those are longer

[ -x "$app" ] || { echo "FAIL: no app at $app (macrunner/bundle.sh)"; exit 1; }
helpers() { pgrep -f "^$helper" || true; }
[ -z "$(helpers)" ] || { echo "FAIL: a helper of this bundle is running already: $(helpers)"; exit 1; }

# A socket's path has room for 104 bytes, so this is where macOS's own temporary files are.
work=$(mktemp -d "$(getconf DARWIN_USER_TEMP_DIR)/tb.XXXXXX") || exit 1
started=
volume=
put_away() { # what a leg that failed left running, and a full one's volume
    [ -z "$started" ] || { kill -9 $started 2>/dev/null; until_true 10 alone; }
    started=
    [ -z "$volume" ] || { hdiutil detach -quiet -force "$volume" && rm -f "$volume.dmg"; }
    volume=
}
cleanup() {
    put_away
    if [ -n "${failed:-}" ]; then echo "kept: $work"; else rm -rf "${work:?}"; fi
}
trap cleanup EXIT
failed=
# macOS looks a new bundle over before its first instruction, one bundle after another: 3 to 13 s for one with a
# guest in it. The legs' bounds are the app's, so that look is taken here, by a start that finds no guest.
began=$SECONDS
"$app" --boot "$work/none" --logs "$work/none.logs" --silent --no-activate 2> "$work/none.err"
[ $? -eq 2 ] || { failed=1; echo "FAIL: a start without a guest: $(tail -2 "$work/none.err" | tr '\n' ' ')"; exit 1; }
echo "      the first start of this bundle took $((SECONDS - began)) s"
bad() { echo "FAIL: $leg: $*"; failed=1; legbad=1; }

fresh() { # a guest of its own for the leg
    d=$work/$leg; whose=(--boot "$d/guest"); mkdir -p "$d/guest/kernel" "$d/guest/fixtures" "$d/tmp"
    cp -c "$build/kernel/thylacine.bin" "$d/guest/kernel/" && cp -c "$build/ramfs.cpio" "$build/disk.img" "$d/guest/" &&
        cp -c "$build/fixtures/pool.img" "$build/fixtures/system.img" "$d/guest/fixtures/" || { bad "no guest in $build"; return 1; }
}
# A shell without job control has SIGINT ignored in what it puts in the background, and a program keeps that.
hears_sigint='import os, signal, sys; signal.signal(signal.SIGINT, signal.SIG_DFL); os.execv(sys.argv[1], sys.argv[1:])'
start() { # <name> <arguments>...: the app in the background, its words in <name>.err; sets pid
    local name=$1; shift
    TMPDIR=$d/tmp python3 -I -c "$hears_sigint" "$app" "${whose[@]}" --silent --no-activate --logs "$d/$name" --snarf-memory probe \
        --line-log "$d/$name.line" "$@" 2> "$d/$name.err" &
    pid=$!; started="$started $pid"
}
until_true() { # <seconds> <command>...
    local end=$((SECONDS + $1)); shift
    until "$@"; do [ $SECONDS -lt $end ] || return 1; sleep 0.2; done
}
runs() { grep -aq '^Thylacine v' "$d/$1/console.log" 2>/dev/null; }
booted() { grep -aq 'Thylacine boot OK' "$d/$1/console.log" 2>/dev/null; }
paused() { grep -aq 'the machine is paused: No space left on device' "$d/$1.err"; }
paused_still() { grep -aq 'the machine is still paused: No space left on device' "$d/$1.err"; }
extinct() { grep -aq '^EXTINCTION' "$d/$1/console.log" 2>/dev/null; }
or_extinct() { "$1" "$2" || extinct "$2"; }
comes_to() { # <command> <name> <words>: the guest gets there within $BOOT s. One that went extinct never does, and that is what is said
    until_true "$BOOT" or_extinct "$1" "$2"
    ! "$1" "$2" || return 0
    if extinct "$2"; then bad "the guest went extinct: $(grep -aE 'FAIL|^EXTINCTION' "$d/$2/console.log" | tail -4 | tr '\n' ' ')"
    else bad "$3: $(tail -qn 2 "$d/$2.err" "$d/$2/console.log" "$d/$2/machine.log" 2>&1 | tr '\n' ' ')"; fi
    return 1
}
# A slow guest is a failure and the leg goes on: how the app ends, what it leaves and whose its files
# are is to be seen all the same. With one that went extinct all of it would be that again.
boots() { comes_to booted "$1" "$2" || ! extinct "$1"; } # <name> <words>
has_said_more_than() { [ "$(wc -c < "$d/$2/console.log")" -gt "$1" ]; } # <bytes> <name>
stopped() { grep -aq 'the machine stopped' "$d/$1.err"; }
quit() { kill -"${1:-TERM}" "$pid" || bad "no app to end"; } # [<signal>]
asked() { grep -aq 'the guest is asked to shut down' "$d/$1.err"; }
quit_at_once() { # <name> [<signal>]: a guest that is not up yet shuts down when it is, and this does not wait for it
    quit "${2:-TERM}"
    until_true $SOON asked "$1" || bad "the guest was not asked to shut down"
    kill -"${2:-TERM}" "$pid" 2>/dev/null # one that was up after all may be gone by now
}
in_the_background() { # <pid>: how much of its CPU time a process got as background work, in percent
    python3 - "$1" <<'PY'
import ctypes, sys
usage = (ctypes.c_uint64 * 64)()  # struct rusage_info_v4: a UUID, 18 fields, then the time by quality of service
if ctypes.CDLL(None).proc_pid_rusage(int(sys.argv[1]), 4, usage):
    sys.exit("no such process")
default, maintenance, background, utility, legacy, initiated, interactive = usage[20:27]
print(100 * (maintenance + background) // max(1, sum(usage[20:27])))
PY
}
not_in_the_background() {
    local h part; h=$(helpers); part=$(in_the_background ${h:-0}) || { bad "no helper to look at"; return; }
    echo "      $leg: $part% of the helper's time was background work"
    [ "$part" -le 5 ] || bad "macOS runs the helper in the background"
}
hide() { # the app, as Command-H does; macOS asks nobody for a permission
    python3 -I - "$pid" <<'PY'
import ctypes, sys, time
ctypes.CDLL("/System/Library/Frameworks/AppKit.framework/AppKit")
objc = ctypes.CDLL("/usr/lib/libobjc.A.dylib")
objc.objc_getClass.restype = objc.sel_registerName.restype = ctypes.c_void_p
objc.objc_getClass.argtypes = objc.sel_registerName.argtypes = [ctypes.c_char_p]
def ask(whom, what, answer, *args):
    call = ctypes.CFUNCTYPE(answer, ctypes.c_void_p, ctypes.c_void_p, *(type(a) for a in args))(("objc_msgSend", objc))
    return call(whom, objc.sel_registerName(what), *args)
apps = objc.objc_getClass(b"NSRunningApplication")
app = ask(apps, b"runningApplicationWithProcessIdentifier:", ctypes.c_void_p, ctypes.c_int(int(sys.argv[1])))
if not app:
    sys.exit("no app with this number")
ask(app, b"hide", ctypes.c_bool)
time.sleep(1)
sys.exit(0 if ask(app, b"isHidden", ctypes.c_bool) else "it is not hidden")
PY
}
alone() { [ -z "$(helpers)" ]; }
one_helper() { [ "$(helpers | wc -l)" -eq 1 ]; }
another_than() { one_helper && [ "$(helpers)" != "$1" ]; } # one that was killed is listed for a moment more
gone() { ! kill -0 "$pid" 2>/dev/null; }
over() { # the app was waited for: its number is another process's from now on
    local p rest=; for p in $started; do [ "$p" = "$pid" ] || rest="$rest $p"; done; started=$rest
}
ends_with() { # <seconds> <status>
    until_true "$1" gone || { bad "the app is still there after $1 s"; kill -9 "$pid"; wait "$pid" 2>/dev/null; over; return; }
    wait "$pid"; local rc=$?; over
    [ $rc -eq "$2" ] || bad "the app ended with $rc, not $2: $(tail -3 "$d"/*.err | tr '\n' ' ')"
}
says() { grep -aqE "$2" "$d/$1.err" || bad "the app did not say /$2/: $(tail -4 "$d/$1.err" | tr '\n' ' ')"; }
nothing_left() {
    until_true 10 alone || bad "a helper is left: $(helpers)"
    [ -z "$(ls -A "$d/tmp")" ] || bad "left in the temporary directory: $(ls -A "$d/tmp")"
}
shown() { # <name> [<it goes on>]: the guest's display came up at the size the window told, and the picture has it
    local told up texture colours
    told=$(sed -n 's/^size: .*told \([0-9]*x[0-9]*\) px.*/\1/p' "$d/$1.err" | tail -1)
    texture=$(sed -n 's/^finish: .*texture \([0-9]*x[0-9]*\),.*/\1/p' "$d/$1.err" | tail -1)
    up=$(LC_ALL=C sed -n 's/^tapestryd: gpu up -- \([0-9]*x[0-9]*\),.*/\1/p' "$d/$1/console.log" | head -1)
    [ "$up" = "$told" ] || [ -n "${2:-}" ] || bad "told ${told:-nothing}, and the guest's display came up at ${up:-no size it names}"
    [ -n "$told" ] && [ "$told" = "$texture" ] || bad "told ${told:-nothing}, and the guest's picture is ${texture:-not there}"
    colours=$(python3 - "$d/$1.ppm" <<'PY'
import sys
try:
    data = open(sys.argv[1], "rb").read().split(b"\n", 3)[3]
    print(len({data[i:i + 3] for i in range(0, len(data) - 2, 3 * 7)}))
except (OSError, IndexError):
    print(0)
PY
)
    [ "$colours" -ge 8 ] || bad "the picture has $colours colours: nothing is drawn"
    echo "      $leg: told $told, picture $texture, $colours colours"
}
way() { # <name> <words>: how the last picture came
    local came; came=$(sed -n 's/^finish: .*, pixels \(.*\), pointer .*/\1/p' "$d/$1.err" | tail -1)
    [ "$came" = "$2" ] || bad "the picture came ${came:-in no way that was said}, not $2"
}
like_plain() { # <name>: the picture against the one a guest that draws without OpenGL has
    local plain=$work/boot/a.ppm
    if [ ! -s "$plain" ]; then
        plain=$d/plain.ppm
        start plain --exit-after $LONG --dump "$plain"
        boots plain "no boot without OpenGL" || return
        sleep 3; in_order plain
    fi
    # By the console's characters, each at its place: most of a picture is ground, which is the same
    # upside down or with other colours. The log is not on this screen, so every boot has the same text
    # there. The cursor blinks, and is one character of them.
    local cell; cell=$(LC_ALL=C sed -n 's/^aurora: console up .* cell \([0-9]*x[0-9]*\)).*/\1/p' "$d/$1/console.log" | head -1)
    [ -n "$cell" ] || { bad "the guest's console does not say how large its characters are"; return; }
    python3 - "$plain" "$d/$1.ppm" "$cell" <<'PY' || bad "the picture is not the one that is drawn without OpenGL"
import sys

def picture(path):
    kind, size, most, rows = open(path, "rb").read().split(b"\n", 3)
    w, h = map(int, size.split())
    assert (kind, most, len(rows)) == (b"P6", b"255", w * h * 3), path
    return w, h, rows

(w, h, a), (w2, h2, b) = picture(sys.argv[1]), picture(sys.argv[2])
cw, ch = map(int, sys.argv[3].split("x"))
if (w, h) != (w2, h2):
    sys.exit(f"      {w}x{h} without OpenGL and {w2}x{h2} with it")

def cells(rows):
    at = {}
    for y in range(0, h - ch + 1, ch):
        line = rows[y * w * 3 : (y + ch) * w * 3]
        if line == line[:3] * (w * ch):
            continue
        for x in range(0, w - cw + 1, cw):
            c = b"".join(line[(r * w + x) * 3 : (r * w + x + cw) * 3] for r in range(ch))
            if c != c[:3] * (cw * ch):
                at[x, y] = c
    return at

said = cells(a)
turned = b"".join(b[y * w * 3 : (y + 1) * w * 3] for y in reversed(range(h)))
swapped = bytearray(b)
swapped[0::3], swapped[2::3] = b[2::3], b[0::3]
upright, turned, swapped = (len(said.items() & cells(p).items()) for p in (b, turned, bytes(swapped)))
print(f"      of {len(said)} characters, {upright} are there with OpenGL; upside down {turned}, red for blue {swapped}")
sys.exit(0 if len(said) >= 10 and upright >= len(said) - 1 else 1)
PY
}
in_order() { # <name>: a Quit, by which a guest that has booted saves and powers off
    quit; ends_with 15 0; says "$1" 'the guest powered off'
    booted "$1" || return
    grep -aq '^shutdown: everything is saved' "$d/$1/console.log" || bad "the guest did not say that it saved: $(tail -n 4 "$d/$1/console.log" | tr '\n' ' ')"
}
clean_console() { ! grep -aE 'EXTINCTION' "$d/$1"/console.log* || bad "the guest went extinct"; }

leg_boot() {
    start a --exit-after $LONG --dump "$d/a.ppm"
    boots a "no boot in $BOOT s" || return
    ! booted a || echo "      $leg: booted after $((SECONDS - t0)) s"
    one_helper || bad "helpers: $(helpers | tr '\n' ' ')"
    not_in_the_background; sleep 3; in_order a
    shown a; clean_console a; nothing_left
    grep -q 'connected' "$d/a.line" || bad "the line to the Mac was never up"
    [ "$(stat -f %Lp "$d/a/console.log")" = 600 ] || bad "the console's log is open to others: $(stat -f %Sp "$d/a/console.log")"
}
leg_hidden() {
    start a --exit-after $LONG
    until_true 20 runs a || { bad "no guest"; return; }
    hide || { bad "the app does not hide"; return; }
    boots a "no boot in $BOOT s" || return
    ! booted a || echo "      $leg: booted after $((SECONDS - t0)) s"
    not_in_the_background; in_order a; clean_console a; nothing_left
}
by_gl() { # <words>: a guest that draws by OpenGL, whose frames come that way
    start a --gl --exit-after $LONG --dump "$d/a.ppm"
    boots a "no boot in $BOOT s" || return
    sleep 3; in_order a; shown a; way a "$1"; clean_console a; nothing_left; like_plain a
}
leg_gl() { by_gl "on a surface"; }
leg_gl_memory() { THYLACINE_NO_SURFACE=1 by_gl "mapped"; }
leg_restart() {
    start a --exit-after $LONG --dump "$d/a.ppm" --answer Restart
    until_true 20 runs a || { bad "no first guest"; return; }
    local first; first=$(helpers); kill -9 $first
    until_true 15 another_than "$first" || bad "no other helper came up: $(helpers | tr '\n' ' ')"
    boots a "no second boot" || return
    [ -s "$d/a/console.log.old" ] || bad "the first console's log was not set aside"
    not_in_the_background; sleep 3; in_order a
    says a 'the machine stopped'; shown a; clean_console a; nothing_left
    [ "$(grep -c 'connected' "$d/a.line")" -ge 2 ] || bad "the line was not connected again"
}
leg_stopped() {
    start a --exit-after $LONG
    until_true 20 runs a || { bad "no guest"; return; }
    kill -9 $(helpers)
    ends_with $SOON 3; says a 'the machine stopped: .*without a word'; nothing_left
    # A warning of QEMU's at every start would be given to a person as the reason.
    ! grep -a -A 3 'It last said' "$d/a.err" || bad "the machine said something before it was killed"
    start b
    until_true 20 runs b || { bad "no guest of a person's"; return; }
    kill -9 $(helpers)
    until_true $SOON stopped b || bad "the app does not say that its machine stopped"
    sleep 1 # the sheet comes down in this time
    gone && bad "the app did not wait for an answer"
    quit HUP; ends_with $SOON 0; nothing_left
}
leg_orphan() {
    start a --exit-after $LONG
    until_true 20 runs a || { bad "no guest"; return; }
    one_helper || bad "helpers: $(helpers | tr '\n' ' ')"
    kill -9 "$pid"; wait "$pid" 2>/dev/null; over
    until_true 10 alone || bad "the helper outlives the app: $(helpers)"
    local left; left=$(ls -A "$d/tmp")
    [ -n "$left" ] || { bad "a killed app leaves nothing: this leg looks at the wrong place"; return; }
    touch -t 202001010000 "$d/tmp/$left"
    start b --exit-after $LONG
    until_true 20 runs b || { bad "no guest after it"; return; }
    [ ! -e "$d/tmp/$left" ] || bad "what the killed app left is still there: $left"
    quit_at_once b INT; ends_with 15 0; nothing_left
}
leg_twice() {
    start a
    local first=$pid
    until_true 20 runs a || { bad "no guest"; return; }
    local console; console=$(stat -f %i "$d/a/console.log")
    start b --exit-after 30 --logs "$d/a"
    ends_with $SOON 1; says b 'another process using the image'
    kill -0 "$first" 2>/dev/null || bad "the first app is gone"
    [ "$(stat -f %i "$d/a/console.log")" = "$console" ] && [ ! -e "$d/a/console.log.old" ] ||
        bad "the second app took the first one's log away"
    [ -s "$d/a/machine-2.log" ] || bad "the second app has no log of its own: $(ls "$d/a" | tr '\n' ' ')"
    pid=$first; quit_at_once a; ends_with 15 0; clean_console a; nothing_left
}
leg_refused() {
    chmod 000 "$d/guest/fixtures/pool.img"
    start a --exit-after 30
    ends_with $SOON 1; says a 'pool.img.*Permission denied'; nothing_left
    start b
    until_true $SOON grep -aq 'pool.img.*Permission denied' "$d/b.err" || bad "a person's app does not say it"
    sleep 1 # the alert comes up in this time
    gone && bad "the app did not wait until it was read"
    quit INT; ends_with $SOON 0; nothing_left
    chmod 600 "$d/guest/fixtures/pool.img"
}
own_system() { # the leg is about a person's own system, in <directory>
    [ -f "$packed" ] || { bad "the bundle has no guest (bundle.sh --guest)"; return 1; }
    whose=(--home "$1"); home=$1; system=$1/system
}
pool_of() { stat -f %i "$1/pool.img" 2>/dev/null; } # <system>: which one it is
says_of() { sed -n "s/^$2 //p" "$1/version"; } # <system> <word>: what its page says
packed_sum() { sed -n 's/^end [0-9]* //p' "${packed%/data}/manifest"; }
in_home() { ls "$home" | tr '\n' ' '; }
asks_for_a_name() { until_true 60 has_said "$1" "${2:-1}" 'the guest asks for a name' || bad "the app does not hear that the guest asks for a name"; } # <name> [<times>]
leg_first() {
    own_system "$d/a person's home" || return
    # What the person shares is kept beside their system.
    mkdir -p "$d/a person's home" "$d/kept"
    printf -- '- kept=%s\nno folder\n' "$d/kept" > "$d/a person's home/folders"
    start a --exit-after $LONG --dump "$d/a.ppm"
    boots a "no first boot" || return
    grep -aq 'start pid=.* folders=kept$' "$d/a.line" || bad "the folder on the list is not on the line: $(grep -a 'start pid' "$d/a.line")"
    says a 'Not every folder on the list could be shared'
    local first=$pid pool
    asks_for_a_name a
    [ "$(says_of "$system" version) $(says_of "$system" offered)" = "$(packed_sum) yes" ] || bad "the system's page says $(tr '\n' ' ' < "$system/version")"
    [ "$(in_home)" = "folders lock system versions " ] || bad "beside the system: $(in_home)"
    [ "$(stat -f %Lp "$system" "$system/pool.img" "$system/pool.key" "$system"/ramfs-*.cpio | tr '\n' ' ')" = "700 600 600 600 " ] || bad "the system is open to others"
    [ "$(stat -f %z "$system/pool.img")" = $((64 << 30)) ] || bad "its disk is not one of 64 GB"
    pool=$(pool_of "$system")
    start b --exit-after 30
    ends_with 15 1; says b 'running already'
    kill -0 "$first" 2>/dev/null || bad "the first app is gone"
    pid=$first; sleep 3; in_order a; shown a; clean_console a; nothing_left
    start c --exit-after $LONG --dump "$d/c.ppm"
    boots c "no second boot" || return
    sleep 3; in_order c; shown c; clean_console c; nothing_left
    [ "$(pool_of "$system")" = "$pool" ] || bad "the second run made another system"
}
has_said() { [ "$(grep -ac "$3" "$d/$1.err")" -ge "$2" ]; } # <name> <times> <words>
another_log() { [ "$(stat -f %i "$d/$1/console.log" 2>/dev/null)" != "$2" ]; } # <name> <the one before>
ran_system() { # <name>: a system that has run
    own_system "$d/home" || return 1
    start "$1" --exit-after $LONG
    boots "$1" "no first boot" || return 1
    asks_for_a_name "$1"; sleep 3; in_order "$1"; nothing_left
}
OLD=$(printf '0%.0s' {1..64})
old_system() { # <name>: the same, of a version before this one, which has the same files
    ran_system "$1" || return 1
    local new; new=$(packed_sum); new=${new:0:16}
    mv "$home/versions/$new" "$home/versions/${OLD:0:16}" && mv "$system/ramfs-$new.cpio" "$system/ramfs-${OLD:0:16}.cpio" &&
        sed -i '' -e "s/^version .*/version $OLD/" -e 's/^build .*/build 0/' -e 's/^app .*/app 0.0.0/' "$system/version" || bad "no older version"
}
choose() { # <name> <what it says then> <times>: the next menu item, and the machine that comes after it
    local log; log=$(stat -f %i "$d/$1/console.log")
    kill -USR1 "$pid"
    until_true 60 has_said "$1" "$3" "$2" || { bad "chosen from the menu, the app does not say '$2': $(tail -5 "$d/$1.err" | tr '\n' ' ')"; return 1; }
    until_true 30 another_log "$1" "$log" || { bad "no other machine starts"; return 1; }
    boots "$1" "no boot after '$2'"
}
versions() { ls "$home/versions" | tr '\n' ' '; }
menu() { # <name> <what it says then> <times>: the next menu item, about what does not run
    kill -USR1 "$pid"
    until_true 20 has_said "$1" "$3" "$2" || bad "chosen from the menu, the app does not say '$2': $(tail -5 "$d/$1.err" | tr '\n' ' ')"
}
leg_update() {
    old_system a || return
    local new now; new=$(packed_sum); now=${new:0:16}
    start b --exit-after $LONG --dump "$d/b.ppm" --choose 'Go Back to Before the Update of' --answer 'Go Back' \
        --choose "Update to This Version's System" --answer Update --choose 'Remove the System of' --answer Remove \
        --choose 'Remove the Copy From Before the Update (' --answer Remove
    boots b "no boot after the update" || return
    says b 'the system is brought up to date'; asks_for_a_name b
    [ "$(says_of "$system" version) $(says_of "$system" offered)" = "$new yes" ] || bad "the updated system says $(tr '\n' ' ' < "$system/version")"
    [ "$(says_of "$system.1" version)" = "$OLD" ] && [ -n "$(says_of "$system.1" copy)" ] || bad "no copy from before the update: $(in_home)"
    grep -aq 'joey: .*the pool was empty' "$d/b/console.log" && bad "the updated system started on a new disk"
    [ "$(ls "$system" | tr '\n' ' ')" = "pool.img pool.key ramfs-$now.cpio version " ] || bad "in the system: $(ls "$system" | tr '\n' ' ')"
    local updated copy; updated=$(pool_of "$system") copy=$(pool_of "$system.1")
    sleep 3; choose b 'another system starts' 1 || return
    says b 'the person is asked: Go back to before the update of'; asks_for_a_name b 2
    [ "$(pool_of "$system") $(pool_of "$system.1")" = "$copy $updated" ] || bad "the copy is not in the updated one's place"
    [ "$(says_of "$system" version) $(says_of "$system" declined) $(says_of "$system.1" version)" = "$OLD $new $new" ] || bad "the system says $(tr '\n' ' ' < "$system/version")"
    sleep 3; choose b 'the system is brought up to date' 2 || return
    asks_for_a_name b 3
    [ "$(says_of "$system" version) $(says_of "$system.2" version)" = "$new $OLD" ] || bad "it was not updated after all: $(in_home)"
    [ "$(versions)" = "${OLD:0:16} $now " ] || bad "the versions are $(versions)"
    sleep 1; menu b 'a system that was kept is removed' 1
    [ "$(in_home)" = "lock system system.2 versions " ] || bad "what is kept: $(in_home)"
    sleep 1; menu b 'a system that was kept is removed' 2
    says b 'the person is asked: Remove the system of .*version'; says b 'the person is asked: Remove the copy from before the update'
    [ "$(in_home)$(versions)" = "lock system versions $now " ] || bad "what is left: $(in_home)$(versions)"
    sleep 2; in_order b; shown b; clean_console b; nothing_left
}
leg_back() {
    old_system a || return
    local new asks='the person is asked: Thylacine has not started since its update: Go Back, Try Again, Quit' n; new=$(packed_sum)
    for n in b c; do # the second has nobody to answer
        start $n --exit-after $LONG
        # The guest asks for a name some 1.5 s after its start: it stands still from the moment that there is one.
        until_true 60 one_helper || { bad "no machine after the update"; return; }
        local machine; machine=$(helpers)
        kill -STOP "$machine"; kill -9 "$pid"; wait "$pid" 2>/dev/null; over; kill -CONT "$machine"
        until_true 10 alone || bad "the helper outlives the app: $(helpers)"
        [ "$(says_of "$system" version) $(says_of "$system" offered)" = "$new no" ] || { bad "$n was not killed before it asked for a name: $(tr '\n' ' ' < "$system/version")"; return; }
        # The next app takes away what this one left, if it is a minute old.
        [ "$(ls "$d/tmp" | wc -l)" -eq 1 ] || bad "in the temporary directory after $n: $(ls "$d/tmp" | tr '\n' ' ')"
        touch -t 202001010000 "$d"/tmp/*
    done
    says b 'the system is brought up to date'; says c 'the system has not asked for a name since it was updated'
    ! has_said c 1 'the person is asked' || bad "nobody was there, and somebody was asked"
    start e --exit-after $LONG --answer 'Go Back' --dump "$d/e.ppm"
    boots e "no boot of the system from before the update" || return
    says e "$asks"; asks_for_a_name e
    [ "$(says_of "$system" version) $(says_of "$system.1" version)" = "$OLD $new" ] || bad "it did not go back: $(in_home)"
    sleep 3; in_order e; shown e; clean_console e; nothing_left
}
leg_change() {
    ran_system a || return
    local old new; old=$(pool_of "$system")
    start b --exit-after $LONG --dump "$d/b.ppm" --choose "Start With an Empty System" --answer 'Start New System' \
        --choose 'Change to the System of' --answer Change
    boots b "no boot of the old one" || return
    sleep 3; choose b 'another system starts' 1 || return
    grep -aq '^shutdown: everything is saved' "$d/b/console.log.old" || bad "the old system did not shut down in order"
    [ "$(pool_of "$system.1")" = "$old" ] || bad "the old system is not beside the new one: $(in_home)"
    new=$(pool_of "$system"); [ -n "$new" ] && [ "$new" != "$old" ] || bad "no new system is in the old one's place"
    ! cmp -s "$system/pool.key" "$system.1/pool.key" || bad "the two have one key"
    sleep 3; choose b 'another system starts' 2 || return
    [ "$(pool_of "$system") $(pool_of "$system.1")" = "$old $new" ] || bad "the two have not changed places again"
    [ "$(in_home)" = "lock system system.1 versions " ] || bad "beside them: $(in_home)"
    says b 'the person is asked: Start with an empty system'; says b 'the person is asked: Change to the system of .*version'
    sleep 3; in_order b; shown b; clean_console b; nothing_left
}
leg_unchanged() {
    ran_system a || return
    local old; old=$(pool_of "$system")
    # A button that is not there leaves a question open.
    start b --exit-after $LONG --choose "Start With an" --choose "Start With an" --choose "Start With an" --answer 'Start New System' \
        --answer Restart --answer 'none of them' --answer Cancel --answer Restart --answer 'Start New System'
    boots b "no boot of the old one" || return
    sleep 3; chmod 500 "$d/home"
    choose b 'the person is asked: Thylacine could not change the system' 1; chmod 700 "$d/home"; [ -z "$legbad" ] || return
    says b 'the system is not changed: .*Permission denied'
    local first log; first=$(helpers); log=$(stat -f %i "$d/b/console.log"); kill -9 $first
    until_true $SOON has_said b 1 'the person is asked: Thylacine stopped' || { bad "the app does not say that its machine stopped"; return; }
    sleep 1; kill -USR1 "$pid"
    until_true 10 has_said b 2 'the person is asked: Thylacine stopped' || { bad "after Cancel nobody asks about the machine that stopped"; return; }
    has_said b 2 'the person is asked: Start with an empty system' || bad "the change was not offered for a machine that stopped"
    until_true 30 another_log b "$log" || { bad "no other machine starts"; return; }
    boots b "no boot after Restart" || return
    # The Quit is there before the guest has shut down for the other system: the machine stands still until then.
    sleep 3; first=$(helpers); kill -STOP $first; kill -USR1 "$pid"
    until_true 10 asked_times b 2 || bad "the guest is not asked to shut down"
    quit; until_true $SOON has_said b 1 'a Quit comes before the other system' || bad "the Quit is not told from the change"
    kill -CONT $first
    ends_with 20 0; says b 'the guest powered off'; clean_console b; nothing_left
    ! has_said b 1 'another system starts' || bad "another system was started"
    [ "$(pool_of "$system") $(in_home)" = "$old lock system versions " ] || bad "something changed: $(in_home)"
}
asked_times() { has_said "$1" "$2" 'the guest is asked to shut down'; }
leg_cut() {
    own_system "$d/home" || return
    start a --exit-after $LONG
    # The disk with the system's files is the last and the largest of what is unpacked.
    local part=$home/versions/new end=$((SECONDS + 30))
    until [ -e "$part/fixtures/system.img" ] || [ $SECONDS -ge $end ]; do :; done
    kill -9 "$pid"; wait "$pid" 2>/dev/null; over
    [ -e "$part" ] && [ ! -e "$system" ] || bad "it was not caught at work: $(in_home)"
    start b --exit-after $LONG --dump "$d/b.ppm"
    boots b "no boot after it" || return
    sleep 3; in_order b; shown b; clean_console b
    [ "$(in_home)$(versions)" = "lock system versions $(packed_sum | cut -c1-16) " ] || bad "what is there: $(in_home)$(versions)"
}
leg_noroom() {
    mkdir "$d/small"
    hdiutil create -quiet -size 100m -fs APFS -volname thylacine-noroom "$d/small.dmg" &&
        hdiutil attach -quiet -nobrowse -mountpoint "$d/small" "$d/small.dmg" || { bad "no small volume"; return; }
    volume=$d/small
    own_system "$d/small/home" || return
    start a --exit-after 30
    ends_with 30 1; says a 'not enough room.* [0-9]+ MB'; nothing_left
    [ "$(ls "$d/small/home")" = lock ] || bad "left on the volume: $(ls "$d/small/home" | tr '\n' ' ')"
    start b
    until_true 30 grep -aq 'not enough room' "$d/b.err" || bad "a person's app does not say it"
    sleep 1 # the alert comes up in this time
    gone && bad "the app did not wait until it was read"
    quit; ends_with $SOON 0; nothing_left
}
starts_anew='the person is told: Thylacine started from the beginning'
saved_there() { ls "$system" | grep '^state' | tr '\n' ' '; }
keyless() { [ -z "$(ls "$d/keys")" ] && [ ! -e "${system%/*}/saved-keys" ]; }
nothing_saved() { # <when>. A key goes on a thread of its own once the machine runs
    [ -z "$(saved_there)" ] || bad "$1, a saved machine is left: $(saved_there)"
    until_true 5 keyless || bad "$1, keys are left: $(ls "$d/keys" | wc -l), and a list: $(ls "${system%/*}" | tr '\n' ' ')"
}
waits_there() { # <when>: what is there is a saved machine and its key
    [ "$(saved_there)" = "state state.about " ] || bad "$1, what is there is not a saved machine: $(saved_there)"
    [ "$(ls "$d/keys" | wc -l)" -eq 1 ] || bad "$1, it has not one key: $(ls "$d/keys")"
}
closes() { # <name> [<a signal that comes in the middle of it>]: the window is closed from the menu, and the app ends
    local at=$SECONDS; kill -USR1 "$pid"
    if [ -n "${2:-}" ]; then
        until_true 10 has_said "$1" 1 'the window is closed: the machine is put away' || bad "the window does not close"
        kill -"$2" "$pid" 2>/dev/null
    fi
    ends_with 30 0; says "$1" 'the machine is put away: [0-9]+ MB'; nothing_left
    ! has_said "$1" 1 'the guest is asked to shut down' || bad "the guest was asked to shut down"
    waits_there "after a Close"
    echo "      $leg: $(($(stat -f %z "$system/state") / 1000000)) MB saved, $((SECONDS - at)) s"
}
goes_on() { has_said "$1" 1 'the machine that was put away goes on'; }
still_in_order() { # <name>: as in_order, for a guest whose start is in another run's log
    quit; ends_with 15 0; says "$1" 'the guest powered off'
    grep -aq '^shutdown: everything is saved' "$d/$1/console.log" || bad "the guest did not say that it saved: $(tail -n 4 "$d/$1/console.log" | tr '\n' ' ')"
}
leg_close() {
    own_system "$d/home" || return
    mkdir "$d/keys"
    start a --exit-after $LONG --state-keys "$d/keys" --resize-to 900x600 --choose 'Close Window'
    boots a "no boot" || return
    sleep 3; closes a; [ -z "$legbad" ] || return
    [ "$(stat -f %Lp "$system/state" "$system/state.about" "$d/keys"/* | sort -u)" = 600 ] || bad "the saved machine is open to others"
    [ "$(xattr "$system/state" "$system/state.about" | grep -c 'com_apple_backup_excludeItem')" -eq 2 ] || bad "a backup would take the saved machine"
    # Words that the guest's memory has for certain, for it has just said them.
    ! LC_ALL=C grep -aq 'Thylacine boot OK' "$system/state" || bad "the guest's memory is on the disk in the clear"
    # Times and all, by clones. Then another width than the guest was told of, and the height that it was.
    cp -Rcp "$system" "$d/copy"
    sed -i '' -E 's/^(window [^ ]+ [^ ]+) [^ ]+ /\1 1000 /' "$system/state.about"
    start b --exit-after $LONG --state-keys "$d/keys" --dump "$d/b.ppm"
    until_true 20 goes_on b || { bad "the saved machine does not go on: $(tail -4 "$d/b.err" | tr '\n' ' ')"; return; }
    # Its driver says hello when it hears that the app it knew is gone, and at no other time.
    until_true 10 grep -aq 'hello maxframe' "$d/b.line" || bad "the guest was not told that its line to the Mac is a new one: $(tail -3 "$d/b.line" | tr '\n' ' ')"
    sleep 3; nothing_saved "once it goes on"
    ! runs b || bad "the guest started from the beginning"
    still_in_order b; shown b on; clean_console b; nothing_left
    says b '^size: view 1000x600 points'
    mv "$system" "$d/after" && mv "$d/copy" "$system" || { bad "no copy to put back"; return; }
    [ "$(saved_there)" = "state state.about " ] || bad "the copy has no saved machine: $(saved_there)"
    start c --exit-after $LONG --state-keys "$d/keys" --answer OK --dump "$d/c.ppm"
    boots c "no boot of the copy from the beginning" || return
    says c 'cannot go on: its key is not in the keychain'; says c 'the person is told: Thylacine started from the beginning'
    ! goes_on c || bad "a machine goes on a second time"
    nothing_saved "thrown away"
    sleep 3; in_order c; shown c; clean_console c; nothing_left
}
spoil() { python3 -I -c 'import sys; f = open(sys.argv[1], "r+b"); f.seek(int(sys.argv[2])); b = f.read(1); f.seek(-1, 1); f.write(bytes([b[0] ^ 1]))' "$system/state" "$1"; } # <where>
leg_anew() {
    own_system "$d/home" || return
    mkdir "$d/keys"
    start a --exit-after $LONG --state-keys "$d/keys" --choose 'Close Window'
    boots a "no boot" || return
    sleep 3; closes a TERM; [ -z "$legbad" ] || return
    sed -i '' 's/^helper ......../helper 00000000/' "$system/state.about"
    start b --exit-after $LONG --state-keys "$d/keys" --answer OK --choose 'Close Window'
    boots b "no boot from the beginning" || return
    says b 'cannot go on: another version of Thylacine saved it'; says b 'the person is told: Thylacine started from the beginning'
    nothing_saved "thrown away"
    sleep 3; closes b; [ -z "$legbad" ] || return
    # In its middle: QEMU has begun to read by then.
    spoil $(($(stat -f %z "$system/state") / 2))
    start c --exit-after $LONG --state-keys "$d/keys" --answer OK --choose 'Close Window'
    boots c "no boot from the beginning after a changed file" || return
    says c 'cannot go on: .*not as it was written'; says c 'the person is told: Thylacine started from the beginning'
    ! goes_on c || bad "a machine whose file was changed goes on"
    nothing_saved "thrown away"
    sleep 3; closes c; [ -z "$legbad" ] || return
    touch "$system/pool.img"
    start e --exit-after $LONG --state-keys "$d/keys" --answer OK --dump "$d/e.ppm"
    boots e "no boot from the beginning after a changed disk" || return
    says e 'cannot go on: the machine.s disk has changed since'; says e 'the person is told: Thylacine started from the beginning'
    ! goes_on e || bad "a machine goes on beside a disk that changed"
    nothing_saved "thrown away"
    sleep 3; in_order e; shown e; clean_console e; nothing_left
}
leg_later() {
    own_system "$d/home" || return
    mkdir "$d/keys"
    local asks='the person is asked: Thylacine cannot go on from where it was now' why='cannot be read now: .*Permission denied'
    start a --exit-after $LONG --state-keys "$d/keys" --choose 'Close Window'
    boots a "no boot" || return
    sleep 3; closes a; [ -z "$legbad" ] || return
    chmod 0 "$d/keys"/*
    start b --exit-after $LONG --state-keys "$d/keys" --answer 'Try Again' --answer Quit
    ends_with 20 0; says b "$why"; nothing_left; waits_there "after Quit"
    [ "$(grep -ac "$asks" "$d/b.err")" = 2 ] || bad "asked $(grep -ac "$asks" "$d/b.err") times, not 2"
    start c --exit-after 60 --state-keys "$d/keys"
    ends_with 20 1; says c "$why"; nothing_left; waits_there "with nobody to ask"
    says b "$asks: Try Again, Quit, Start From the Beginning"
    ! runs b && ! runs c || bad "a guest started"
    chmod 600 "$d/keys"/*
    # A file of the system's version is gone. The app has it, for a start from the beginning alone: the saved machine's
    # disk was that one, and it cannot go on without its kernel either.
    local n=g it its gone='versions/.*/system.img: No such file'
    for it in kernel/thylacine.bin fixtures/system.img; do
        its=$(ls "$home"/versions/*/$it)
        mv "$its" "$d/away" || { bad "no $it to take away"; return; }
        start $n --exit-after $LONG --state-keys "$d/keys" --answer Quit
        ends_with 20 0; says $n "cannot be read now: .*versions/.*/${it#*/}: No such file"; says $n "$asks: Try Again, Quit, Start From the Beginning$"
        nothing_left; waits_there "without $it"
        ! runs $n || bad "a guest started without $it"
        mv "$d/away" "$its"; n=h
    done
    start e --exit-after $LONG --state-keys "$d/keys" --answer OK --choose 'Close Window' --choose 'Close Window'
    until_true 20 goes_on e || { bad "the saved machine does not go on: $(tail -4 "$d/e.err" | tr '\n' ' ')"; return; }
    sleep 3; nothing_saved "once it goes on"
    # A machine is not put away without the disk that it was given.
    mv "$its" "$d/away"; kill -USR1 "$pid"
    until_true 30 has_said e 1 "the machine is not put away: .*$gone" || bad "a machine is put away without its disk: $(tail -3 "$d/e.err" | tr '\n' ' ')"
    until_true $SOON has_said e 1 'the person is told: Thylacine could not be saved' || bad "the person is not told"
    mv "$d/away" "$its"; nothing_saved "given up"; [ -z "$legbad" ] || return
    sleep 3; closes e; [ -z "$legbad" ] || return
    chmod 0 "$d/keys"/*
    start f --exit-after $LONG --state-keys "$d/keys" --answer 'Start From the Beginning' --dump "$d/f.ppm"
    boots f "no boot from the beginning" || return
    says f "$asks"; nothing_saved "given up"
    ! goes_on f || bad "a machine that was given up goes on"
    sleep 3; in_order f; shown f; clean_console f; nothing_left
}
kill_once() { # <command>...: the app, as soon as that is true. No sleep: what it is at then takes a second or two
    local end=$((SECONDS + 30)) late=
    until "$@"; do [ $SECONDS -lt $end ] || { late=1; break; }; done
    kill -9 "$pid"; wait "$pid" 2>/dev/null; over
    until_true 10 alone || bad "a helper is left: $(helpers)"
    [ -z "$late" ] || bad "it did not come to that in 30 s: $*"
    # The next app takes away what this one left, if it is a minute old.
    touch -t 202001010000 "$d"/tmp/*
}
leg_killed() {
    own_system "$d/home" || return
    mkdir "$d/keys"
    start a --exit-after $LONG --state-keys "$d/keys" --choose 'Close Window'
    boots a "no boot" || return
    sleep 3; kill -USR1 "$pid"; kill_once [ -s "$system/state" ]; [ -z "$legbad" ] || return
    # state.lost is there from before the first byte, for the next start to tell.
    [ "$(saved_there) $(ls "$d/keys" | wc -l | tr -d ' ')" = "state state.lost  1" ] ||
        { bad "it was not caught at work: $(saved_there), and keys: $(ls "$d/keys" | wc -l)"; return; }
    echo "      $leg: killed at $(($(stat -f %z "$system/state") / 1000000)) MB"
    start b --exit-after $LONG --state-keys "$d/keys" --answer OK --choose 'Close Window'
    boots b "no boot after an app that was killed while it saved" || return
    ! goes_on b || bad "half a machine goes on"
    says b 'no machine waits that was put away: the app ended before all of it'; says b "$starts_anew"
    nothing_saved "after an app that was killed while it saved"
    sleep 3; closes b; [ -z "$legbad" ] || return
    start c --exit-after $LONG --state-keys "$d/keys"
    kill_once has_said c 1 'the machine that was put away is read'; [ -z "$legbad" ] || return
    ! goes_on c || { bad "it was not caught at work: the machine went on already"; return; }
    waits_there "after an app that was killed while it loaded"
    start e --exit-after $LONG --state-keys "$d/keys" --dump "$d/e.ppm"
    until_true 20 goes_on e || { bad "the saved machine does not go on: $(tail -4 "$d/e.err" | tr '\n' ' ')"; return; }
    sleep 3; nothing_saved "once it goes on"
    still_in_order e; shown e on; clean_console e; nothing_left
}
helper_dies_once() { # <command>...: as soon as that is true, as in kill_once
    local end=$((SECONDS + 30))
    until "$@"; do [ $SECONDS -lt $end ] || { bad "it did not come to that in 30 s: $*"; return 1; }; done
    kill -9 $(helpers)
}
leg_ended() {
    own_system "$d/home" || return
    mkdir "$d/keys"
    start a --exit-after $LONG --state-keys "$d/keys" --answer Restart --choose 'Close Window' --choose 'Close Window'
    boots a "no boot" || return
    local first; first=$(helpers)
    sleep 3; kill -USR1 "$pid"; helper_dies_once [ -s "$system/state" ] || return
    until_true $SOON has_said a 1 'the person is asked: Thylacine could not be saved' || { bad "the person is not told: $(tail -3 "$d/a.err" | tr '\n' ' ')"; return; }
    says a 'the machine could not be put away, and is gone'
    until_true 15 another_than "$first" || { bad "no other helper came up: $(helpers | tr '\n' ' ')"; return; }
    nothing_saved "after a helper that ended while it saved"
    boots a "no second boot" || return
    # The same with a Quit that waits for it. Nobody is there to be told any more.
    sleep 3; kill -USR1 "$pid"; until_true 10 [ -s "$system/state" ] || { bad "the window does not close again"; return; }
    kill -TERM "$pid"; sleep 0.2; helper_dies_once true
    ends_with $SOON 0; nothing_left
    [ "$(grep -ac 'and is gone' "$d/a.err")" = 2 ] || bad "the second one is not gone: $(tail -3 "$d/a.err" | tr '\n' ' ')"
    start b --exit-after $LONG --state-keys "$d/keys" --answer OK --choose 'Close Window'
    boots b "no boot after a helper that ended while it saved" || return
    says b 'no machine waits that was put away: the program that runs it ended'; says b "$starts_anew"
    nothing_saved "told"
    sleep 3; closes b; [ -z "$legbad" ] || return
    start c --exit-after $LONG --state-keys "$d/keys" --answer 'Try Again' --dump "$d/c.ppm"
    helper_dies_once has_said c 1 'the machine that was put away is read' || return
    until_true 10 has_said c 1 'the person is asked: Thylacine cannot go on from where it was now' || { bad "the person is not asked: $(tail -3 "$d/c.err" | tr '\n' ' ')"; return; }
    says c 'cannot be read now: the program that runs it ended'
    until_true 20 goes_on c || { bad "the saved machine does not go on: $(tail -4 "$d/c.err" | tr '\n' ' ')"; return; }
    [ "$(grep -ac 'the machine that was put away is read' "$d/c.err")" = 2 ] || bad "it was not caught at work"
    ! runs c || bad "the guest started from the beginning"
    sleep 3; nothing_saved "once it goes on"
    still_in_order c; shown c on; clean_console c; nothing_left
}
leave_free() { # <MB>: on the small volume. A file takes the rest, and nothing is written for it
    rm -f "$volume/ballast"
    python3 -I - "$volume" "$1" <<'PY'
import fcntl, os, struct, sys, time
volume, leave = sys.argv[1], int(sys.argv[2])
def free():
    disk = os.statvfs(volume)
    return disk.f_bavail * disk.f_frsize >> 20
end = time.monotonic() + 10  # APFS gives the room of the last one back in a moment
while free() < leave and time.monotonic() < end:
    time.sleep(0.1)
time.sleep(1)
f = os.open(volume + "/ballast", os.O_CREAT | os.O_RDWR, 0o600)
F_PREALLOCATE, F_ALLOCATEALL, F_PEOFPOSMODE = 42, 4, 3
while (more := free() - leave) > 0:  # in pieces, for it gives no very large one
    fcntl.fcntl(f, F_PREALLOCATE, struct.pack("=Iiqqq", F_ALLOCATEALL, F_PEOFPOSMODE, 0, min(more, 256) << 20, 0))
print(f"      stays: {free()} MB are free")
sys.exit(abs(free() - leave) > 20)
PY
}
leg_stays() {
    mkdir "$d/small" "$d/keys"
    hdiutil create -quiet -size 6g -type SPARSE -fs APFS -volname thylacine-stays "$d/small" &&
        hdiutil attach -quiet -nobrowse -mountpoint "$d/small" "$d/small.sparseimage" || { bad "no small volume"; return; }
    mv "$d/small.sparseimage" "$d/small.dmg"; volume=$d/small
    own_system "$volume/home" || return
    start a --exit-after $LONG --state-keys "$d/keys" --answer OK --answer OK --choose 'Close Window' --choose 'Close Window' --dump "$d/a.ppm"
    boots a "no boot" || return
    sleep 3
    # Room for what the guest writes, and less than the app leaves to everybody else.
    leave_free 500 || { bad "the volume cannot be filled"; return; }
    stays 1; [ -z "$legbad" ] || return
    # More than that: it begins, and the guest's memory is more than the rest.
    leave_free 1200 || { bad "the volume cannot be filled a second time"; return; }
    stays 2; [ -z "$legbad" ] || return
    in_order a; shown a; clean_console a; nothing_left
}
stays() { # <how often by now>
    local no='the machine is not put away: there is not enough room on this Mac.s disk'
    kill -USR1 "$pid"
    until_true 30 has_said a "$1" "$no" || { bad "the app does not say that there is no room: $(tail -3 "$d/a.err" | tr '\n' ' ')"; return; }
    until_true $SOON has_said a "$1" 'the person is told: Thylacine could not be saved' || bad "the person is not told"
    nothing_saved "given up"
    sleep 3; ! gone || bad "the app is gone"
}
cpu_of() { ps -o cputime= -p "$1" | awk -F'[:.]' '{print $1 * 6000 + $2 * 100 + $3}'; } # <pid>: in hundredths of a second
leg_close_gl() {
    own_system "$d/home" || return
    mkdir "$d/keys"
    start a --exit-after $LONG --state-keys "$d/keys" --gl --choose 'Close Window' --dump "$d/a.ppm"
    boots a "no boot" || return
    sleep 3; kill -USR1 "$pid"
    until_true 10 has_said a 1 'the machine waits in memory' || { bad "the machine does not wait in memory"; return; }
    sleep 1; local helper_is used; helper_is=$(helpers); used=$(cpu_of "$helper_is"); sleep 5
    used=$(($(cpu_of "$helper_is") - used)); echo "      $leg: the helper used 0.$(printf %02d $used) s of a processor in 5 s"
    [ $used -lt 50 ] || bad "a machine that waits is at work"
    nothing_saved "with OpenGL"
    in_order a; says a 'the machine that waited in memory goes on'; shown a; clean_console a; nothing_left
}
full_disk() { # the guest's pool on a volume of its own, with no room left. The ballast is what to remove
    # A clone, as an image is on a Mac with a backup going on: what the guest writes needs room of its own.
    mkdir "$d/small"
    hdiutil create -quiet -size 500m -fs APFS -volname thylacine-full "$d/small.dmg" &&
        hdiutil attach -quiet -nobrowse -mountpoint "$d/small" "$d/small.dmg" || { bad "no small volume"; return 1; }
    volume=$d/small
    cp "$d/guest/fixtures/pool.img" "$volume/first" && cp -c "$volume/first" "$volume/pool.img" &&
        ln -sf "$volume/pool.img" "$d/guest/fixtures/pool.img" || { bad "the pool does not fit"; return 1; }
    dd if=/dev/zero of="$volume/ballast" bs=1m 2>/dev/null
    return 0
}
leg_full() {
    full_disk || return
    start b
    comes_to paused b "the app does not say that the disk is full" || return
    echo "      $leg: paused after $((SECONDS - t0)) s"
    sleep 1; one_helper || bad "the machine is not there any more"
    quit; ends_with 15 0; nothing_left
    start a --exit-after $LONG --dump "$d/a.ppm" --answer Continue --answer Continue --answer Continue --answer Continue
    comes_to paused a "the second machine is not paused" || return
    until_true 15 paused_still a || { bad "told to go on with no room, the machine is not paused again"; return; }
    local said; said=$(wc -c < "$d/a/console.log")
    rm "$volume/ballast"
    until_true 15 has_said_more_than "$said" a || { bad "the guest does not go on"; return; }
    boots a "no boot once there was room" || return
    echo "      $leg: paused $(grep -c 'paused: ' "$d/a.err") times, booted after $((SECONDS - t0)) s"
    sleep 3; in_order a; shown a; clean_console a; nothing_left
}
leg_lost() {
    full_disk || return
    start a
    comes_to paused a "the app does not say that the disk is full" || return
    sleep 1 # the sheet comes down in this time
    kill -9 $(helpers)
    until_true $SOON stopped a || bad "the app does not say that its machine stopped"
    sleep 1; gone && bad "the app did not wait for an answer"
    quit; ends_with $SOON 0; nothing_left
}
leg_deaf() { # b .
    printf '\x00\x00\x00\x14\x00\x00\x00\x14\x00\x00\x00\x14\x00\x00\x00\x14' > "$d/guest/kernel/thylacine.bin"
    is_up() { grep -aqs 'connected' "$d/$1.line"; }
    late() { grep -aq 'has not shut down yet' "$d/$1.err"; }
    start a --exit-after $LONG
    until_true 20 is_up a || { bad "no machine"; return; }
    sleep 1; quit; until_true $SOON asked a || bad "the guest was not asked to shut down"
    sleep 10; gone && bad "the app did not wait for its guest"
    ends_with 15 0; says a 'has not shut down in 20 s'; says a "the machine's power is cut"; nothing_left
    start b --answer 'Keep Waiting' --answer 'Power Off'
    until_true 20 is_up b || { bad "no machine of a person's"; return; }
    sleep 1; quit; until_true 25 late b || bad "nobody is asked about it"
    sleep 10; gone && bad "told to wait, the app did not"
    ends_with 20 0; says b "the machine's power is cut"; nothing_left
    [ "$(grep -ac 'has not shut down yet' "$d/b.err")" = 2 ] || bad "asked $(grep -ac 'has not shut down yet' "$d/b.err") times, not 2"
    start c
    until_true 20 is_up c || { bad "no third machine"; return; }
    sleep 1; quit_at_once c HUP; ends_with $SOON 0; says c 'told to end again'; nothing_left
}
leg_stuck() { # it writes the text behind its code to the serial line, over and over, a second apart
    {
        printf '\x01\x20\xa1\xd2\x20\x60\x80\x52\x20\x30\x00\xb9'                 # x1 = the PL011; its transmitter is on
        printf '\xc2\x01\x00\x10\x40\x14\x40\x38\xa0\x00\x00\x34'                 # adr x2, text; ldrb w0, [x2], #1; cbz w0, <the pause>
        printf '\x23\x18\x40\xb9\xe3\xff\x2f\x37\x20\x00\x00\xb9\xfb\xff\xff\x17' # while its queue is full: wait; str w0, [x1]; the next byte
        printf '\x04\xe0\x3b\xd5\x45\xe0\x3b\xd5\xa4\x00\x04\x8b\x45\xe0\x3b\xd5' # x4 = cntvct + cntfrq
        printf '\xbf\x00\x04\xeb\xc3\xff\xff\x54\xf3\xff\xff\x17'                 # until cntvct is there; and the text again
        printf 'shutdown: the file server did not save: %s; the machine stays on\r\n' 'I/O error'
        printf 'shutdown: press the power button to switch off without saving\r\n\0'
    } > "$d/guest/kernel/thylacine.bin"
    says_so() { grep -aqs 'press the power button to switch' "$d/$1/console.log"; }
    why='could not shut down: the file server did not save: I/O error; the machine stays on'
    told() { [ "$(grep -ac "$why" "$d/$2.err")" = "$1" ]; }
    start a --exit-after $LONG
    until_true 20 says_so a || { bad "the guest says nothing"; return; }
    quit; ends_with $SOON 0; says a "$why"; says a "the machine's power is cut"; nothing_left
    start b --answer 'Press Power Button' --answer 'Power Off'
    until_true 20 says_so b || { bad "a person's guest says nothing"; return; }
    quit; ends_with 10 0; says b "the machine's power is cut"; nothing_left
    told 2 b || bad "a person was told $(grep -ac "$why" "$d/b.err") times, not 2"
}
leg_off() { # mov w0, #8; movk w0, #0x8400, lsl #16; hvc #0; b .   (PSCI's SYSTEM_OFF)
    printf '\x00\x01\x80\x52\x00\x80\xb0\x72\x02\x00\x00\xd4\x00\x00\x00\x14' > "$d/guest/kernel/thylacine.bin"
    start a
    ends_with 10 0; says a 'the guest powered off'; nothing_left
}
leg_line() { # nobody is at the socket: the app tries again until it is ended
    "$app" --mac-line "$d/nobody" --snarf-memory probe --line-log "$d/a.line" 2> "$d/a.err" &
    pid=$!; started="$started $pid"
    until_true $SOON grep -qs 'start pid=' "$d/a.line" || bad "the line did not start"
    quit; ends_with $SOON 143
    # A log that cannot be opened is said before there is a window, and leaves nothing either.
    TMPDIR=$d/tmp "$app" --boot "$d/guest" --silent --no-activate --logs "$d/b" --line-log "$d/no/such" 2> "$d/b.err" &
    pid=$!; started="$started $pid"
    ends_with $SOON 2; says b 'line-log: '; nothing_left
}
leg_snarf() {
    TMPDIR=$d/tmp python3 -I "$here/snarf.py" "$app" > "$d/a.err" 2>&1 || bad "$(tail -4 "$d/a.err" | tr '\n' ' ')"
}
leg_keymap() {
    TMPDIR=$d/tmp python3 -I "$here/keymap.py" "$app" > "$d/a.err" 2>&1 || bad "$(tail -4 "$d/a.err" | tr '\n' ' ')"
}

for leg in $legs; do
    legbad=; t0=$SECONDS; run=leg_${leg//-/_}
    declare -F "$run" > /dev/null || { bad "no such leg"; continue; }
    fresh && "$run"
    put_away
    [ -n "$legbad" ] || { echo "PASS: $leg ($((SECONDS - t0)) s)"; rm -rf "${work:?}/$leg"/{guest,home,copy,after}; }   # several hundred MB
done
[ -z "$failed" ] || exit 1
[ -z "$unrun" ] || { echo "$unrun"; exit 3; }
