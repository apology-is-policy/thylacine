#!/usr/bin/env bash
# tools/warp-host.sh -- the Warp GL-host leg (GPU-DESIGN.md section 12,
# Warp-1). Drives the remote GL host (docs/agent/THYLA-PI.md; default the
# `thyla-pi` ssh alias) from the build host: artifact sync, a plain smoke
# boot, the llvmpipe baseline bench, and the virtio-gpu-gl capset boot.
#
#   tools/warp-host.sh sync      # repo (git archive HEAD) + boot artifacts + their records
#   tools/warp-host.sh lint      # every scenario that logs in declares its image (sync runs it)
#   tools/warp-host.sh smoke     # boot to 'Thylacine boot OK' (2D device)
#   tools/warp-host.sh bench     # llvmpipe GLQuake baseline (paced + unpaced x2)
#   tools/warp-host.sh capset    # virtio-gpu-gl-pci + egl-headless capset probe
#   tools/warp-host.sh venus     # Warp-6 V-0 gate: is capset id=4 (VENUS) reachable? (test + control leg)
#   tools/warp-host.sh venus-verdict <ctl.log> <tst.log>  # just the verdict (no boots) -- what tools/test-venus-verdict.sh sabotages
#   tools/warp-host.sh prove     # Warp-2 gate: /warp-prove on the virgl device
#   tools/warp-host.sh composed  # Warp-C C-2b + C-2c + C-3 gate: the composed screen's arm + the witnessed imports + the composed pixels read back, GL vs 2D (both legs)
#   tools/warp-host.sh composed-stall  # GPU-DESIGN 4.5.15: GPU composition survives a stall met by its health step (GL leg, test-latch-dead armed)
#   tools/warp-host.sh composed-stall-verdict <log>  # just the verdict (no boot)
#   tools/warp-host.sh reject    # #240: is a REJECTED command stream observable in-guest?
#   tools/warp-host.sh poison-retire  # does a poisoned slot stop the compositor when another client's surface retires?
#   tools/warp-host.sh set-aside-late  # is a chain that ends after its compositor died counted by the next one?
#   tools/warp-host.sh gap-late   # does a device that answers every command of the gap late keep the next compositor out?
#   tools/warp-host.sh pair-restart  # does a Lictor started after one that was ended serve the display and no Vulkan? (venus)
#   tools/warp-host.sh fund      # who pays for a GPU buffer: one voucher for buffer after buffer, read off the client's account
#   tools/warp-host.sh window     # does one program's scatter leave another no room in the GPU's window? (venus; 4G, and 256M as the control)
#   tools/warp-host.sh ring-late  # does a ring a program maps keep the next compositor out? (venus)
#   tools/warp-host.sh handles    # 4096 live buffers, a handle each in the compositor and in Lictor, then a new client
#   tools/warp-host.sh readback  # Warp-C C-6 gate: the compositor readback arm is fenced + deferred under a deep queue (+ the F2b measurement)
#   tools/warp-host.sh p1b       # GPU-DESIGN 4.5.4: does ctx_attach permit a cross-context blit? (host-side, no guest)
#   tools/warp-host.sh p2        # GPU-DESIGN 4.5.4: does the blit observe the client's FINISHED frame? (host-side)
#   tools/warp-host.sh quake     # Warp-4 gate: GLQuake on virgl, both present arms
#   tools/warp-host.sh quake-vk  # Warp W-4: vkQuake on venus, img Direct arm + FPS
#   tools/warp-host.sh decomp gl|2d  # #196: unpaced per-arm figures + CPU attribution
#   tools/warp-host.sh wedge     # #210: direct-arm wedge autopsy (paced vs unpaced)
#   tools/warp-host.sh wedge-gate # #210 regression gate: BOTH legs must progress
#   tools/warp-host.sh tri       # Warp-3 gate: clear/triangle pixels through the fenced readback
#   tools/warp-host.sh quarry-bench  # in-guest renderer table; QUARRY_LEGS= sweeps resolutions (#215)
#   tools/warp-host.sh quarry-wedge  # #232: does killing a live GL client wedge the console?
#   tools/warp-host.sh native-bench  # GPU-DESIGN 13: the HW-GL exit bar's native anchor (V3D vs llvmpipe, surfaceless)
#
# Verification is fail-closed: each leg greps for its own positive evidence
# and exits non-zero without it. `bench` runs FOREGROUND (~20-45 min under
# TCG) -- detach at the caller if needed. WARP_HOST overrides the alias;
# WARP_ACCEL the expect legs' accel (default kvm; tcg for a host without it);
# WARP_BOOT_TIMEOUT / WARP_BOOT_POLLS widen the boot budgets (slow pools).
#
# The build host stays the Mac: `sync` pushes artifacts built here; it never
# builds remotely.
set -euo pipefail

HOST="${WARP_HOST:-thyla-pi}"
WARP_ACCEL="${WARP_ACCEL:-kvm}"
# Remote-env prefix for the expect legs: WARP_ACCEL rides as THYLACINE_ACCEL
# (the .exp files' own default is tcg) and WARP_BOOT_TIMEOUT as
# LS_CI_BOOT_TIMEOUT (the .exp files floor it at 900; a larger caller value
# passes through -- SD-backed pools boot slower than that). boot-probe legs auto-detect accel; WARP_BOOT_POLLS is their bound.
RENV="${WARP_ACCEL:+THYLACINE_ACCEL=$WARP_ACCEL }${WARP_BOOT_TIMEOUT:+LS_CI_BOOT_TIMEOUT=$WARP_BOOT_TIMEOUT }${GLQ_FPS_WAIT:+GLQ_FPS_WAIT=$GLQ_FPS_WAIT }${VKQ_FPS_WAIT:+VKQ_FPS_WAIT=$VKQ_FPS_WAIT }${WARP_DISPLAY:+WARP_GL_DISPLAY=$WARP_DISPLAY }"
RPOLLS="${WARP_BOOT_POLLS:+WARP_BOOT_POLLS=$WARP_BOOT_POLLS }"
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
RREPO='~/projects/thylacine'

