#!/usr/bin/env bash
# pool-edit.sh -- look into, or change, the disk of a machine that is off.
#
#   tools/pool-edit.sh <pool.img> "<command>" ...
#
# Serves the image with this tree's own file server for the length of the call, as the build does,
# and runs each command with stratum-fs, in order, up to the first that fails. A command is a line
# of words without quotes: ls, stat, mv, rm, mkdir, chmod and so on (`stratum-fs help`). Two of
# them name a file of the host behind the path:
#
#   read  <path> <file>    the file's bytes go into <file>
#   write <path> <file>    the file is written over with those of <file>
#
# What a command changed is saved when it returns. Every file belongs to the system principal, and
# so does the caller. The key is the build's own (build/fixtures/system.key; THYLACINE_POOL_KEY names
# another, as for a copy of the system's disk). For scenarios that
# damage a disk, and for a person who wants to see one. An image that a machine runs on is refused.
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$REPO/build/host-stratum/src/cmd"
SYSTEM=4294967294

die() { echo "pool-edit: $*" >&2; exit 1; }

[[ $# -ge 2 ]] || die "usage: pool-edit.sh <pool.img> \"<command>\" ..."
IMG="$1"; shift
[[ -f "$IMG" ]] || die "no such image: $IMG"
for line in "$@"; do
    [[ "$line" != *$'\n'* ]] || die "a command is one line: $line"
    set -f; read -ra w <<< "$line"; set +f
    case "${w[0]:-}:${#w[@]}" in
        read:3|write:3) ;;
        read:*|write:*) die "want: ${w[0]} <path> <file>, not: $line" ;;
        :*)             die "an empty command" ;;
    esac
done
[[ -x "$BIN/stratumd/stratumd" && -x "$BIN/stratum-fs/stratum-fs" ]] \
    || die "the build's file server is not there ($BIN): run tools/build.sh first"
command -v python3 > /dev/null || die "python3 is not there: it holds the lock on the image"

D="$(mktemp -d "${TMPDIR:-/tmp}/pe.XXXXXX")"
PID=
HOLDER=
finish() {
    [[ -z "$PID" ]] || { kill -TERM "$PID" 2>/dev/null || true; wait "$PID" 2>/dev/null || true; }
    # The next user of the image may come at once: the lock is gone when this returns.
    [[ -z "$HOLDER" ]] || { exec 9>&-; wait "$HOLDER" 2>/dev/null || true; }
    rm -rf "${D:?}"
}
trap finish EXIT
trap 'exit 1' INT TERM

# The file server takes an flock on its image and QEMU fcntl locks. On Linux neither sees the
# other's, so an fcntl lock is held here until this script and its server have ended, however they
# do: its holder reads a pipe that only these two have open. On macOS the two kinds are in each
# other's way: there the lock is only asked for, and the server's own keeps a machine out.
mkfifo "$D/hold"
python3 -c 'import fcntl, sys
f = open(sys.argv[1], "r+b")
fcntl.lockf(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
if sys.platform == "darwin": f.close()
open(sys.argv[2], "w").close()
sys.stdin.read()' "$IMG" "$D/held" < "$D/hold" 2> /dev/null &
LOCK=$!
exec 9> "$D/hold"
HOLDER=$LOCK
while [[ ! -e "$D/held" ]]; do
    kill -0 "$HOLDER" 2>/dev/null || die "a machine runs on $IMG, or it may not be written"
    sleep 0.05
done
SOCK="$D/s"
# The path of a socket has room for 103 bytes on macOS and 107 on Linux.
[[ ${#SOCK} -le 103 ]] || die "the path of the socket is too long: $SOCK"

"$BIN/stratumd/stratumd" "$IMG" --listen "$SOCK" --keyfile "${THYLACINE_POOL_KEY:-$REPO/build/fixtures/system.key}" \
    --root-dataset 1 --backlog 4 --bake-owner-uid $SYSTEM --bake-owner-gid $SYSTEM \
    > "$D/log" 2>&1 &
PID=$!
for ((i = 0; i < 100; i++)); do
    [[ -S "$SOCK" ]] && break
    kill -0 "$PID" 2>/dev/null || break
    sleep 0.1
done
[[ -S "$SOCK" ]] || { cat "$D/log" >&2; die "the file server does not serve $IMG"; }

fs() { "$BIN/stratum-fs/stratum-fs" -s "$SOCK" "$@"; }
for line in "$@"; do
    set -f; read -ra w <<< "$line"; set +f
    case "${w[0]:-}:${#w[@]}" in
        read:3)  fs read "${w[1]}" > "${w[2]}" ;;
        write:3) fs write "${w[1]}" < "${w[2]}" ;;
        *)       fs "${w[@]}" ;;
    esac || die "failed: $line"
done
fs sync || die "failed: sync"
