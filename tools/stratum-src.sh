# tools/stratum-src.sh -- where Stratum's source tree is, whether it is the tree and one
# that this tree can start, and whether a build dir is its.
#
# Stratum's tree is at the root of its repository. A checkout from before it moved there
# has it under v2/ and the old prototype's tree at the root, which configures but has no
# stratumd target, failing with an error that names no fix; such a checkout is refused
# first, with how to bring it up to date. Sourced by build.sh; tools/test-stratum-src.sh
# runs it against made-up checkouts.
#
# bash 3.2 safe.

# The tree to build: $STRATUM_SRC when set, else the checkout beside the others.
stratum_src_dir() {
    if [[ -n "${STRATUM_SRC:-}" ]]; then
        printf '%s\n' "$STRATUM_SRC"
        return 0
    fi
    printf '%s\n' "$HOME/projects/stratum"
}

# The options that /bin/joey starts stratumd with, one a line: those in its strings between
# the first name of a stratumd and the last sentence of the boot's.
stratumd_options() {
    sed -n '/"stratumd\\0/,/stratumd-boot t_spawn_full_argv FAILED/p' "$STRATUM_JOEY" 2>/dev/null |
        sed 's://.*::' | grep -oE -- '--[a-z][a-z-]*' | sort -u
}
STRATUM_JOEY="${STRATUM_JOEY:-$(dirname "${BASH_SOURCE[0]}")/../usr/joey/joey.c}"

# True when the stratumd of SOURCE_DIR takes every option that this tree's joey starts it
# with. One that does not know an option ends there, so the image would build and the
# machine would never come up.
stratum_src_starts() {   # SOURCE_DIR WHO
    local src="$1" who="$2" options o lacks=""
    options="$(stratumd_options)" || options=""
    if [[ "$options" != *--listen* || "$options" != *--keyfile* ]]; then
        echo "==> $who: $STRATUM_JOEY does not show which options it starts stratumd with (tools/stratum-src.sh, stratumd_options)" >&2
        return 1
    fi
    for o in $options; do
        grep -qF -- "\"$o\"" "$src/src/cmd/stratumd/run.c" 2>/dev/null || lacks="$lacks $o"
    done
    [[ -n "$lacks" ]] || return 0
    echo "==> $who: the stratumd of $src does not take$lacks, which this tree's joey starts it with: the image would build, and the machine would not come up" >&2
    printf '    bring it up to date: git -C %q pull --ff-only (with its local changes committed or stashed first),\n' "$src" >&2
    echo "    or set STRATUM_SRC to a checkout that is up to date" >&2
    return 1
}

# True when SOURCE_DIR is Stratum's tree; otherwise says why, as WHO, and is false.
stratum_src_ok() {   # SOURCE_DIR WHO
    local src="$1" who="$2"
    if [[ -f "$src/src/btree_engine/engine.c" ]]; then
        stratum_src_starts "$src" "$who"
        return
    fi
    if [[ -f "$src/v2/src/btree_engine/engine.c" ]]; then
        echo "==> $who: $src is a Stratum checkout from before its tree moved to the repository root (the tree is under v2/ there)" >&2
        printf '    bring it up to date: git -C %q pull --ff-only (with its local changes committed or stashed first),\n' "$src" >&2
        echo "    or set STRATUM_SRC to a checkout that is up to date" >&2
    elif [[ -d "$src" && ( ! -r "$src" || ! -x "$src" ) ]]; then
        echo "==> $who: $src cannot be read" >&2
    elif [[ -d "$src" ]]; then
        echo "==> $who: $src is not a Stratum source tree (no src/btree_engine/engine.c)" >&2
        echo "    override with STRATUM_SRC=/path/to/stratum" >&2
    elif [[ -e "$src" ]]; then
        echo "==> $who: $src is not a directory" >&2
        echo "    override with STRATUM_SRC=/path/to/stratum" >&2
    else
        echo "==> $who: source tree not found at $src" >&2
        echo "    override with STRATUM_SRC=/path/to/stratum" >&2
    fi
    return 1
}

# A CMake build dir remembers the source tree it was configured from and its own place,
# and refuses any other, so one left from a tree that has moved, or copied with the
# build/ of another worktree, is dropped here: it is a cache, and the next configure
# makes it again. Said aloud, because that build is a cold one.
stratum_build_dir_fits() {   # BUILD_DIR SOURCE_DIR
    local dir="$1" src="$2" cached was now made here
    [[ -f "$dir/CMakeCache.txt" ]] || return 0
    # A source that is not Stratum's tree, or not there, is the caller's to report;
    # nothing is dropped for it.
    stratum_src_ok "$src" stratum 2>/dev/null || return 0
    # No command here may fail its assignment: build.sh runs under set -e, and a tree
    # that is gone is the case this exists for. A cache that cannot be read is kept,
    # for CMake to report.
    cached="$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$dir/CMakeCache.txt" 2>/dev/null)" || cached=""
    [[ -n "$cached" ]] || return 0
    # CDPATH would send a bare relative name elsewhere and print where; -- keeps a
    # name that starts with a dash a name.
    was="$(CDPATH='' cd -- "$cached" 2>/dev/null && pwd -P)" || was=""
    now="$(CDPATH='' cd -- "$src" 2>/dev/null && pwd -P)" || now=""
    if [[ -n "$now" && "$was" != "$now" ]]; then
        echo "==> stratum: $dir was configured from $cached, not $src -- dropping it for a fresh configure" >&2
        rm -rf "${dir:?}"
        return 0
    fi
    made="$(sed -n 's/^CMAKE_CACHEFILE_DIR:INTERNAL=//p' "$dir/CMakeCache.txt" 2>/dev/null)" || made=""
    [[ -n "$made" ]] || return 0
    was="$(CDPATH='' cd -- "$made" 2>/dev/null && pwd -P)" || was=""
    here="$(CDPATH='' cd -- "$dir" 2>/dev/null && pwd -P)" || here=""
    [[ -n "$here" && "$was" != "$here" ]] || return 0
    echo "==> stratum: $dir is a copy of $made -- dropping it for a fresh configure" >&2
    rm -rf "${dir:?}"
}