# Ranged to the verb block's TERMINATOR, not to a line number. The fixed '2,15p'
# it replaces had silently stopped listing quarry-bench, quarry-wedge and
# native-bench as they were added below it, and wedge-gate never appeared at
# all -- a usage message that omits a third of the verbs, failing in the
# direction where nobody notices. Adding a verb can no longer truncate the list.
usage() { sed -n '2,/^# Verification is fail-closed/p' "$0" | sed '$d'; exit 2; }
[[ $# -ge 1 ]] || usage
cmd="$1"

# The pool moves in independently-retryable CHUNKS, not one stream.
#
# A single 5 G stream is all-or-nothing, and over the Cloudflare tunnel it does
# not survive: three consecutive attempts died after 600-870 MB. That is a
# DETERMINISTIC sustained-transfer limit, not a flake, so a retry budget buys
# nothing -- nothing varies between attempts. Chunking is what varies: each
# 64 MiB range is its own short-lived connection, retried on its own.
#
# Two properties fall out and both matter more than the retry:
#   - the .part never becomes the live pool until it is fully verified, so a
#     failed sync leaves the previous copy (the documented bit-exact restore
#     source, CLAUDE.md "The Pi's build/") untouched;
#   - chunks whose content already matches are SKIPPED, so a re-sync of an
#     unchanged pool -- the common case under THYLACINE_MKFS_PRESERVE=1 --
#     costs a hash pass instead of a 9-minute transfer.
CHUNK_BYTES=$((64 * 1024 * 1024))

# Per-chunk MD5s of a local file, one line per chunk, in order.
local_chunk_hashes() {
    python3 - "$1" "$CHUNK_BYTES" <<'PY'
import hashlib, sys
path, chunk = sys.argv[1], int(sys.argv[2])
with open(path, 'rb') as f:
    while True:
        b = f.read(chunk)
        if not b: break
        print(hashlib.md5(b).hexdigest())
PY
}

# sync_image <the local file> <its absolute path on the host>: only the chunks that differ travel, and the
# file takes its name once every chunk's hash is right.
sync_image() {
    local lpool="$1" rpool="$2" name lsz nchunks
    name=$(basename "$rpool")
    lsz=$(stat -f %z "$lpool" 2>/dev/null || stat -c %s "$lpool")
    nchunks=$(( (lsz + CHUNK_BYTES - 1) / CHUNK_BYTES ))
    echo "== $name: $lsz bytes in $nchunks x $((CHUNK_BYTES / 1024 / 1024)) MiB chunks =="
    # Base the .part on the existing remote file when it is the right size, so
    # only genuinely-differing chunks travel; otherwise start from a sparse file
    # of the exact size (holes read as zeros, which is what an all-zero chunk
    # needs anyway). Either way the .part is exactly lsz bytes before any chunk
    # is written, so `seek` lands where it should and the final size is exact.
    ssh "$HOST" "bash -c '
        if [ -f \"$rpool\" ] && [ \"\$(stat -c %s \"$rpool\")\" = \"$lsz\" ]; then
            cp --sparse=always \"$rpool\" \"$rpool.part\"
        else
            rm -f \"$rpool.part\"; truncate -s $lsz \"$rpool.part\"
        fi'"

    local lhashes rhashes
    lhashes=$(local_chunk_hashes "$lpool")
    rhashes=$(ssh "$HOST" "bash -c '
        for i in \$(seq 0 $((nchunks - 1))); do
            dd if=\"$rpool.part\" bs=$CHUNK_BYTES skip=\$i count=1 status=none | md5sum | cut -d\" \" -f1
        done'")

    local sent=0 skipped=0 i=0
    while [ "$i" -lt "$nchunks" ]; do
        local lh rh
        lh=$(printf '%s\n' "$lhashes" | sed -n "$((i + 1))p")
        rh=$(printf '%s\n' "$rhashes" | sed -n "$((i + 1))p")
        if [ -n "$lh" ] && [ "$lh" = "$rh" ]; then
            skipped=$((skipped + 1)); i=$((i + 1)); continue
        fi
        local attempt=1 ok=0
        while [ "$attempt" -le 3 ]; do
            # The RECEIVING dd must not carry `count=1`: reading from a PIPE it
            # short-reads, writes only that first partial read, exits, and
            # SIGPIPEs the whole upstream (observed as rc=141 on every attempt,
            # which retries cannot fix because nothing varies). No count + EOF
            # ends it exactly, since the sender ships precisely one chunk; the
            # SENDING dd reads a regular file, where bs-sized reads are whole.
            if dd if="$lpool" bs=$CHUNK_BYTES skip="$i" count=1 status=none | gzip -1 |
               ssh "$HOST" "bash -c 'set -o pipefail; gunzip -c |
                   dd of=\"$rpool.part\" bs=$CHUNK_BYTES seek=$i conv=notrunc status=none'"; then
                ok=1; break
            fi
            echo "   chunk $i attempt $attempt failed; retrying" >&2
            attempt=$((attempt + 1))
        done
        [ "$ok" = 1 ] || { echo "SYNC-FAILED: chunk $i unsendable after 3 attempts --" \
            "the .part is kept for resume, the previous $name is INTACT" >&2; exit 1; }
        sent=$((sent + 1)); i=$((i + 1))
    done
    echo "   $sent chunks sent, $skipped already current"

    # The verdict is CONTENT, not the transfer rc: hash the assembled .part and
    # require every chunk to match. A short or scrambled .part cannot pass this
    # regardless of what any individual pipeline reported.
    local rverify
    rverify=$(ssh "$HOST" "bash -c '
        for i in \$(seq 0 $((nchunks - 1))); do
            dd if=\"$rpool.part\" bs=$CHUNK_BYTES skip=\$i count=1 status=none | md5sum | cut -d\" \" -f1
        done'")
    if [ "$rverify" != "$lhashes" ]; then
        echo "SYNC-FAILED: assembled $name does not hash-match the local image --" \
             "the .part is kept for inspection, the previous $name is INTACT" >&2
        exit 1
    fi
    ssh "$HOST" "mv -f \"$rpool.part\" \"$rpool\""
    echo "== $name verified: all $nchunks chunks hash-match, renamed into place =="
}

sync_pool() {
    local lpool="$REPO_ROOT/build/fixtures/pool.img"
    # Ship the PRISTINE pool when the bake left one. `pool.img` is what the
    # last local run booted (and may have written to); `.baked-snapshot` is
    # what build.sh minted beside the key, and it is what LS-CI restores from.
    # Only when the key twins cohere -- the same test the harness applies.
    local lkey="$REPO_ROOT/build/fixtures/system.key"
    if [ -f "$lpool.baked-snapshot" ] && cmp -s "$lkey" "$lkey.baked-snapshot" 2>/dev/null; then
        lpool="$lpool.baked-snapshot"
    fi
    # $RREPO carries a literal `~`, which only expands UNQUOTED on the remote --
    # and every path here must be quoted (it is passed through nested bash -c).
    # Resolve the remote home once so the path is absolute and quote-safe.
    local rhome rpool
    rhome=$(ssh "$HOST" 'echo $HOME')
    rpool="$rhome/projects/thylacine/build/fixtures/pool.img"
    sync_image "$lpool" "$rpool"

    # THE RESTORE TWINS TRAVEL WITH THE POOL. tools/test-interactive.sh boots
    # every attempt from `pool.img.baked-snapshot`, and validates it only
    # against `system.key.baked-snapshot` -- twin against twin, never against
    # the ramfs that will boot. A host that once baked locally keeps a coherent
    # PAIR of stale twins, so a sync that ships pool + ramfs and not the twins
    # boots the new ramfs on the OLD pool: stratumd rc=-201 (STM_EBADTAG) and
    # `EXTINCTION: joey: bin/joey exited non-zero`, on every attempt, reading
    # exactly like a guest defect. Two agents lost a run each to it
    # (2026-09-18, 2026-09-21).
    # The key is already on the wire -- the ramfs bakes it.
    ssh "$HOST" "cp --sparse=always \"$rpool\" \"$rpool.baked-snapshot\""
    local rkey="$rhome/projects/thylacine/build/fixtures/system.key"
    scp -q "$lkey" "$HOST:$rkey"
    ssh "$HOST" "chmod 600 \"$rkey\" && cp -p \"$rkey\" \"$rkey.baked-snapshot\""
    local lk rk
    lk=$(md5 -q "$lkey" 2>/dev/null || md5sum "$lkey" | cut -d" " -f1)
    rk=$(ssh "$HOST" "md5sum \"$rkey\" \"$rkey.baked-snapshot\" | cut -d\" \" -f1 | sort -u")
    if [ "$rk" != "$lk" ]; then
        echo "SYNC-FAILED: the remote key twins do not match the local system.key" >&2
        exit 1
    fi
    echo "== restore twins refreshed: pool.img.baked-snapshot + both key twins match this sync =="
}

# The system's own disk, which nobody writes to, so it has no twin. An old one does not stay beside an image that has none.
sync_system() {
    local rhome
    rhome=$(ssh "$HOST" 'echo $HOME')
    if [[ -f "$REPO_ROOT/build/fixtures/system.img" ]]; then
        sync_image "$REPO_ROOT/build/fixtures/system.img" "$rhome/projects/thylacine/build/fixtures/system.img"
    else
        ssh "$HOST" "rm -f \"$rhome/projects/thylacine/build/fixtures/system.img\""
    fi
}

# Every warp scenario that logs in must say what image it needs, or the wrong
# one boots for its whole budget and fails as something else: a Halcyon-session
# pool timed out at "shell never came up", a clade-less one at "no
# composed-entry line within 900s". Asked of the scripts themselves, so a new
# one cannot be missed.
lint_scenarios() {
    local undeclared="" f decl words boot
    for f in "$REPO_ROOT"/tools/warp/*.exp; do
        grep -q 'lc_login' "$f" || continue
        # The declaration must name `shell` and come before the boot it saves.
        # `|| true`: under pipefail a grep that finds nothing would end the lint
        # silently, before it can name the scenario.
        decl=$(grep -n '^lc_require_image {' "$f" | head -1 || true)
        words=${decl#*\{}; words=${words%\}*}
        boot=$(grep -nE '^[[:space:]]*lc_boot([[:space:]]|$)' "$f" | head -1 | cut -d: -f1 || true)
        if [[ -z "$decl" || " $words " != *" shell "* || ( -n "$boot" && "${decl%%:*}" -gt "$boot" ) ]]; then
            undeclared="$undeclared ${f#"$REPO_ROOT"/}"
        fi
    done
    if [[ -n "$undeclared" ]]; then
        echo "== lint: REFUSED -- these scenarios log in without lc_require_image {shell ...} before lc_boot:$undeclared"
        exit 2
    fi
    echo "== lint: every logging-in scenario declares its image"
}

# What sync ships from build/, fingerprinted (mtime + size): compared at the end
# of a sync against its start, it proves no build rewrote an artifact meanwhile.
artifact_stamp() {
    local f
    for f in kernel/thylacine.bin kernel/thylacine.elf ramfs.cpio disk.img \
             fixtures/pool.img fixtures/pool.img.baked-snapshot fixtures/system.key \
             fixtures/system.key.baked-snapshot fixtures/system.img pool-contents .config; do
        stat -f "%m %z $f" "$REPO_ROOT/build/$f" 2>/dev/null || echo "absent $f"
    done
}

sync_all() {
    lint_scenarios
    # The records ship as they stood when the sync began, and only if nothing
    # sync ships changed while it ran: the pool is chosen at the start and
    # takes minutes to move, so a bake finishing meanwhile would otherwise
    # pair the old pool with the new record -- a session pool passing as ci.
    local snap stamp0
    snap=$(mktemp -d)
    stamp0=$(artifact_stamp)
    for f in pool-contents .config; do
        if [[ -f "$REPO_ROOT/build/$f" ]]; then cp "$REPO_ROOT/build/$f" "$snap/$f"; fi
    done
    # git archive HEAD: exactly the committed tree (no build/, no .git, no
    # local junk). Uncommitted changes under tools/ ride separately below
    # so a dirty iteration loop still tests what you edited. The set is
    # asked of git, not listed: the hand-kept list it replaces had missed
    # lib.exp until the C-0d Fable close (an "invalid command name" on the
    # Pi), and vkq-venus.exp, gfx_fp.py and screendump.sh never made it.
    # The records of the image (below) go first and return last, after the
    # pool: a sync that dies part-way leaves no record, so every scenario
    # refuses, rather than an old pool beside a record of the new one.
    ssh "$HOST" "mkdir -p $RREPO/build/kernel $RREPO/build/fixtures $RREPO/share && rm -f $RREPO/build/pool-contents $RREPO/build/.config"
    git -C "$REPO_ROOT" archive HEAD | ssh "$HOST" "tar -x -C $RREPO"
    # Captured first, so a failing git stops the sync instead of shipping
    # nothing; --no-renames keeps a staged `git mv`'s new path on the list.
    local changed untracked
    changed=$(git -C "$REPO_ROOT" diff --name-only --no-renames --diff-filter=AMT HEAD -- tools/)
    untracked=$(git -C "$REPO_ROOT" ls-files --others --exclude-standard -- tools/)
    while IFS= read -r f; do
        [[ -n "$f" ]] || continue
        # -n and </dev/null: both would otherwise drain the loop's list.
        ssh -n "$HOST" "mkdir -p $RREPO/$(dirname "$f")"
        scp -q "$REPO_ROOT/$f" "$HOST:$RREPO/$(dirname "$f")/" < /dev/null
    done <<< "$changed
$untracked"
    echo "== artifacts =="
    scp -q "$REPO_ROOT"/build/kernel/thylacine.bin "$REPO_ROOT"/build/kernel/thylacine.elf \
        "$HOST:$RREPO/build/kernel/"
    scp -q "$REPO_ROOT"/build/ramfs.cpio "$REPO_ROOT"/build/disk.img "$HOST:$RREPO/build/"
    # Each chunk travels gzipped (macOS ships openrsync, no dependable
    # --sparse; a raw copy would inflate 906M-in-5G to the full 5G on the
    # wire) and lands via dd seek into a pre-sized sparse .part.
    sync_pool
    sync_system
    if [[ "$(artifact_stamp)" != "$stamp0" ]]; then
        rm -rf "${snap:?}"
        echo "SYNC-FAILED: build/ changed while it synced (a bake ran?) -- the records are withheld, so every scenario refuses this remote image; re-sync once the build is done"
        exit 1
    fi
    # pool-contents is what populate verified in the pool (lc_require_image
    # reads it); .config is what the build was asked for.
    for f in pool-contents .config; do
        if [[ -f "$snap/$f" ]]; then
            scp -q "$snap/$f" "$HOST:$RREPO/build/"
        else
            echo "== sync: build/$f is absent -- every scenario that asks what this image holds will refuse it"
        fi
    done
    rm -rf "${snap:?}"

    ssh "$HOST" "du -h $RREPO/build/fixtures/pool.img; ls -l $RREPO/build/kernel/thylacine.bin $RREPO/build/ramfs.cpio"
    echo "SYNC-DONE"
}

case "$cmd" in
sync)
    sync_all
    ;;
lint)
    lint_scenarios
    ;;
smoke)
    ssh "$HOST" "${RPOLLS}bash $RREPO/tools/warp/boot-probe.sh smoke"
    ;;
bench)
    out="$REPO_ROOT/build/warp-bench.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/glq-bench.exp" | tee "$out"
    echo "== bench verdict =="
    if ! grep -q "WARP-BENCH PASS" "$out"; then
        echo "BENCH UNVERIFIED -- no PASS line"
        exit 1
    fi
    if grep -q "WARP-BENCH SWAPPED" "$out"; then
        echo "BENCH SWAPPED -- figures measure swapping, DISCARD"
        exit 1
    fi
    grep "WARP-BENCH" "$out"
    ;;
capset)
    out="$REPO_ROOT/build/warp-capset.log"
    ssh "$HOST" "${RPOLLS}bash $RREPO/tools/warp/boot-probe.sh capset virtio-gpu-gl-pci egl-headless" |
        tee "$out" || true
    echo "== capset verdict =="
    # The Warp-1 gate: a GET_CAPSET response round-tripped in-guest. The
    # boot must ALSO have passed -- a capset line from a boot that then
    # extincted proves nothing.
    if grep -q "BOOT-capset: PASS" "$out" && grep -q "gpu GET_CAPSET id=" "$out"; then
        echo "CAPSET GATE: VERIFIED"
    else
        echo "CAPSET GATE: UNVERIFIED (need BOOT-capset PASS + a GET_CAPSET line)"
        exit 1
    fi
    ;;
venus)
    # Warp-6 V-0 (GPU-DESIGN section 12): is Venus REACHABLE on this host?
    #
    # Two legs differing in the DEVICE DECLARATION alone -- that difference IS
    # the control, the `composed` verb's shape. A test-only leg would pass
    # equally well against a host that advertises capset 4 unconditionally, or
    # against a guest printing a line it did not derive from the device, so the
    # control leg is not a bonus: it is what makes the test leg mean anything.
    #
    # Asserted in BOTH directions -- present WITH the declaration, ABSENT
    # without. A one-directional check ("the test leg saw id=4") is satisfied
    # by a host that always advertises it.
    #
    # venus requires blob AND hostmem together; QEMU refuses the device
    # otherwise and names the requirement itself. Declaring less does not
    # degrade to "no venus" -- it fails to REALISE, a different outcome that
    # must not be read as a negative result.
    ctl="$REPO_ROOT/build/warp-venus-control.log"
    tst="$REPO_ROOT/build/warp-venus-test.log"
    ssh "$HOST" "${RPOLLS}bash $RREPO/tools/warp/boot-probe.sh vencontrol virtio-gpu-gl-pci egl-headless" |
        tee "$ctl" || true
    ssh "$HOST" "${RPOLLS}bash $RREPO/tools/warp/boot-probe.sh venustest 'virtio-gpu-gl-pci,venus=on,blob=on,hostmem=4G' egl-headless" |
        tee "$tst" || true
    # Absolute, not $0: REPO_ROOT is already resolved, and a relative $0 would
    # bind the recursion to the caller's cwd.
    "$REPO_ROOT/tools/warp-host.sh" venus-verdict "$ctl" "$tst"
    ;;
venus-verdict)
    # The venus gate's verdict, as its OWN verb so the discrimination can be
    # sabotage-tested without booting anything. `venus` boots then calls this;
    # tools/test-venus-verdict.sh drives it against crafted logs. One
    # implementation, two callers -- a verdict that only ever runs inside an
    # 8-minute two-boot leg is a verdict nothing can afford to test.
    ctl="${2:?usage: warp-host.sh venus-verdict <control.log> <test.log>}"
    tst="${3:?usage: warp-host.sh venus-verdict <control.log> <test.log>}"
    echo "== venus verdict =="
    vfail=0
    grep -q "BOOT-vencontrol: PASS" "$ctl" || { echo "CONTROL leg did not boot -- no verdict"; vfail=1; }
    grep -q "BOOT-venustest: PASS"  "$tst" || { echo "TEST leg did not boot -- no verdict"; vfail=1; }
    # The control must have MEASURED capsets, not merely failed to see id=4.
    # Without this, a control that fell back to 2D (virgl not negotiated, no
    # capset lines at all) satisfies the negative arm below while measuring
    # nothing -- a negative assertion satisfied by a broken fixture. Requiring
    # the baseline pair makes "id=4 absent" mean "venus absent" and not
    # "capsets absent".
    for base in 1 2; do
        grep -qE "gpu capset\[[0-9]+\] id=$base " "$ctl" || {
            echo "CONTROL leg never enumerated baseline capset id=$base -- it measured nothing, so its lack of id=4 proves nothing"
            vfail=1
        }
    done
    if grep -qE "gpu capset\[[0-9]+\] id=4 " "$ctl"; then
        echo "CONTROL leg saw capset id=4 -- the declaration is NOT what produces it"
        vfail=1
    fi
    grep -qE "gpu capset\[[0-9]+\] id=4 " "$tst" || {
        echo "TEST leg saw no capset id=4 -- Venus NOT reachable on this host"
        vfail=1
    }
    # V-0b: a capset-SELECTED context must actually create. The id=2 (virgl)
    # create is the POSITIVE control and must succeed on BOTH legs -- without it,
    # "the control leg lacks id=4 CREATED" is satisfied by a leg where context
    # creation was broken outright. The id=4 create must succeed WITH venus and
    # must NOT appear WITHOUT it (a device that ignored context_init would create
    # a capset-4 context anyway -- the false pass this rung exists to catch).
    grep -qF "gpu ctx-capset id=2 CREATED" "$ctl" || {
        echo "CONTROL leg: the virgl (id=2) positive-control context did not create -- context creation is broken, so nothing about id=4 is meaningful"
        vfail=1
    }
    grep -qF "gpu ctx-capset id=2 CREATED" "$tst" || {
        echo "TEST leg: the virgl (id=2) positive-control context did not create"
        vfail=1
    }
    grep -qF "gpu ctx-capset id=4 CREATED" "$tst" || {
        echo "TEST leg: a Venus (id=4) context did NOT create -- capset advertised but the context is unreachable (render server? V-0b)"
        vfail=1
    }
    if grep -qF "gpu ctx-capset id=4 CREATED" "$ctl"; then
        echo "CONTROL leg: a Venus (id=4) context created WITHOUT venus -- the device is ignoring context_init, so the test leg's id=4 CREATED proves nothing"
        vfail=1
    fi
    # Positive pair for the negative above (main audit F3): the control leg must
    # POSITIVELY show it SKIPPED the id=4 create because the capset was not
    # enumerated -- not merely lack "id=4 CREATED", which any outcome missing the
    # string satisfies. Anchors the verdict on what only the intended path emits.
    grep -qF "gpu ctx-capset id=4 skipped (capset not enumerated)" "$ctl" || {
        echo "CONTROL leg: no 'id=4 skipped (capset not enumerated)' -- the id=4 create did not take the intended no-venus path; its absence of CREATED proves nothing"
        vfail=1
    }
    # V-1: a GUEST blob must actually create where the feature is negotiated.
    # The venus device offers F_RESOURCE_BLOB, the plain -gl control does not,
    # so blob_probe self-skips there -- the driver gate is keyed on the
    # feature bit, not on venus. Test leg must CREATE; control must POSITIVELY
    # show the skip (not merely lack CREATED -- the same F3 lesson: an absent
    # line is satisfied by a leg where the probe never ran); and control must
    # NOT create (a create there would mean the driver put a blob command on a
    # wire that never negotiated the feature, so the test leg's CREATED would
    # prove nothing about the gate).
    grep -qF "gpu blob-create guest CREATED" "$tst" || {
        echo "TEST leg: a guest blob did NOT create -- F_RESOURCE_BLOB negotiated but RESOURCE_CREATE_BLOB refused (V-1)"
        vfail=1
    }
    if grep -qF "gpu blob-create guest CREATED" "$ctl"; then
        echo "CONTROL leg: a guest blob created WITHOUT F_RESOURCE_BLOB -- the driver sent a blob command it never negotiated, so the test leg's CREATED proves nothing"
        vfail=1
    fi
    grep -qF "gpu blob-create skipped (F_RESOURCE_BLOB not offered)" "$ctl" || {
        echo "CONTROL leg: no 'blob-create skipped (F_RESOURCE_BLOB not offered)' -- the probe did not take the intended no-feature path; its absence of CREATED proves nothing"
        vfail=1
    }
    # V-3b-1a: the HOST3D ring substrate. A HOST3D blob_id=0 mappable blob is
    # the vkr (venus renderer) shm path, reachable ONLY via a capset-4 context;
    # the test leg MAPs it under a venus ctx, and a device-global create is
    # refused -- the negative control that proves the venus-ctx requirement.
    grep -qF "gpu host3d-map venus-ctx MAPPED" "$tst" || {
        echo "TEST leg: HOST3D venus-ctx blob did NOT MAP_BLOB -- the Model B ring substrate is unreachable (V-3b-1a)"
        vfail=1
    }
    grep -qF "gpu host3d-map global create refused" "$tst" || {
        echo "TEST leg: a device-global HOST3D create did NOT refuse -- the negative control proving the venus-ctx requirement is missing; venus-ctx MAP alone could be incidental"
        vfail=1
    }
    if grep -qF "gpu host3d-map venus-ctx MAPPED" "$ctl"; then
        echo "CONTROL leg: a HOST3D blob MAPPED without F_RESOURCE_BLOB/hostmem -- impossible, the gate is wrong"
        vfail=1
    fi
    grep -qF "gpu host3d-map skipped (F_RESOURCE_BLOB not offered)" "$ctl" || {
        echo "CONTROL leg: no 'host3d-map skipped (F_RESOURCE_BLOB not offered)' -- the probe did not take the intended no-feature skip; its absence of MAPPED proves nothing"
        vfail=1
    }
    # V-3b-1c: the persistent hostmem RING ENGINE. The test leg mints TWO HOST3D
    # rings (the allocator must hand distinct offsets), round-trips a sentinel
    # through each guest VA, tears both down, and re-mints to prove the offset
    # free-list reclaims; the control leg (no F_RESOURCE_BLOB) self-skips.
    grep -qF "gpu hostmem-ring MAPPED+ROUNDTRIP x2" "$tst" || {
        echo "TEST leg: the HOST3D ring engine did NOT map+round-trip two rings and reuse a freed offset -- the V-3b-1c mint/teardown lifecycle (SYS_BURROW_FROM_HOSTMEM + the free-list) is broken"
        vfail=1
    }
    if grep -qF "gpu hostmem-ring MAPPED+ROUNDTRIP x2" "$ctl"; then
        echo "CONTROL leg: a hostmem ring round-tripped WITHOUT F_RESOURCE_BLOB/hostmem -- impossible, the gate is wrong"
        vfail=1
    fi
    grep -qF "gpu hostmem-ring skipped (F_RESOURCE_BLOB not offered)" "$ctl" || {
        echo "CONTROL leg: no 'hostmem-ring skipped (F_RESOURCE_BLOB not offered)' -- the probe did not take the intended no-feature skip"
        vfail=1
    }
    # V-3b-1c-2a: the SERVER host3d-ring path (a per-client venus device-ctx +
    # the HOST3D ring flavor in the /srv/warp ring subtree + wring_teardown's
    # host3d arm). The test leg mints a HOST3D ring under a real warp ctx via the
    # persistent engine, round-trips a sentinel at the mapped ring VA, and tears
    # the ctx down (driving drop_host3d_ring + the venus-ctx destroy); the
    # control leg (no F_RESOURCE_BLOB) self-skips. The "venus-ctx=" line is
    # emitted ONLY on a successful round-trip -- its presence IS the proof (a
    # FAIL or a skip emits a different line), so this is the tapestryd-side,
    # no-client witness of the 1c-2a wiring (the client claim is 1c-2b's warp-prove).
    grep -qF "warp host3d-ring venus-ctx=" "$tst" || {
        echo "TEST leg: the SERVER HOST3D ring path did NOT create a venus ctx + map+round-trip a ring -- the V-3b-1c-2a venus-ctx / ring-flavor / teardown wiring is broken"
        vfail=1
    }
    if grep -qF "warp host3d-ring venus-ctx=" "$ctl"; then
        echo "CONTROL leg: a server host3d ring round-tripped under a venus ctx WITHOUT venus/blob -- impossible, the gate is wrong"
        vfail=1
    fi
    grep -qF "warp host3d-ring skipped" "$ctl" || {
        echo "CONTROL leg: no 'warp host3d-ring skipped' -- the server self-test did not take the intended no-feature skip"
        vfail=1
    }
    # V-3b-3c-1: the ring-recreate ridx-reuse regression witness (the F1 full
    # fix). "ring-recreate ridx-reuse OK" is emitted ONLY when a host3d ring is
    # destroyed via the per-ring `ring/<ridx>/ctl destroy` verb (freeing the ctx
    # slot) and re-minted at the SAME ridx -- the exact divergence the V-3b-3b
    # interim monotonic-ridx dodged. A regression (the verb fails to free the
    # slot) emits the FAIL form instead, so this leg rejects it. Venus-only: the
    # control device has no venus ctx, so the line is absent there.
    grep -qF "warp ring-recreate ridx-reuse OK" "$tst" || {
        echo "TEST leg: the ring-recreate ridx-reuse regression did NOT pass -- a destroyed host3d ring's ridx is not re-mintable (V-3b-3c-1 F1 regressed)"
        vfail=1
    }
    if grep -qF "warp ring-recreate ridx-reuse OK" "$ctl"; then
        echo "CONTROL leg: ring-recreate ridx-reuse OK under a venus-less device -- impossible, the gate is wrong"
        vfail=1
    fi
    # V-3b-3c-2: the device-memory (mem/<handle>) lifecycle witness. "mem-recreate
    # handle-reuse OK" is emitted ONLY when a HOST_VISIBLE device-memory blob is
    # minted under a venus ctx, its hostmem backing round-trips a sentinel, it is
    # destroyed via mem/<handle>/ctl (freeing the slot), and re-minted at the SAME
    # handle. A regression (slot not freed, or backing not writable) emits the FAIL
    # form. Venus-only: the control device has no venus ctx, so the line is absent.
    grep -qF "warp mem-recreate handle-reuse OK" "$tst" || {
        echo "TEST leg: the mem-recreate handle-reuse witness did NOT pass -- a device-memory blob's handle is not re-mintable or its backing is not writable (V-3b-3c-2 regressed)"
        vfail=1
    }
    # Lictor's test build leaves a pattern in each new object and the compositor clears
    # it; without the pattern the line says `cleared=untested`, which proves nothing.
    grep -F "warp mem-recreate handle-reuse OK" "$tst" | grep -qF "cleared=1)" || {
        echo "TEST leg: the mem-recreate witness did not see the compositor clear a new object's old bytes (cleared=1) -- is this a TEST_LEVERS image?"
        vfail=1
    }
    if grep -qF "warp mem-recreate handle-reuse OK" "$ctl"; then
        echo "CONTROL leg: mem-recreate handle-reuse OK under a venus-less device -- impossible, the gate is wrong"
        vfail=1
    fi
    # V-3b-3c-2b: the CLIENT device-memory E2E witness. "device-memory sentinel
    # OK" is emitted by thylacine-venus-prove ONLY when the FULL client path
    # succeeds over the mesa vn_renderer device-memory bo_ops: create a logical
    # device (loader-less direct vn_CreateDevice), vkAllocateMemory a HOST_VISIBLE
    # VkDeviceMemory (-> create_from_device_memory -> warp_mem_new), vkMapMemory
    # (-> bo_map -> t_weft_map), observe the backing ZERO at map (the server's
    # disclosure floor, a cross-boundary read through the weft mapping), round-trip
    # a sentinel, and free. This is the client complement of the server-side
    # mem-recreate self-test above. Venus-only: the control device stubs the
    # instance (no venus ctx), so the prove reports ABSENT and the line is absent.
    grep -qF "device-memory sentinel OK" "$tst" || {
        echo "TEST leg: the client device-memory E2E witness did NOT pass -- vkAllocateMemory+vkMapMemory over the mem/ bo_ops regressed (V-3b-3c-2b)"
        vfail=1
    }
    if grep -qF "device-memory sentinel OK" "$ctl"; then
        echo "CONTROL leg: device-memory sentinel OK under a venus-less device -- impossible, the gate is wrong"
        vfail=1
    fi
    # Multi-queue chunk + vkQuake-arc W-1: the remaining prove witness lines,
    # each required on the test leg and impossible on the control leg (the
    # control instance is a device-less stub -- the prove reports ABSENT there,
    # so ANY of these appearing on the control leg means the gate is wrong).
    # Each "... OK" line is emitted ONLY by its step's success path; every
    # failure mode prints a THYLACINE-VENUS-PROVE FAIL line that contains none
    # of these keys, so presence IS the verdict (the multi-queue r2 note: a
    # witness line the gate never asserts is a witness that can silently
    # vanish).
    for wkey in \
        "GPU round-trip OK" \
        "placed-map de-advertised OK" \
        "second logical device + queue OK" \
        "cap-exhaustion cycle OK" \
        "two-timeline interleave OK" \
        "offscreen triangle OK" \
        "slot-exhaustion cycles OK" \
        "wsi swapchain OK"; do
        grep -qF "venus-prove: $wkey" "$tst" || {
            echo "TEST leg: prove witness '$wkey' missing -- that step failed or silently vanished"
            vfail=1
        }
        if grep -qF "venus-prove: $wkey" "$ctl"; then
            echo "CONTROL leg: prove witness '$wkey' under a venus-less device -- impossible, the gate is wrong"
            vfail=1
        fi
    done
    # W-3c-1: the presentable self-test's arms have required VALUES:
    # shape/mint/bind must each be 1 and unbind must be ok (bind=1 is the
    # host's SET_SCANOUT_BLOB). Keying on the bare token would
    # accept the SKIP-shaped line (the #240 hollow shape), so the arm demands
    # the passing verdict itself; a skip on the test leg is a FAILURE there,
    # because the test leg is precisely the device that can run it.
    grep -qE "warp presentable self-test: shape=1 mint=1 bind=1 unbind=ok refuse=ok disable=1 flags=[a-z+]+ compose=(landed|refused|noattach|poisoned)" "$tst" || {
        echo "TEST leg: the W-3c-1 presentable self-test did not report all-arms-passing (shape/mint/bind/unbind/refuse) with a real compose= verdict (landed|refused|noattach|poisoned -- a scaffolding failure is not a verdict; poisoned IS a verdict, the round-4 F2 correction: control-gated, it means the blit latched the ctx, the measured stand-in-class outcome)"
        vfail=1
    }
    # W-3d 1a: the REAL-class compose measurement (one-shot at the first mem
    # mint; the V-3b-3c-2b prove is its driver on every venus boot). The
    # TEST leg must carry a REAL two-token verdict -- the instrument-failure
    # forms (settype=-, unclassified, SKIPPED) deliberately fail this
    # grammar, because on the certified host an unanswered measurement is a
    # broken instrument, not an acceptable outcome.
    grep -qE "warp display real-class compose probe \(first mem mint, res [0-9]+\): settype=(ok|latched) blit=(landed|refused|poisoned|skipped)" "$tst" || {
        echo "TEST leg: the W-3d real-class compose probe did not report a two-token verdict (settype=ok|latched blit=landed|refused|poisoned|skipped) -- the one-shot never fired or the instrument failed"
        vfail=1
    }
    if grep -qF "real-class compose probe" "$ctl"; then
        echo "CONTROL leg: a real-class compose probe WITHOUT venus -- no mem mint exists there, the gate is wrong"
        vfail=1
    fi
    # ...and the device must not have REFUSED the unbind (round-2 F1 [P1]).
    # The line's prefix is `tapestryd: warp display` (it is emitted by
    # `gl_evict_res`, which serves every family), and boot-probe.sh's capture
    # filter carries that alternative -- added at round 3 [P1], which found
    # this check greping for a line the filter dropped, i.e. a net that could
    # not fire on any real boot. Verify the pairing whenever a say-line MOVES
    # between functions: a prefix change is a capture change.
    if grep -qF "UNBIND REFUSED by the device" "$tst"; then
        echo "TEST leg: the device REFUSED a display unbind -- the resource is condemned and its free deferred; the presentable teardown is UNPROVEN on this host"
        vfail=1
    fi
    grep -qF "warp presentable self-test skipped (blob feature not offered)" "$ctl" || {
        echo "CONTROL leg: no 'presentable self-test skipped (blob feature not offered)' -- the self-test did not take the intended no-feature skip (a skip for any OTHER reason proves nothing about the no-feature path)"
        vfail=1
    }
    if grep -qF "warp presentable self-test: shape=" "$ctl"; then
        echo "CONTROL leg: a presentable verdict WITHOUT the blob feature -- impossible, the gate is wrong"
        vfail=1
    fi
    # W-3e: the SDL2 Vulkan first-frame witness, BOTH halves. The APP half
    # is the vk-sdl-prove PASS line (SDL window -> SDL_Vulkan glue -> W-3d
    # swapchain -> triangle rendered + read back -> presents); the DISPLAY
    # half is tapestryd's `scanout direct N img res R` bind line -- produced
    # ONLY by a real client's img present-to poke completing (the pre-READY
    # presentable self-test binds via a raw set_scanout_blob and cannot emit
    # it, so the line attributes to the SDL prove; #186). Each half alone is
    # satisfiable without the other (the app can PASS with a consent the
    # compositor never bound; the compositor could bind for a client whose
    # readback then failed), so BOTH are required. Control leg: the prove
    # reports ABSENT on the stub instance and no img bind can exist.
    grep -qF "THYLACINE-VK-SDL-PROVE PASS" "$tst" || {
        echo "TEST leg: the W-3e vk-sdl-prove app half did not PASS -- the SDL_Vulkan glue, the swapchain, the triangle readback, or a present failed"
        vfail=1
    }
    # End-anchored: the REFUSED form shares this prefix ("... (WxH) bind
    # REFUSED -- pending retried") and must not satisfy the bind witness
    # (#240 -- an unanchored grep is hollowed by the failure form). The
    # anchor tolerates trailing whitespace because the serial capture may
    # end lines CRLF -- a bare $ would pass every crafted fixture and fail
    # every real boot (the crafted-log-blindness class).
    grep -qE "tapestryd: scanout direct [0-9]+ img res [0-9]+ \([0-9]+x[0-9]+\)[[:space:]]*$" "$tst" || {
        echo "TEST leg: no 'scanout direct N img res R' bind line -- the display half of the W-3e witness is missing (consent never completed, the poke never bound, or the capture filter dropped it)"
        vfail=1
    }
    if grep -qF "THYLACINE-VK-SDL-PROVE PASS" "$ctl"; then
        echo "CONTROL leg: vk-sdl-prove PASS under a venus-less device -- impossible (stub instance has no devices), the gate is wrong"
        vfail=1
    fi
    if grep -qE "tapestryd: scanout direct [0-9]+ img res " "$ctl"; then
        echo "CONTROL leg: an img direct bind WITHOUT venus -- no presentable can exist there, the gate is wrong"
        vfail=1
    fi
    if [ "$vfail" -eq 0 ]; then
        echo "VENUS GATE: VERIFIED -- capset id=4 present WITH venus=on absent WITHOUT, a Venus context creates (id=4 CREATED with venus, skipped without; id=2 control creates on both), a guest blob creates WITH F_RESOURCE_BLOB and is skipped WITHOUT (V-1), a HOST3D blob_id=0 mappable blob MAPs under a venus ctx while a device-global create is refused (V-3b-1a), a HOST3D blob guest-maps via SYS_BURROW_FROM_HOSTMEM and round-trips a sentinel (V-3b-1b), AND the persistent ring engine mints two rings at distinct offsets, round-trips each guest VA, and reuses a freed offset on re-mint (V-3b-1c), AND the SERVER host3d-ring path creates a per-client venus device-ctx, mints a HOST3D ring in /srv/warp, round-trips its VA, and tears it down through drop_host3d_ring + the venus-ctx destroy (V-3b-1c-2a), AND a destroyed host3d ring's ridx is re-mintable via the ring/<ridx>/ctl destroy verb (V-3b-3c-1), AND a HOST_VISIBLE device-memory blob mints under a venus ctx, round-trips a sentinel through its hostmem backing, and its handle is re-mintable via the mem/<handle>/ctl destroy verb (V-3b-3c-2), AND the CLIENT vn_renderer device-memory bo_ops complete a full HOST_VISIBLE vkAllocateMemory+vkMapMemory E2E on real V3D -- zero-at-map + sentinel round-trip over the weft-mapped backing (V-3b-3c-2b), AND the prove's full witness set holds: fenced GPU copy with first-map survival (F1), placed-map de-advertised (F4), the timeline lift, the hostmem-budget cap cycle (F2), the two-timeline interleave (F3), the offscreen SPIR-V triangle, and slot-exhaustion steady-state (the vkQuake-arc W-1 pipeline witness), AND a headless-surface WSI swapchain of never-mapped presentables registers via img/new with ZERO renderer-bo mints (the W-3d no-eager-mint proof), lands a GPU clear in presentable memory read back pixel-exact, and rotates 3 presents through the async-present path (the vkQuake-arc W-3d WSI witness), AND an SDL2 window (SDL_WINDOW_VULKAN over the SDL_thylacinevulkan glue) renders the W-1 triangle INTO a display-sized presentable, reads it back pixel-exact, and its vkQueuePresentKHR pokes complete the two-sided consent to a DIRECT scanout bind of the presentable -- the compositor's 'scanout direct N img res R' line pairs with the app PASS as the first-Vulkan-frame-on-the-display witness (the vkQuake-arc W-3e)"
        grep -hE "gpu capset\[|num_capsets|blob-create" "$ctl" "$tst"
    else
        echo "VENUS GATE: UNVERIFIED"
        exit 1
    fi
    ;;
composed)
    # Warp-C C-2b: does the compositor's SCREEN follow the host's GL
    # capability? Two legs on ONE host differing in the DEVICE alone --
    # that difference IS the control. A GL-only leg would pass equally well
    # against a build that ignored the capability and always minted 3D, so
    # the 2D leg is not a bonus; it is what makes the GL leg mean anything.
    out="$REPO_ROOT/build/warp-composed.log"
    : > "$out"
    for d in virtio-gpu-gl-pci virtio-gpu-pci; do
        echo "== composed leg: $d =="
        ssh "$HOST" "cd $RREPO && ${RENV}THYLACINE_GPU_DEV=$d expect tools/warp/composed-screen.exp" |
            tee -a "$out" || true
    done
    echo "== composed verdict =="
    grep -E "WARP-COMPOSED" "$out" || true
    ok=1
    # Four terms. The SCREEN lines carry the claim; the scenario PASS lines
    # prove each leg RAN TO COMPLETION -- without them a leg that died right
    # after printing its screen line still shows the evidence the gate greps
    # for. The 3D pattern cannot be satisfied by the 2D leg (its arm reads
    # "2D"), and "composed-screen: virtio-gpu-pci" cannot be satisfied by the
    # GL leg (whose device string carries the extra "gl-").
    if ! grep -qE "WARP-COMPOSED SCREEN: res [0-9]+ 3D \(compositor ctx\)" "$out"; then
        echo "C-2b GATE FAIL -- no 3D screen mint on the GL device"
        ok=0
    fi
    if ! grep -qE "WARP-COMPOSED SCREEN: res [0-9]+ 2D \(" "$out"; then
        echo "C-2b GATE FAIL -- no 2D screen mint on the non-GL device"
        ok=0
    fi
    if ! grep -qF "LS-CI PASS: composed-screen: virtio-gpu-gl-pci" "$out"; then
        echo "C-2b GATE FAIL -- the GL leg did not run to completion"
        ok=0
    fi
    if ! grep -qF "LS-CI PASS: composed-screen: virtio-gpu-pci" "$out"; then
        echo "C-2b GATE FAIL -- the non-GL leg did not run to completion"
        ok=0
    fi
    # Fifth term (2026-08-17): BOTH legs bound the display to the screen they
    # minted. SET_SCANOUT is the one virtio-gpu command whose OK consults the
    # renderer, so this is the host-side witness the mint responses are not
    # (QEMU answers OK to CREATE_3D / CTX_ATTACH / ATTACH_BACKING regardless).
    if [ "$(grep -cE 'WARP-COMPOSED BOUND: res [0-9]+' "$out")" != 2 ]; then
        echo "C-2b GATE FAIL -- expected the screen BOUND on both legs"
        ok=0
    fi
    # Sixth + seventh terms (Warp-C C-2c, GPU-DESIGN 4.5.10): the GL leg
    # witnessed the compositor's import of >= 2 surface generations by a
    # slot->sentinel pixel copy inside the compositor ctx (the attach's OK
    # response attests nothing, 4.5.4c); the non-GL leg declared the import
    # skipped and printed no per-surface line -- the control, again.
    if ! grep -qE 'WARP-COMPOSED ATTACH: witnessed [2-9][0-9]* surfaces' "$out"; then
        echo "C-2c GATE FAIL -- the GL leg did not witness >= 2 surface imports"
        ok=0
    fi
    if ! grep -qF 'WARP-COMPOSED ATTACH: skipped (no compositor ctx)' "$out"; then
        echo "C-2c GATE FAIL -- the non-GL leg did not declare the import skipped"
        ok=0
    fi
    # Eighth + ninth terms (Warp-C C-3, GPU-DESIGN 4.5.11): the composed
    # PIXELS. Nine probes per leg read back exact -- through the 3D screen
    # RESOURCE on the GL leg (`via readback`, and >= 1 present GPU-composed
    # by the census), through the screen buffer on the non-GL leg (`via
    # backing`, none GPU-composed). Same coordinates, same colors: the two
    # composition paths agree from outside, measured.
    if ! grep -qE 'WARP-COMPOSED PIXELS: 9 probes via readback ok \(composed gpu [1-9][0-9]* cpu [0-9]+\)' "$out"; then
        echo "C-3 GATE FAIL -- the GL leg's 9 pixel probes did not read back exact via the 3D screen with >= 1 GPU-composed present"
        ok=0
    fi
    if ! grep -qE 'WARP-COMPOSED PIXELS: 9 probes via backing ok \(composed gpu 0 cpu [0-9]+\)' "$out"; then
        echo "C-3 GATE FAIL -- the non-GL leg's 9 pixel probes did not read exact via the buffer with 0 GPU-composed presents"
        ok=0
    fi
    if [ "$ok" != 1 ]; then
        exit 1
    fi
    echo "C-2b/C-2c/C-3 COMPOSED-SCREEN GATE: VERIFIED (3D screen + witnessed imports + 9/9 exact readback pixels on GL, 2D + no import + 9/9 exact buffer pixels without -- discriminates)"
    ;;
composed-stall)
    # GPU-DESIGN 4.5.15: a stall says nothing about the compositor's context,
    # so a health step that meets one takes no verdict. The GL leg of
    # composed-screen with test-latch-dead armed: once GPU composition runs,
    # tapestryd aims the lever's one health-step stall (that step's command
    # retires past its deadline) and the next copy must verify the context.
    # The scenario's own PASS (9/9 pixels via the 3D screen) rides along; the
    # `composed` verb, unarmed, is the control that prints none of the chain.
    out="$REPO_ROOT/build/warp-composed-stall.log"
    ssh "$HOST" "cd $RREPO && ${RENV}THYLACINE_GPU_DEV=virtio-gpu-gl-pci THYLACINE_TEST_LATCH_DEAD=1 expect tools/warp/composed-screen.exp" |
        tee "$out" || true
    echo "== composed-stall verdict =="
    python3 "$REPO_ROOT/tools/warp/composed-stall-verdict.py" "$out"
    ;;
composed-stall-verdict)
    python3 "$REPO_ROOT/tools/warp/composed-stall-verdict.py" "${2:?usage: composed-stall-verdict <log>}"
    ;;
prove)
    out="$REPO_ROOT/build/warp-prove.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-prove.exp" | tee "$out" || true
    echo "== prove verdict =="
    # The Warp-2 gate: the prover's OWN pass line (sentinel readback + the
    # post-destroy ctx count are asserted in-guest) AND the scenario pass
    # (the boot + login around it held). Either alone is not the gate.
    if grep -q "WARP-PROVE PASS" "$out" && grep -q "PASS: warp-prove" "$out"; then
        echo "WARP-2 GATE: VERIFIED"
    else
        echo "WARP-2 GATE: UNVERIFIED (need WARP-PROVE PASS + the scenario pass line)"
        exit 1
    fi
    ;;
fund)
    out="$REPO_ROOT/build/warp-fund.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-fund.exp" | tee "$out" || true
    echo "== fund verdict =="
    if grep -q "WARP-FUND PASS" "$out" && grep -q "PASS: warp-fund" "$out"; then
        echo "GPU FUNDING GATE: VERIFIED"
    else
        echo "GPU FUNDING GATE: UNVERIFIED (need WARP-FUND PASS + the scenario pass line)"
        exit 1
    fi
    ;;
ring)
    out="$REPO_ROOT/build/warp-ring.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-ring.exp" | tee "$out" || true
    echo "== ring verdict =="
    # The Warp-6 V-3a gate: the prover's OWN pass line (the ring round-trip +
    # F2 + I-45 + the I-9 re-scan discrimination are asserted in-guest) AND the
    # scenario pass (the boot + login around it held). Either alone is not it.
    if grep -q "WARP-RING PASS" "$out" && grep -q "PASS: warp-ring" "$out"; then
        echo "WARP-6 V-3a GATE: VERIFIED"
    else
        echo "WARP-6 V-3a GATE: UNVERIFIED (need WARP-RING PASS + the scenario pass line)"
        exit 1
    fi
    ;;
img)
    out="$REPO_ROOT/build/warp-img.log"
    # Same ServerAliveInterval reasoning as ring-host3d below: the exp STREAMS
    # the guest pty over this SSH and the venus boot has a long quiet phase, so
    # keepalives keep the tunnel from dropping an idle stream.
    ssh -o ServerAliveInterval=15 -o ServerAliveCountMax=20 "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-img.exp" | tee "$out" || true
    echo "== img verdict =="
    # The W-3c-1 gate: the prover's OWN pass line (the presentable ABI driven
    # over 9P -- four malformed registrations refused, the accepted shape
    # echoed by info, a duplicate handle refused, destroy freeing both the
    # namespace entry and the handle, res_id monotonic) AND the scenario pass
    # (the boot + login around it held). Either alone is not the gate.
    #
    # A SKIP fails this loud, deliberately: the prover skips on a non-venus
    # device, and this scenario is only ever run on one that IS venus -- so a
    # skip here means the device was configured wrong, not that the gate is
    # inapplicable (#212: an arm that could not run has not succeeded).
    # F11: anchor on the "PASS (" paren -- present only in the guest's genuine
    # pass line, never in a harness timeout diagnostic's bracketed echo. The
    # ring-xproc sibling carries this exact fix; the conjunction below saved
    # this verb today, but that reasoning is the fragile kind the lesson was
    # recorded about.
    if grep -q "IMG PASS (" "$out" && grep -q "PASS: warp-img" "$out"; then
        echo "W-3c-1 PRESENTABLE ABI GATE: VERIFIED"
    else
        echo "W-3c-1 PRESENTABLE ABI GATE: UNVERIFIED"
        exit 1
    fi
    # The W-3c-2 gate: the Direct arm's four witnesses, conjoined -- the
    # compositor's OWN bind line (`scanout direct N img res R`, the
    # SET_SCANOUT_BLOB event), the guest's bound-observed line (the same
    # event seen through img/0/info -- two vantages, one fact), the driver's
    # pass line ("PASS (" anchored, per F11 above), and the scenario pass.
    # Any subset can be produced by a partial run; the conjunction cannot.
    if grep -qE "scanout direct [0-9]+ img res [0-9]+" "$out" \
        && grep -q "IMG-DIRECT bound observed" "$out" \
        && grep -q "IMG-DIRECT PASS (" "$out" \
        && grep -q "PASS: warp-img-direct" "$out"; then
        echo "W-3c-2 PRESENTABLE DIRECT-ARM GATE: VERIFIED"
    else
        echo "W-3c-2 PRESENTABLE DIRECT-ARM GATE: UNVERIFIED"
        exit 1
    fi
    # A closed window's withdrawn image: the client's word and the scenario's,
    # which asks for the compositor's lines of the scene and of the disable.
    if grep -q "IMG-CLOSE PASS (" "$out" && grep -q "PASS: warp-img-close" "$out"; then
        echo "CLOSED WINDOW'S IMAGE GATE: VERIFIED"
    else
        echo "CLOSED WINDOW'S IMAGE GATE: UNVERIFIED"
        exit 1
    fi
    ;;
ring-host3d)
    out="$REPO_ROOT/build/warp-ring-host3d.log"
    # ServerAliveInterval: the exp STREAMS the guest pty over this SSH, and the
    # venus boot has a long QUIET phase (the go8e-2 clangd probe indexes on the
    # Pi's SD card with no output). Over the Cloudflare tunnel an idle stream is
    # dropped ("closed by remote host"), unlike boot-probe.sh which POLLS a log
    # file and thus keeps the link busy. Keepalives make the stream link behave
    # like the polling one.
    ssh -o ServerAliveInterval=15 -o ServerAliveCountMax=20 "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-ring-host3d.exp" | tee "$out" || true
    echo "== ring-host3d verdict =="
    # The Warp-6 V-3b-2 gate: the prover's OWN pass line (HOST3D mint +
    # vkCreateRingMESA submit + host status&IDLE asserted in-guest, IDLE set AND
    # FATAL clear) AND the scenario pass (the boot + login around it held).
    # Either alone is not the gate. Needs a VENUS device; a non-venus host makes
    # the prover SKIP, which fails this gate loud (no PASS line) -- a SKIP here
    # is a device-config error, not a benign outcome.
    if grep -q "WARP-RING-HOST3D PASS" "$out" && grep -q "PASS: warp-ring-host3d" "$out"; then
        echo "WARP-6 V-3b-2 GATE: VERIFIED"
    else
        echo "WARP-6 V-3b-2 GATE: UNVERIFIED (need WARP-RING-HOST3D PASS + the scenario pass line)"
        exit 1
    fi
    ;;
ring-xproc)
    out="$REPO_ROOT/build/warp-ring-xproc.log"
    # ServerAliveInterval: same as ring-host3d -- the exp STREAMS the guest pty,
    # and the venus boot has a long QUIET clangd-index phase; keepalives keep the
    # Cloudflare-tunnel stream from being dropped ("closed by remote host").
    ssh -o ServerAliveInterval=15 -o ServerAliveCountMax=20 "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-ring-xproc.exp" | tee "$out" || true
    echo "== ring-xproc verdict =="
    # The V-3b-2 cross-Proc E2E gate: the prover's OWN pass line (park-on-mapped-
    # retire + park-held-under-refcount + reclaim-on-release + cross-conn ring
    # isolation + owed retires, all asserted in-guest via the hostmem-ring ctl ledger) AND the
    # scenario pass. Needs a VENUS device; a SKIP fails this gate loud.
    # F3: anchor on the "PASS (" paren -- present only in the guest's genuine
    # pass line, never in the harness timeout diagnostic's "[WARP-RING-XPROC PASS]".
    if grep -q "WARP-RING-XPROC PASS (" "$out" && grep -q "PASS: warp-ring-xproc" "$out"; then
        echo "WARP-6 V-3b-2 XPROC GATE: VERIFIED"
    else
        echo "WARP-6 V-3b-2 XPROC GATE: UNVERIFIED (need WARP-RING-XPROC PASS + the scenario pass line)"
        exit 1
    fi
    ;;
window)
    # Both sizes, or the pass says nothing: with one part the other program must be refused.
    for w in 4G 256M; do
        out="$REPO_ROOT/build/warp-window-$w.log"
        ssh -o ServerAliveInterval=15 -o ServerAliveCountMax=20 "$HOST" "cd $RREPO && ${RENV}WARP_WINDOW=$w expect tools/warp/warp-window.exp" | tee "$out" || true
        grep -q "PASS: warp-window: with a window of $w" "$out" || { echo "WARP WINDOW GATE: UNVERIFIED ($w)"; exit 1; }
    done
    echo "WARP WINDOW GATE: VERIFIED"
    ;;
handles)
    out="$REPO_ROOT/build/warp-handles.log"
    ssh -o ServerAliveInterval=15 -o ServerAliveCountMax=20 "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-handles.exp" | tee "$out" || true
    echo "== handles verdict =="
    # Vote M116: every buffer the GPU seam admits, each a handle in the compositor
    # and in Lictor, and a new client still served. The "PASS (" paren is only in
    # the guest's own line, never in a harness diagnostic's echo of the token.
    if grep -q "WARP-HANDLES PASS (" "$out" && grep -q "PASS: warp-handles" "$out"; then
        echo "HANDLE TABLE GATE: VERIFIED"
    else
        echo "HANDLE TABLE GATE: UNVERIFIED"
        exit 1
    fi
    ;;
reject)
    out="$REPO_ROOT/build/warp-reject.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-reject.exp" | tee "$out" || true
    echo "== #240 observation + the C-0d detector gate =="
    # AUDIT F8: this WAS report-only, and stayed that way after C-0d turned
    # it into a gate -- the conjunction below grepped `C0-REJECT` while the
    # detector's lines are prefixed `C0-DETECT`, so the command exited 0 on
    # `C0-DETECT FAIL(vacuous)`: exactly the outcome GPU-DESIGN 4.5.4b names
    # as the thing this gate exists to catch. It caught it once only because
    # a human was reading the output.
    #
    # SIX terms, each covering a different way to be wrong. Keep this
    # enumeration equal to the loop below: it read "Four terms" and listed
    # five for as long as the loop checked five, which is what a maintainer
    # asking "does the gate cover arm X?" actually reads (follow-up round F5).
    #   ANSWER=       the #240 measurement ran at all
    #   DETECT PASS   the detector DISCRIMINATES (rejected 1, healthy 0)
    #   STICKY PASS   a SECOND REAL probe still reads (1 0)
    #   F1 DEFENDED   a client that WRITES the probe's mark cannot blind it
    #   STAGING PASS  the create3d door ADMITS the Mesa staging/MSAA shape
    #                 (one page declared for real geometry) while still
    #                 refusing a malformed one -- the follow-up round's F1,
    #                 where the C-6b close's lower bound broke real clients
    #   LS-CI PASS    the SCENARIO completed -- without a completion term an
    #                 aborted run (ctx_field's fail() path, F9) still shows
    #                 ANSWER= and would read as verified.
    #
    # ROUND-2 F3: that last term was `C0-REJECT DONE`, which is exactly the
    # token warp-reject.exp's own header says never to key a pass on --
    # lc_expect writes its own pattern into its timeout text ("waiting for
    # [C0-REJECT DONE]"), so a guest that hung AFTER `C0-F1 DEFENDED` would
    # have had the fifth term supplied by the failure message itself, over a
    # run that never finished. I wrote that warning and then walked into it.
    # The defence I argued -- "a timeout also costs us the other terms" --
    # assumed the hang can only happen before they print, which is a guess
    # about hang location, not a property of the gate. `lc_pass`'s prefix
    # can only be produced by the success path, and it is what `prove`,
    # `tri` and `quake` already require.
    #
    # C-0d FABLE ROUND F6: the scenario is SELF-GATING now -- warp-prove
    # prints `C0-REJECT DONE` only when every C0 arm passed and
    # `C0-REJECT INCOMPLETE(<arm>)` otherwise, which warp-reject.exp
    # hard-fails on -- so a blind detector no longer reaches lc_pass at all.
    # The six terms stay as the belt to that brace: they name each arm, and
    # a scenario that passed for a reason this list does not know about
    # should still fail here.
    grep -E "C0-REJECT|C0-DETECT|C0-F1|C0-STAGING" "$out" || true
    ok=1
    for pat in "C0-REJECT ANSWER=" "C0-DETECT PASS" "C0-DETECT STICKY PASS" "C0-F1 DEFENDED" "C0-STAGING PASS" "LS-CI PASS: warp-prove reject"; do
        if ! grep -q "$pat" "$out"; then
            echo "#240 GATE FAIL -- missing: $pat"
            ok=0
        fi
    done
    if [ "$ok" != 1 ]; then
        exit 1
    fi
    echo "C-0d DETECTOR GATE: VERIFIED (discriminates + sticky + ran to completion)"
    ;;
readback)
    out="$REPO_ROOT/build/warp-readback.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-readback.exp" | tee "$out" || true
    echo "== Warp-C C-6: the compositor readback arm =="
    # The scenario is self-gating (`C6-READBACK DONE` prints only when every
    # verdict arm passed; INCOMPLETE(<arm>) hard-fails it), and the terms
    # below are the belt: each names an arm, and the LS-CI line requires
    # the SCENARIO to have completed (lc_pass's prefix, which only the
    # success path prints -- never the DONE token, which the timeout text
    # quotes; #186). F2B is a MEASUREMENT: printed, not required.
    grep -E "C6-RB|C6-READBACK" "$out" || true
    ok=1
    for pat in "C6-RB ARM PASS" "C6-RB GUARD PASS" "C6-RB DEEP PASS" "C6-RB LIVE PASS" "C6-RB DEADLINE PASS" "C6-RB ABANDON PASS" "C6-RB CREATE PASS" "C6-RB DESTROY PASS" "C6-RB FREE PASS" "C6-RB MINT PASS" "C6-RB NEWCOMER PASS" "C6-RB LINK PASS" "C6-RB AGAIN PASS" "C6-RB SHAPE PASS" "C6-RB TAKEN PASS" "C6-RB BUSY PASS" "C6-RB YIELD PASS" "C6-RB APART PASS" "C6-RB LIFT PASS" "C6-RB REOPEN PASS" "C6-RB CLEAN PASS" "LS-CI PASS: warp-prove readback"; do
        if ! grep -q "$pat" "$out"; then
            echo "C-6 GATE FAIL -- missing: $pat"
            ok=0
        fi
    done
    if [ "$ok" != 1 ]; then
        exit 1
    fi
    echo "WARP-C C-6 GATE: VERIFIED (readback arm taken + deep queue paid by the device + dispatch answered inside budget + busy read as busy)"
    ;;
tri)
    out="$REPO_ROOT/build/warp-tri.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/virgl-prove.exp" | tee "$out" || true
    echo "== tri verdict =="
    # The Warp-3 gate, same two-line shape as prove: the prover's own pass
    # (GL_RENDERER discriminator + clear/triangle pixels through the fenced
    # readback, asserted in-guest) AND the scenario pass around it. The
    # prover cannot pass on a llvmpipe fallback by construction (no CAP_JIT
    # walk), so the anchor's job is only "the success path printed it" --
    # and only the success path can (#186: the expect script's own failure
    # text quotes the pattern it waited for, which is why the SCENARIO line
    # is required alongside).
    # The scenario anchor is lc_pass's OWN prefix ("LS-CI PASS: virgl-prove:"),
    # NOT the command path: lc_run_expect's TIMEOUT text is the only place the
    # path appears next to PASS ("waiting for [...] during 'output-of:
    # /clade/bin/virgl-prove'"), so the original path-shaped anchor matched no
    # passing run and could never fire (first contact: triangle rendered,
    # verdict UNVERIFIED).
    if grep -q "VIRGL-PROVE PASS" "$out" && grep -q "LS-CI PASS: virgl-prove:" "$out"; then
        echo "WARP-3 GATE: VERIFIED"
    else
        echo "WARP-3 GATE: UNVERIFIED (need VIRGL-PROVE PASS + the scenario pass line)"
        exit 1
    fi
    ;;
quake)
    # DETACHED transport (W-4): same shape as quake-vk below, for the same
    # reason -- this arm was the last attached long-ssh measurement, and the
    # tunnel has eaten two of those mid-stream. The remote expect writes a
    # remote file and survives the ssh; this side polls the pid with the
    # VALUE discipline (empty = no information; GONE needs two consecutive
    # polls) and fetches the log at the end.
    out="$REPO_ROOT/build/warp-quake.log"
    rlog="warp/quake-remote.log"
    # Round-7 F2, same five arms as quake-vk below: single-flight refusal
    # (#224), archive-not-delete (#223), ServerAlive on every channel (the
    # hung-spawn flavor), numeric rpid validation, and a wait bound above
    # the exp's own worst case.
    if ssh -o ConnectTimeout=20 "$HOST" "ps -eo args | grep -q '[e]xpect tools/warp/' || ps -eo args | grep -q '[q]emu-system.*warp/pool'" 2>/dev/null; then
        echo "== quake: REFUSED -- a prior warp run is alive on $HOST (its log is ~/warp/*.log; kill by PID or wait)"
        exit 2
    fi
    rpid=$(ssh -o ConnectTimeout=20 -o ServerAliveInterval=15 -o ServerAliveCountMax=4 "$HOST" "cd $RREPO && ([ -f ~/$rlog ] && mv ~/$rlog ~/$rlog.prev.\$(date +%s) || true) && ${RENV}nohup expect tools/warp/glq-virgl.exp > ~/$rlog 2>&1 < /dev/null & echo \$!")
    if ! [[ "$rpid" =~ ^[0-9]+$ ]]; then
        echo "== quake: spawn echo invalid ('$rpid') -- the channel failed; check: ssh $HOST 'ps -eo pid,args | grep [e]xpect'"
        exit 1
    fi
    echo "== quake detached on $HOST (remote pid $rpid; log ~/$rlog) =="
    wait_max=$(( ( ${GLQ_FPS_WAIT:-1800} + 3600 ) / 30 ))
    tries=0
    gone=0
    while :; do
        st=$(ssh -o ConnectTimeout=20 -o ServerAliveInterval=15 -o ServerAliveCountMax=4 "$HOST" "ps -p $rpid > /dev/null 2>&1 && echo ALIVE || echo GONE" 2>/dev/null)
        case "$st" in
            ALIVE) gone=0 ;;
            GONE)  gone=$((gone + 1)); [[ $gone -ge 2 ]] && break ;;
            *)     ;; # ssh failed: no information, retry
        esac
        tries=$((tries + 1))
        if [[ $tries -gt $wait_max ]]; then
            echo "== quake: still waiting after $((wait_max * 30 / 60)) min (past the exp's own worst case) -- giving up the wait (run may continue remotely)"
            break
        fi
        sleep 30
    done
    fetched=""
    for i in 1 2 3; do
        if scp -q "$HOST:$rlog" "$out"; then fetched=1; break; fi
        sleep 10
    done
    [[ -n "$fetched" ]] || { echo "== quake: log fetch FAILED after 3 attempts"; exit 1; }
    echo "== quake verdict =="
    # The Warp-4 gate: the tri two-line shape plus the swap certification.
    # GLQ-VIRGL PASS = every gated leg held in-script (virgl renderer +
    # composed dump + the direct-switch say line + direct dump + demo
    # completion + the eviction leg); the LS-CI line = the scenario around
    # it (boot + login + teardown) held; SWAPPED = the figures measured
    # swapping, so the run is void regardless of the other two.
    if grep -q "GLQ-VIRGL SWAPPED" "$out"; then
        echo "WARP-4 GATE: SWAPPED -- figures measure swapping, DISCARD"
        exit 1
    fi
    if grep -q "GLQ-VIRGL PASS" "$out" && grep -q "LS-CI PASS: glq-virgl:" "$out"; then
        grep "GLQ-VIRGL" "$out"
        echo "WARP-4 GATE: VERIFIED"
    else
        echo "WARP-4 GATE: UNVERIFIED (need GLQ-VIRGL PASS + the scenario pass line)"
        grep -m1 "LS-CI FAIL" "$out" || true
        exit 1
    fi
    # Fetch the dumps: the orientation strips are calibrated look-first
    # against the real frames before any threshold gates on them.
    scp -q "$HOST:warp/glq-virgl-1.png" "$HOST:warp/glq-virgl-2.png" \
        "$REPO_ROOT/build/" 2>/dev/null || echo "(dump fetch failed -- non-fatal)"
    ;;
quake-vk)
    # Warp W-4: vkQuake on venus -- the vk half of the ratified FPS
    # comparison (the GL half is the `quake` verb re-run FRESH the same
    # day; #236: a stale figure is a different number in the same units).
    # Same gate shape as `quake`: the exp's own PASS + the scenario pass
    # line, SWAPPED voids the figures regardless.
    #
    # DETACHED transport (W-4 run 4): the cloudflare tunnel dropped
    # mid-stream 10 minutes into an attached run and took the ENTIRE
    # record with it -- the expect ran on, played the whole demo, exited
    # cleanly, and every line (the FPS figure included) had gone to a
    # dead pipe; lc_step's file needs LS_CI_STEPS, which this path does
    # not set. So the remote expect writes a REMOTE file and survives
    # the ssh; this side polls the pid over fresh connections and
    # fetches the log at the end. A lost poll connection costs a retry,
    # never the run.
    out="$REPO_ROOT/build/warp-quake-vk.log"
    rlog="warp/quake-vk-remote.log"
    # Round-7 F2: the spawn half gets the same distrust as the poll half.
    # (a) Single-flight refusal (the #224 idiom): a live warp run on the
    # host still OWNS the fixed-path fixtures -- spawning beside it would
    # clobber its live VM's backing (the never-re-bake-under-a-live-VM
    # class) and delete its log.
    if ssh -o ConnectTimeout=20 "$HOST" "ps -eo args | grep -q '[e]xpect tools/warp/' || ps -eo args | grep -q '[q]emu-system.*warp/pool'" 2>/dev/null; then
        echo "== quake-vk: REFUSED -- a prior warp run is alive on $HOST (its log is ~/warp/*.log; kill by PID or wait)"
        exit 2
    fi
    # (b) Archive, never delete (#223) -- the prior log is evidence.
    # (c) ServerAlive bounds a HUNG channel (the F2 third flavor, live
    # 2026-08-31: the spawn substitution hung ~17 min on the tunnel while
    # the remote run proceeded healthily).
    rpid=$(ssh -o ConnectTimeout=20 -o ServerAliveInterval=15 -o ServerAliveCountMax=4 "$HOST" "cd $RREPO && ([ -f ~/$rlog ] && mv ~/$rlog ~/$rlog.prev.\$(date +%s) || true) && ${RENV}nohup expect tools/warp/vkq-venus.exp > ~/$rlog 2>&1 < /dev/null & echo \$!")
    # (d) A non-numeric echo is a failed spawn CHANNEL, never a verdict
    # about the run -- it may or may not exist remotely. Refuse to poll
    # garbage (ps -p '' reads as GONE and abandons a live run).
    if ! [[ "$rpid" =~ ^[0-9]+$ ]]; then
        echo "== quake-vk: spawn echo invalid ('$rpid') -- the channel failed; check: ssh $HOST 'ps -eo pid,args | grep [e]xpect'"
        exit 1
    fi
    echo "== quake-vk detached on $HOST (remote pid $rpid; log ~/$rlog) =="
    # The poll prints a VALUE and treats empty output as NO INFORMATION,
    # never as "the process died" -- a dropped tunnel connection returns
    # nonzero exactly like a dead pid does, and the first version of this
    # loop conflated them (the recorded watcher-discipline defect,
    # rebuilt here and caught by the same tunnel drop it was built for:
    # one drop killed the local wait while the remote run played on).
    # GONE must be seen on two CONSECUTIVE polls to count.
    # Round-7 F2 (e): the wait bound sits ABOVE the exp's own worst case
    # (two legs of fps_wait + boot/device/init/restore margins), so a
    # worst-case-slow run is never abandoned by its own harness.
    wait_max=$(( ( ${VKQ_FPS_WAIT:-1800} * 2 + 3600 ) / 30 ))
    tries=0
    gone=0
    while :; do
        st=$(ssh -o ConnectTimeout=20 -o ServerAliveInterval=15 -o ServerAliveCountMax=4 "$HOST" "ps -p $rpid > /dev/null 2>&1 && echo ALIVE || echo GONE" 2>/dev/null)
        case "$st" in
            ALIVE) gone=0 ;;
            GONE)  gone=$((gone + 1)); [[ $gone -ge 2 ]] && break ;;
            *)     ;; # ssh failed: no information, retry
        esac
        tries=$((tries + 1))
        if [[ $tries -gt $wait_max ]]; then
            echo "== quake-vk: still waiting after $((wait_max * 30 / 60)) min (past the exp's own worst case) -- giving up the wait (run may continue remotely)"
            break
        fi
        sleep 30
    done
    fetched=""
    for i in 1 2 3; do
        if scp -q "$HOST:$rlog" "$out"; then fetched=1; break; fi
        sleep 10
    done
    [[ -n "$fetched" ]] || { echo "== quake-vk: log fetch FAILED after 3 attempts"; exit 1; }
    exec "$REPO_ROOT/tools/warp-host.sh" quake-vk-verdict "$out"
    ;;
quake-vk-verdict)
    # The W-4 vk gate's verdict as its OWN verb (round-7 F9): `quake-vk`
    # fetches then execs this; tools/test-venus-verdict.sh drives it
    # against crafted logs. Same one-implementation-two-callers rule as
    # venus-verdict -- for its first three lives this block ran only at
    # the tail of a ~25-minute remote run, which is a verdict nothing
    # can afford to sabotage-test.
    qlog="${2:?usage: warp-host.sh quake-vk-verdict <run.log>}"
    echo "== quake-vk verdict =="
    if grep -q "VKQ-VENUS SWAPPED" "$qlog"; then
        echo "W-4 VK GATE: SWAPPED -- figures measure swapping, DISCARD"
        exit 1
    fi
    if grep -q "VKQ-VENUS PASS" "$qlog" && grep -q "LS-CI PASS: vkq-venus:" "$qlog"; then
        grep "VKQ-VENUS" "$qlog"
        echo "W-4 VK GATE: VERIFIED"
    else
        echo "W-4 VK GATE: UNVERIFIED (need VKQ-VENUS PASS + the scenario pass line)"
        grep -m1 "LS-CI FAIL" "$qlog" || true
        exit 1
    fi
    ;;
decomp)
    # #196: the throughput decomposition -- `decomp gl` (virgl, both
    # present arms) then `decomp 2d` (llvmpipe, the resolution-matched
    # software control + the pegged-CPU calibration). Figures REPORTED;
    # the verdict conjunction gates only the structural legs.
    sub="${2:-}"
    if [[ "$sub" != gl && "$sub" != 2d ]]; then
        echo "usage: tools/warp-host.sh decomp gl|2d"
        exit 2
    fi
    # WARP_DISPLAY=dbus-gl (Warp-C C-4) runs the gl legs on the no-readback
    # display lane; the log name carries the lane so two lanes' figures never
    # overwrite each other.
    out="$REPO_ROOT/build/warp-decomp-$sub${WARP_DISPLAY:+-$WARP_DISPLAY}.log"
    ssh "$HOST" "cd $RREPO && WARP_DECOMP_DEV=$sub ${RENV}expect tools/warp/glq-decomp.exp" | tee "$out" || true
    echo "== decomp $sub verdict =="
    if grep -q "GLQ-DECOMP SWAPPED" "$out"; then
        echo "DECOMP $sub: SWAPPED -- discard the flagged figure(s), rerun"
        exit 1
    fi
    if grep -q "GLQ-DECOMP PASS $sub" "$out" && grep -q "LS-CI PASS: glq-decomp-$sub:" "$out"; then
        grep "GLQ-DECOMP" "$out"
        echo "DECOMP $sub: MEASURED"
    else
        echo "DECOMP $sub: UNVERIFIED (need GLQ-DECOMP PASS $sub + the scenario pass line)"
        exit 1
    fi
    ;;
wedge)
    # #210: the direct-arm wedge autopsy. The verdicts are evidence either
    # way (PROGRESSES isolates pacing; WEDGED captures kstacks), so the
    # gate is only that the probe ran to completion.
    out="$REPO_ROOT/build/warp-wedge.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/glq-wedge-probe.exp" | tee "$out" || true
    echo "== wedge verdict =="
    if grep -q "WEDGE-PROBE PASS" "$out" && grep -q "LS-CI PASS: glq-wedge-probe:" "$out"; then
        grep "WEDGE-PROBE" "$out" | grep -v AUTOPSY- | head -8
        echo "WEDGE PROBE: CAPTURED"
    else
        echo "WEDGE PROBE: UNVERIFIED (need WEDGE-PROBE PASS + the scenario pass line)"
        exit 1
    fi
    ;;
quarry-bench)
    # The in-guest renderer comparison, and -- with QUARRY_LEGS -- the
    # same-lane RESOLUTION SWEEP for #215.
    #
    # Same-lane is the whole point. The standing figures pair quarry at the
    # engine default against the wedge-probe lane at 1280x800, and those two
    # differ in more than resolution (the rp7 pacer wrapper, -noglcompression),
    # so the apparent resolution-invariance of hw-gl is a LEAD, not a datum.
    # One lane, one boot, several modes settles it.
    #
    #   QUARRY_LEGS="sw@320x240 sw@1280x800 hw-gl@320x240 hw-gl@1280x800" \
    #     WARP_HOST=thyla-pi WARP_ACCEL=kvm tools/warp-host.sh quarry-bench
    #
    # The sw legs are the POSITIVE CONTROL and are not optional: a software
    # rasterizer is fill-bound, so its fps must fall with pixel count. Without
    # them a flat hw-gl curve cannot be told apart from a -width that never
    # took effect -- both look identical. quarry's own per-leg mode-witness
    # (`+vid_describecurrentmode`) is the second, independent check.
    out="$REPO_ROOT/build/quarry-bench.log"
    ssh "$HOST" "cd $RREPO && ${QUARRY_LEGS:+QUARRY_LEGS='$QUARRY_LEGS' }${RENV}expect tools/warp/quarry-bench.exp" | tee "$out" || true
    echo "== mode witnesses (the resolution each leg ACTUALLY ran at) =="
    grep -E "mode-witness" "$out" || echo "(none -- resolutions unverified)"
    echo "== the bench table =="
    sed -n '/^renderer  */,/^ *$/p' "$out" || true
    if grep -q "MISMATCH\|mode-witness ABSENT" "$out"; then
        echo "WARNING: at least one leg did not run at the resolution it was given."
        echo "         Treat the fps column as unattributed until that is explained."
    fi
    ;;
poison-retire)
    out="$REPO_ROOT/build/warp-poison-retire.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-poison-retire.exp" | tee "$out" || true
    echo "== poison-retire verdict =="
    grep -E 'POISON-RETIRE|retirement refused' "$out" || true
    if grep -q "LS-CI PASS: warp-poison-retire" "$out"; then
        echo "POISON-RETIRE: VERIFIED"
    else
        echo "POISON-RETIRE: UNVERIFIED (the scenario's own pass line is missing -- read $out)"
        exit 1
    fi
    ;;
set-aside-late)
    out="$REPO_ROOT/build/warp-set-aside-late.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-set-aside-late.exp" | tee "$out" || true
    echo "== set-aside-late verdict =="
    grep -aE 'LATE-HOLD|LATE-CHECK|set aside|earlier compositor' "$out" || true
    if grep -aq "LS-CI PASS: warp-set-aside-late" "$out"; then
        echo "SET-ASIDE-LATE: VERIFIED"
    else
        echo "SET-ASIDE-LATE: UNVERIFIED (the scenario's own pass line is missing -- read $out)"
        exit 1
    fi
    ;;
ring-late)
    out="$REPO_ROOT/build/warp-ring-late.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-ring-late.exp" | tee "$out" || true
    echo "== ring-late verdict =="
    grep -aE 'RING-LATE|set aside' "$out" || true
    if grep -aq "LS-CI PASS: warp-ring-late" "$out"; then
        echo "RING-LATE: VERIFIED"
    else
        echo "RING-LATE: UNVERIFIED (the scenario's own pass line is missing -- read $out)"
        exit 1
    fi
    ;;
gap-late)
    out="$REPO_ROOT/build/warp-gap-late.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-gap-late.exp" | tee "$out" || true
    echo "== gap-late verdict =="
    grep -aE 'test-gap-late:|set aside|retired the gone' "$out" || true
    if grep -aq "LS-CI PASS: warp-gap-late" "$out"; then
        echo "GAP-LATE: VERIFIED"
    else
        echo "GAP-LATE: UNVERIFIED (the scenario's own pass line is missing -- read $out)"
        exit 1
    fi
    ;;
pair-restart)
    out="$REPO_ROOT/build/warp-pair-restart.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/warp-pair-restart.exp" | tee "$out" || true
    echo "== pair-restart verdict =="
    grep -aE 'test-bringup-death|warden: lictor|Vulkan is off' "$out" || true
    if grep -aq "LS-CI PASS: warp-pair-restart" "$out"; then
        echo "PAIR-RESTART: VERIFIED"
    else
        echo "PAIR-RESTART: UNVERIFIED (the scenario's own pass line is missing -- read $out)"
        exit 1
    fi
    ;;
quarry-wedge)
    # #232: does killing a live GL client wedge the console? The scenario is
    # a DISCRIMINATOR, so its job is to answer, not to pass -- a no-wedge run
    # is as informative as a wedge. The gate is therefore "a verdict was
    # reached", and every verdict line is echoed here.
    out="$REPO_ROOT/build/quarry-wedge.log"
    ssh "$HOST" "cd $RREPO && ${RENV}expect tools/warp/quarry-wedge.exp" | tee "$out" || true
    echo "== #232 verdict =="
    grep -E "^\s*(\[step\])?\s*#232 " "$out" || true
    if grep -q "#232 VERDICT" "$out"; then
        echo "#232 DISCRIMINATOR: ANSWERED (see the verdict lines above)"
    else
        echo "#232 DISCRIMINATOR: NO VERDICT (the run died before deciding -- read $out)"
        exit 1
    fi
    ;;
native-bench)
    # GPU-DESIGN 13: the HW-GL exit bar's NATIVE anchor. Runs on the GL host
    # itself (native V3D vs native llvmpipe, surfaceless) -- no guest, no
    # accel plumbing. The ratio it prints is the reference the guest quake/
    # decomp ratio is held against.
    out="$REPO_ROOT/build/warp-native-bench.log"
    ssh "$HOST" "bash $RREPO/tools/warp/native-gl-bench.sh" | tee "$out"
    echo "== native-bench verdict =="
    if grep -q "NATIVE-BENCH RATIO:" "$out"; then
        grep -e "^NGB " -e "NATIVE-BENCH RATIO:" "$out"
        echo "NATIVE-BENCH: MEASURED"
    else
        echo "NATIVE-BENCH: UNVERIFIED (throttled, unparsed, or build failed)"
        exit 1
    fi
    ;;
wedge-gate)
    # #210 audit F2: the REGRESSION gate. Both legs must PROGRESS; any
    # WEDGED verdict lc_fails inside the probe (WARP_WEDGE_EXPECT=progress),
    # and this arm additionally requires BOTH progress lines -- so a
    # recurrence of the second-launch fence deadlock is red here, not
    # "captured". The pre-fix code fails leg 2 by construction.
    out="$REPO_ROOT/build/warp-wedge-gate.log"
    ssh "$HOST" "cd $RREPO && WARP_WEDGE_EXPECT=progress ${RENV}expect tools/warp/glq-wedge-probe.exp" | tee "$out" || true
    echo "== wedge-gate verdict =="
    if grep -q "WEDGE-PROBE PACED: PROGRESSES" "$out" \
        && grep -q "WEDGE-PROBE UNPACED: PROGRESSES" "$out" \
        && grep -q "LS-CI PASS: glq-wedge-probe:" "$out"; then
        echo "WEDGE GATE: PASS (both legs progress)"
    else
        echo "WEDGE GATE: FAIL (a leg wedged or the probe died -- the #210 class)"
        exit 1
    fi
    ;;
p2)
    # GPU-DESIGN 4.5.4: does a blit on the compositor's ctx observe the client
    # ctx's FINISHED frame with nothing ordering them? Host-side, no guest.
    d='~/warp/p1b'
    ssh "$HOST" "mkdir -p $d && cd $d && for f in virglrenderer.h virgl_protocol.h virgl_hw.h; do
        [ -s \$f ] || curl -sSfL -o \$f https://gitlab.freedesktop.org/virgl/virglrenderer/-/raw/main/src/\$f || exit 1
      done
      [ -s virgl-version.h ] || printf '%s\n' '#define VIRGL_VERSION_MAJOR 1' '#define VIRGL_VERSION_MINOR 9' '#define VIRGL_VERSION_MICRO 0' '#define VIRGL_VERSION_STRING \"1.9.0\"' > virgl-version.h" || {
        echo "P2: header fetch failed"; exit 1; }
    scp -q "$REPO_ROOT/tools/warp/p2-cross-ctx-order.c" "$HOST:$d/" || exit 1

    out="$REPO_ROOT/build/warp-p2.log"
    ssh "$HOST" "cd $d && gcc -O1 -g -Wall -Wextra -I. -o p2 p2-cross-ctx-order.c -l:libvirglrenderer.so.1 || exit 1
      for dep in ${P2_DEPTHS:-24 64 256}; do
        echo \"===== depth=\$dep =====\"
        P2_DEPTH=\$dep P2_TRIALS='${P2_TRIALS:-150}' timeout 900 ./p2 2>&1
      done" | tee "$out" || true

    echo "== P2 verdict =="
    # THE SENSITIVITY TERM IS THE ONE THAT MATTERS. A clean UNSYNCED result is
    # equally consistent with "ordering holds" and "this probe cannot see a
    # stale read" -- so the INVERTED arm, which is stale BY CONSTRUCTION, must
    # have mismatched on every trial before a clean measurement means anything.
    # Requiring only the verdict line would accept a blind probe's silence.
    runs=$(grep -c "^===== depth=" "$out" || true)
    sens=$(grep -c "the probe CAN see a stale read" "$out" || true)
    verd=$(grep -c "REORDERING OBSERVED" "$out" || true)
    reord=$(grep -c "^  REORDERING OBSERVED" "$out" || true)
    instr=$(grep -c "INSTRUMENT FAILURE" "$out" || true)
    if [ "$runs" -ge 1 ] && [ "$sens" = "$runs" ] && [ "$verd" = "$runs" ] && [ "$instr" = 0 ] && [ "$reord" = 0 ]; then
        grep -E "UNSYNCED|NO REORDERING" "$out"
        echo "P2 GATE: PASS -- sensitivity proven on every run, no reordering observed"
    elif [ "$reord" -gt 0 ]; then
        echo "P2 GATE: HAZARD OBSERVED -- the blit did NOT see the finished frame."
        echo "  This is a REAL finding, not a broken run: C-1 must model it before C-4"
        echo "  removes the readback. See $out"
        exit 1
    else
        echo "P2 GATE: NO VERDICT (runs=$runs sensitivity=$sens verdicts=$verd instrument-failures=$instr)"
        echo "  a clean UNSYNCED arm without the sensitivity term is not a result"
        exit 1
    fi
    ;;
p1b)
    # GPU-DESIGN 4.5.4: does an explicit ctx_attach_resource permit the
    # cross-context blit that P1a proved is refused WITHOUT one? Runs entirely
    # host-side, against virglrenderer directly -- no guest, no accel plumbing
    # -- because the in-guest path is circular: P1b gates C-2, and the verb it
    # needs is what C-2 would build.
    #
    # Headers are FETCHED (1.9.0, matching the runtime) rather than taken from
    # Debian's libvirglrenderer-dev, which is 1.1.0. A header from one ABI over
    # a runtime from another is the setup that yields a confident wrong answer.
    d='~/warp/p1b'
    ssh "$HOST" "mkdir -p $d && cd $d && for f in virglrenderer.h virgl_protocol.h virgl_hw.h; do
        [ -s \$f ] || curl -sSfL -o \$f https://gitlab.freedesktop.org/virgl/virglrenderer/-/raw/main/src/\$f || exit 1
      done
      [ -s virgl-version.h ] || printf '%s\n' '#define VIRGL_VERSION_MAJOR 1' '#define VIRGL_VERSION_MINOR 9' '#define VIRGL_VERSION_MICRO 0' '#define VIRGL_VERSION_STRING \"1.9.0\"' > virgl-version.h" || {
        echo "P1B: header fetch failed"; exit 1; }
    scp -q "$REPO_ROOT/tools/warp/p1b-cross-ctx-blit.c" "$HOST:$d/" || exit 1

    out="$REPO_ROOT/build/warp-p1b.log"
    ssh "$HOST" "cd $d && gcc -O1 -g -Wall -Wextra -I. -o p1b p1b-cross-ctx-blit.c -l:libvirglrenderer.so.1 || exit 1
      echo '===== ARM 1: WITH attach ====='
      timeout 120 ./p1b 2>&1
      echo '===== ARM 2: WITHOUT attach (control) ====='
      P1B_NO_ATTACH=1 timeout 120 ./p1b 2>&1" | tee "$out" || true

    echo "== P1b verdict =="
    # FOUR terms, because each single one is satisfiable by a different broken
    # instrument -- the failure the `reject` verb above documents (a gate that
    # grepped the wrong prefix and exited 0 on its own FAIL) is the standing
    # warning here:
    #   WORKS          the attached arm actually moved pixels
    #   CONTROL        the UNATTACHED arm was refused. Without this the whole
    #                  result is vacuous: a renderer that isolates nothing
    #                  passes the first term identically, and the two readings
    #                  are opposite for I-45.
    #   CONFIRMED x2   a SAME-context blit moved pixels in BOTH arms, so a
    #                  mis-encoded blit cannot masquerade as a refusal
    #   no failures    no CHECK() tripped in either arm
    ok_works=$(grep -c "WORKS: an attached cross-context blit" "$out" || true)
    ok_ctl=$(grep -c "CONTROL AS EXPECTED" "$out" || true)
    ok_enc=$(grep -c "blit encoding CONFIRMED working" "$out" || true)
    bad=$(grep -c "checks failed: [1-9]" "$out" || true)
    if [ "$ok_works" -ge 1 ] && [ "$ok_ctl" -ge 1 ] && [ "$ok_enc" -ge 2 ] && [ "$bad" = 0 ]; then
        echo "P1b GATE: PASS -- attach permits the blit, absence of attach refuses it"
    else
        echo "P1b GATE: UNVERIFIED (works=$ok_works control=$ok_ctl encoding=$ok_enc failed=$bad)"
        echo "  a missing CONTROL term is not a weaker pass -- it is NO result"
        exit 1
    fi
    ;;
*)
    usage
    ;;
esac
