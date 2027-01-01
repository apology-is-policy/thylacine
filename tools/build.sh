#!/usr/bin/env bash
# tools/build.sh — Thylacine top-level build wrapper (CMake kernel + Cargo/clang
# userspace + pouch POSIX sysroot). Per CLAUDE.md "Build + test commands" +
# TOOLING.md §9.
#
# ============================================================================
# WHAT EACH TARGET (RE)BUILDS — READ THIS BEFORE BLAMING A "STALE" ARTIFACT.
# ============================================================================
# The bootable image (build/disk.img + build/ramfs.cpio) is what tools/test.sh
# boots. `kernel` and `all` both produce it; they are effectively the SAME
# command because `kernel` pulls the whole chain in this order:
#
#   all -> kernel -> { userspace, pouch-progs, stratumd, pool-fixture,
#                      ramfs, disk }
#
# Per-target (run `tools/build.sh <target>`):
#   all          full bootable image. ALIAS for `kernel` (same chain). USE THIS.
#   kernel       kernel ELF (CMake) + the entire userspace/ramfs/disk chain.
#   kernel-image the kernel ELF alone, with all of its checks, in the folder that
#                --build-dir names and that is not there yet. build/ keeps its
#                image and its record.
#   userspace    native libt C binaries (usr/*, incl. joey) + the Rust workspace
#                (usr/Cargo.toml: corvus, libthyla-rs, ut, ...). NOT the kernel.
#   sysroot      the pouch POSIX libc: copies pristine third_party/musl, applies
#                the usr/lib/pouch/patches/ series, cross-builds libc.a +
#                compiler-rt + libsodium into build/sysroot/. SLOW (~1-2 min).
#   pouch-progs  the pouch-hello-* test binaries (need the sysroot).
#   stratumd     the Stratum FS daemon (pouch binary; links the sysroot libc).
#   pool         regenerate build/fixtures/pool.img + system.key, THEN re-bake
#                the ramfs (so /bin/system.key matches the fresh pool key).
#   ramfs        assemble build/ramfs.cpio (bakes the userspace bins + key).
#   disk         assemble build/disk.img.
#   clean        rm -rf build/  (the ONLY true from-scratch reset).
#
# ----------------------------------------------------------------------------
# CACHING / STALENESS — the two footguns that bite sessions:
# ----------------------------------------------------------------------------
# 1. The pouch SYSROOT (musl libc) is CACHED. `kernel`/`all` REUSE build/sysroot
#    if present -- EXCEPT this script AUTO-REBUILDS it when it was built from
#    something else than this tree's sources, series and recipes (see
#    sysroot_is_stale). So editing a usr/lib/pouch/patches/*.patch and running `all` rebuilds the libc + every
#    pouch consumer (stratumd) in lockstep. (Before this check, a patched ABI
#    silently linked against a STALE libc -- e.g. the A-2a t_stat 72->80 growth
#    overflowing stratumd's stale 72-byte buffer.) To FORCE it: `clean` then
#    `all`, or run `sysroot` directly.
# 2. The pool fixture's system.key is RANDOM per regeneration. The `pool` target
#    couples the ramfs re-bake to the pool re-bake so /bin/system.key always matches
#    (a mismatch = STM_EBADTAG at mount; the year-long "AEGIS corruption" ghost).
#    A bare `kernel`/`all` regenerates BOTH together, so they always agree.
# 3. `ramfs.cpio` is NOT re-baked by `disk` (nor by `userspace`) alone -- only by
#    `ramfs`, `pool`, and the `kernel`/`all` chain. The devramfs (QEMU -initrd)
#    holds the PRE-PIVOT binaries: joey's boot chain + every boot-test probe that
#    runs BEFORE the pivot to the disk-backed FS (coreutil-smoke, the u-* tests,
#    the login E2E). So after editing a userspace binary, `userspace` + `disk`
#    boots the STALE pre-pivot binary from the old ramfs -- the change reaches
#    only the POST-pivot disk image. Re-bake with `ramfs` (or just use
#    `kernel`/`all`, which chains build_ramfs). TELL: a probe's self-reported
#    count/output does not move though you "rebuilt" (e.g. a newly-added
#    coreutil-smoke check still reports the old total).
#
# Every run prints a "SUMMARY for target ..." block at the END listing exactly
# what was BUILT / REUSED / PRESERVED -- read that to know the resulting state.
#
# Options:
#   --release        Release build (-O2, no debug). Default Debug (assertions on).
#   --sanitize=ubsan UBSan kernel build (separate build dir).
#   --production     V1.0 lean boot shape: drop the in-kernel test suite
#                    (KERNEL_TESTS=OFF) + joey's boot-test probe ladder (#61).
#   --verbose        Verbose CMake/Cargo output.

set -euo pipefail

# What the caller's shell keeps for other builds would be in this one and in no record of it: configure, cmake, make,
# cargo, go and clang each read some of these by themselves, and RUSTFLAGS takes the place of usr/.cargo/config.toml,
# linker script and hardening included. What this script is to be told has a name of its own (LLVM_PREFIX, POUCH_CC,
# WEBKIT_CMAKE_ARGS and the rest). A compiler launcher and a number of jobs change no program and stay.
shed_environment() {
    local v gone=""
    for v in $(compgen -e); do
        case "$v" in
            TQ_EXTRA_CFLAGS|CMAKE_BUILD_PARALLEL_LEVEL|CMAKE_*_COMPILER_LAUNCHER|CARGO_BUILD_JOBS|CARGO_BUILD_RUSTC_WRAPPER) continue ;;
            CC|CXX|CPP|LD|AR|AS|NM|RANLIB|STRIP|OBJCOPY|OBJDUMP|READELF|OBJC|OBJCXX|CROSS_COMPILE) ;;
            CC_*|CXX_*|AR_*|*_FOR_BUILD|HOST_CC|HOST_CXX|TARGET_CC|TARGET_CXX) ;;
            *FLAGS|CFLAGS_*|CXXFLAGS_*|LIBS|LDLIBS|LIBCC|MAKEOVERRIDES|DESTDIR|CONFIG_SITE) ;;
            CPATH|*_INCLUDE_PATH|LIBRARY_PATH|COMPILER_PATH|GCC_EXEC_PREFIX|CCC_*|POUCH_SYSROOT) ;;
            CMAKE_*|PKG_CONFIG|PKG_CONFIG_*) ;;
            RUSTC|CARGO_BUILD_*|CARGO_TARGET_*|CARGO_PROFILE_*) ;;
            GOROOT|GOOS|GOARCH|GOARM64|GOEXPERIMENT|GOWORK|GO111MODULE|CGO_*) ;;
            *) continue ;;
        esac
        [[ -z "${!v}" ]] || gone+=" $v"
        unset "$v"
    done
    [[ -z "$gone" ]] || echo "==> set in the environment and not used, this build takes no tools, flags or search paths from there:$gone" >&2
}
shed_environment

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$REPO_ROOT/build"
KERNEL_BUILD="$BUILD_DIR/kernel"

# Detect-and-instruct (docs/BUILD-CONFIG-DESIGN.md 5.3): when a bake chunk's
# input is absent, NAME the remedy rather than leaving the user to guess why a
# chunk silently did not land. The pinned details live in tools/build-manifest.toml;
# tools/forage.sh reads it and gathers what it can. The <target> passed here must
# be a real forage target -- tools/test-detect-instruct.sh enforces that contract.
forage_hint() {   # <forage-target> <human-name> <absent-path>
    echo "    -> $2 absent ($3);  fetch it:  tools/forage.sh $1   ('tools/forage.sh status' = all inputs)"
}
USR_BUILD="$BUILD_DIR/usr"
USR_RS_BUILD="$BUILD_DIR/usr-rs"
# Generated build artifacts (e.g. the A-5c-c system-recovery-phrase header that
# joey #includes for the live RECOVER(system) boot E2E). Not in git.
GEN_DIR="$BUILD_DIR/generated"
CORVUS_RECOVERY_HEADER="$GEN_DIR/corvus_system_recovery_phrase.h"
TOOLCHAIN_FILE="$REPO_ROOT/cmake/Toolchain-aarch64-thylacine.cmake"
USR_TOOLCHAIN_FILE="$REPO_ROOT/cmake/Toolchain-aarch64-userspace.cmake"
USR_RS_TARGET="aarch64-unknown-none"
# GOOS=thylacine Go-port fork (the Thylacine Go toolchain). Lives OUTSIDE this
# repo -- a sibling tree, like ~/projects/stratum. Absent on a fresh checkout,
# so build_go_probes skips cleanly when it is missing (the Go boot probe just
# does not get baked). Override with GOFORK=/path/to/go-thylacine.
GOFORK="${GOFORK:-$HOME/projects/go-thylacine}"

# No program of the image says on whose machine it was built, or where: this tree reads as
# /thylacine in it, and whatever else was the builder's as /build. The last map that fits is
# taken. Both directories are named as they were given and as they are without links, since cargo
# asks the system where it is and a shell remembers how it got there. tools/pouch-clang and the
# guest's three cmake toolchains have the same four, Go has -trimpath, and no_builder_paths looks
# at what is staged.
HOME_REAL="$(cd "$HOME" 2>/dev/null && pwd -P || printf '%s' "$HOME")"
REPO_REAL="$(cd "$REPO_ROOT" && pwd -P)"
SOURCE_NAMES=( "-ffile-prefix-map=$HOME=/build" "-ffile-prefix-map=$HOME_REAL=/build"
               "-ffile-prefix-map=$REPO_ROOT=/thylacine" "-ffile-prefix-map=$REPO_REAL=/thylacine" )
# For cargo's --config: an array given there is joined to the one in usr/.cargo/config.toml, where
# RUSTFLAGS would take its place, and with it the linker script and the hardening.
rust_source_names() {
    printf "target.%s.rustflags=['--remap-path-prefix=%s=/build','--remap-path-prefix=%s=/build','--remap-path-prefix=%s=/thylacine','--remap-path-prefix=%s=/thylacine']" \
        "$1" "$HOME" "$HOME_REAL" "$REPO_ROOT" "$REPO_REAL"
}
# no_builder_paths <what> <path>...: what is staged for the image, looked through for both. An image for
# people is refused with one of them in it, and with the password or the imperium key of the test account michael,
# which stand in this repository: what has them would log in as that user. The other test secrets are words that stand
# in other texts too; joey alone has them, together with these. The pool is encrypted, so afterwards nobody can look.
# A developer's is not refused, and says so: the clade has the paths, which takes hours to build and is mostly
# fetched, and so has a library's test that is told where its sources lie. What could not be looked at goes into
# no image. tools/test-builder-paths.py runs this and the pool's two ways in before each build.
no_builder_paths() {
    local what="$1" rc=0 text=(); shift
    [[ "$first_start" != ON ]] || text=(--text correct-horse-battery-staple-v1 --text imperium-key-michael-v1)
    echo "==> builder's paths in $what?"
    python3 "$REPO_ROOT/tools/check-builder-paths.py" --forbid "$HOME" --forbid "$HOME_REAL" \
        --forbid "$REPO_ROOT" --forbid "$REPO_REAL" ${text[@]+"${text[@]}"} "$@" || rc=$?
    case "$rc:$first_start" in
        0:*)  return 0 ;;
        3:ON) echo "==> $what: REFUSED, an image for people names neither its builder's directories nor a secret of the test account (above)" >&2
              return 1 ;;
        3:*)  ledger "$what: NAMES THE BUILDER'S DIRECTORIES (above); an image for people is refused with that"
              return 0 ;;
    esac
    echo "==> $what: NOT LOOKED AT for the builder's paths (above, exit $rc), so it goes into no image" >&2
    return 1
}
# people_image <what> <args>...: tools/people-image.list on what is staged (vote M139). An image for people takes
# what the list lets in and nothing else, and all of it; a developer's takes everything that has a line there.
people_image() {
    local what="$1" people=(); shift
    [[ "$first_start" != ON ]] || people=(--for-people)
    [[ "$what" == ramfs ]] || people+=(--met "$BUILD_DIR/people-met")
    python3 "$REPO_ROOT/tools/people-image.py" "$what" ${people[@]+"${people[@]}"} "$@"
}
# Both ambush builds spawn the launch target held: this tree's kernel carries
# the birth hold (SPAWN_DEBUG_HELD), so ambush's Launch parks its target in front
# of the first instruction and no quick program can outrun the attach
# (DELVE-PORT-DESIGN 8c-4 (b)). The fork made that a build tag while some trees
# had no hold; since ambush 073faaa an untagged build compiles the held launch,
# and an older fork built untagged compiles held_off_thylacine.go, the running
# spawn -- under a log line that says nothing. ambush_fork_check asks the
# toolchain which files the build compiles (go list: the build's own file
# selection). It refuses held_off_thylacine.go; held_on_thylacine.go must declare
# launchHeld = true (073faaa); with neither, as once the constant is deleted, no
# compiled file may name launchHeld and Launch must set DebugHeld, which a fork
# from before the held launch does not. Whether Launch spawns held is
# behaviour, which /ambush-probe stage C checks at the entry. It captures before
# it matches: under pipefail a `| grep -q` can SIGPIPE the producer and fail a
# good build.
ambush_fork_check() {
    local files
    files=$(cd "$1" && GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 "$GOFORK/bin/go" list -mod=vendor \
        -f '{{join .GoFiles " "}}' ./pkg/proc/native) \
        || { echo "==> Ambush: go list of $1/pkg/proc/native FAILED" >&2; return 1; }
    local dir="$1/pkg/proc/native" f named=""
    [[ " $files " != *" held_off_thylacine.go "* ]] \
        || { echo "==> Ambush: $1 compiles held_off_thylacine.go untagged (a fork from before ambush 073faaa launches running) -- update the fork" >&2; return 1; }
    if [[ " $files " == *" held_on_thylacine.go "* ]]; then
        grep -q '^const launchHeld = true$' "$dir/held_on_thylacine.go" \
            || { echo "==> Ambush: $1's held_on_thylacine.go does not declare launchHeld = true -- update the fork" >&2; return 1; }
        return 0
    fi
    for f in $files; do
        if grep -q 'launchHeld' "$dir/$f"; then named="$named $f"; fi
    done
    [[ -z $named ]] \
        || { echo "==> Ambush: $1 names launchHeld in$named without held_on_thylacine.go -- update the fork" >&2; return 1; }
    [[ " $files " == *" proc_thylacine.go "* ]] && grep -q 'SysProcAttr{DebugHeld: true}' "$dir/proc_thylacine.go" \
        || { echo "==> Ambush: $1's Launch does not spawn held (a fork from before ambush 69e94cd launches running) -- update the fork" >&2; return 1; }
}
# LLVM install prefix for the pouch sysroot build (clang/llvm-ar/llvm-ranlib).
# Mirrors cmake/Toolchain-aarch64-pouch.cmake + tools/pouch-clang.
LLVM_PREFIX="${LLVM_PREFIX:-/opt/homebrew/opt/llvm}"
# lld install prefix — ld.lld links the pouch test programs (Homebrew ships
# lld as a package separate from llvm). Mirrors the cmake toolchains.
LLD_PREFIX="${LLD_PREFIX:-/opt/homebrew/opt/lld}"

# The first positional is the build target; a LEADING option (e.g.
# `build.sh --config <name>`, which the configurator prints) means "no explicit
# target" -> default to `all` and leave the option for the loop below. Without
# this, `--config` was consumed AS the target and its argument fell through to
# "Unknown option: <name>".
if [[ "${1:-}" == -* ]]; then
    target="all"
else
    target="${1:-all}"
    shift || true
fi

# --- build configuration (tools/build-config.sh: the typed config artifact) ----
# docs/BUILD-CONFIG-DESIGN.md. The old flag-bundles + scattered THYLACINE_* env
# vars are now orthogonal axes resolved here; bc_export threads them onto the knobs
# this script reads (build_type/kernel_tests/boot_probes/dev_accounts/sanitize/
# no_tickless + the bake env vars). Legacy flags stay as sugar; a bare
# invocation applies the `default` preset -- the historical dev/CI shape (in-kernel
# tests + boot-probe ladder ON) that make/tools/test.sh/the SMP gate rely on.
BC_DIR_CONFIGS="$REPO_ROOT/configs"
# shellcheck disable=SC1090
. "$REPO_ROOT/tools/build-config.sh"
# shellcheck disable=SC1090
. "$REPO_ROOT/tools/stratum-src.sh"
bc_reset
build_dir_override=""
verbose=""
extra_cmake_args=()
config_selected=0      # did a --config/--production/--dev/--set flag run?
show_config=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        # -- the configurator interface (docs/BUILD-CONFIG-DESIGN.md) --
        --config=*)    bc_apply_preset "${1#--config=}"; config_selected=1; shift ;;
        --config)      bc_apply_preset "$2"; config_selected=1; shift 2 ;;
        --with=*)      bc_apply_fragment "${1#--with=}"; shift ;;
        --with)        bc_apply_fragment "$2"; shift 2 ;;
        --set=*)       bc_set "${1#--set=}"; config_selected=1; shift ;;
        --set)         bc_set "$2"; config_selected=1; shift 2 ;;
        --show-config) show_config=1; shift ;;
        # -- legacy sugar; preserved behavior (BUILD-CONFIG-DESIGN.md 4.3) --
        --release)         bc_set BUILD_TYPE=release; shift ;;
        --no-tickless)     bc_set TICKLESS=n;         shift ;;
        --sanitize=*)      bc_set "SANITIZE=$(bc__san_alias "${1#--sanitize=}")"; shift ;;
        --production)      # exact old lean shape: tests + probes OFF. Accounts now
                           # stay on (DEV_ACCOUNTS default y) -- the finding-#1 fix.
                           # `--config production` is the separate release preset.
                           bc_set TESTS=n; bc_set BOOT_PROBES=n; config_selected=1; shift ;;
        --dev)             bc_apply_preset dev; config_selected=1; shift ;;
        # -- non-config passthroughs (unchanged) --
        --build-dir=*)     build_dir_override="${1#--build-dir=}"; shift ;;
        --verbose)         verbose="--verbose"; shift ;;
        --)                shift; extra_cmake_args+=("$@"); break ;;
        *)                 echo "Unknown option: $1" >&2; exit 1 ;;
    esac
done

# A bare invocation (no config-selecting flag) keeps the historical dev/CI shape.
if [[ "$config_selected" == 0 ]]; then bc_apply_preset default; fi
bc_resolve || exit 1
BC_SOURCES="$(bc_sources)"
bc_export || exit 1       # -> build_type/kernel_tests/boot_probes/dev_accounts/
                          #    sanitize/no_tickless + bake env vars
# build/.config is the record of the image in build/: a build writes it aside and
# moves it into place only once its target succeeds (after the dispatch below),
# so --show-config and a failed build leave the last good build's record.
if [[ "$show_config" == 1 ]]; then
    echo "== resolved build config (not written: $BUILD_DIR/.config records the last build) =="
    bc_show
    echo "== -> build.sh knobs =="
    echo "build_type=$build_type kernel_tests=$kernel_tests boot_probes=$boot_probes dev_accounts=$dev_accounts sanitize='$sanitize' no_tickless=$no_tickless"
    if [[ ${#extra_cmake_args[@]} -gt 0 ]]; then printf 'cmake extra:'; printf ' %s' "${extra_cmake_args[@]}"; echo; fi
    exit 0
fi
record="$BUILD_DIR/.config"
if [[ "$target" == kernel-image ]]; then
    # In build/kernel it would be a kernel that the image and the record beside it do not have.
    [[ -n "$build_dir_override" ]] || { echo "kernel-image wants a folder of its own: --build-dir=DIR" >&2; exit 1; }
    # A new one: what another build left there, its settings above all, would be in this kernel.
    [[ ! -e "$build_dir_override" && ! -L "$build_dir_override" ]] || { echo "kernel-image wants a new folder, and $build_dir_override is there" >&2; exit 1; }
    mkdir -p "$(dirname "$build_dir_override")"
    mkdir "$build_dir_override"         # and of two that ask for it, one
    build_dir_override="$(cd "$build_dir_override" && pwd -P)"
    # And neither build/ nor what the other targets keep a kernel in.
    if [[ "$build_dir_override" == "$(cd "$REPO_ROOT" && pwd -P)"/build || "$build_dir_override" == "$(cd "$REPO_ROOT" && pwd -P)"/build/kernel* ]]; then
        rmdir "$build_dir_override"; echo "kernel-image: $build_dir_override is another target's" >&2; exit 1
    fi
    record="$build_dir_override/.config"
fi
mkdir -p "$BUILD_DIR" "$(dirname "$record")"
bc_emit_config "$record.part"

# Translate user-friendly --sanitize values to the CMake variable.
sanitize_cmake=""
case "$sanitize" in
    "")              sanitize_cmake="" ;;
    ubsan|undefined) sanitize_cmake="undefined" ;;
    *)
        echo "Unknown --sanitize value: $sanitize (valid: ubsan/undefined)" >&2
        exit 1
        ;;
esac

# Allow overriding the kernel build directory so a sanitizer build doesn't
# clobber the production build's CMake cache.
if [[ -n "$build_dir_override" ]]; then
    KERNEL_BUILD="$build_dir_override"
elif [[ -n "$sanitize_cmake" ]]; then
    KERNEL_BUILD="$BUILD_DIR/kernel-${sanitize_cmake}"
elif [[ "$no_tickless" == "ON" ]]; then
    KERNEL_BUILD="$BUILD_DIR/kernel-no-tickless"
fi
# The private-async qualification kernel composes with the dirs above, and never
# shares a CMake cache or an ELF with the image it is not (ASYNC-SERVICE-ABI.md).
if [[ -z "$build_dir_override" && "${private_async_qual:-OFF}" == "ON" ]]; then
    KERNEL_BUILD="${KERNEL_BUILD}-private-async-qual"
fi

# --- build ledger -------------------------------------------------------------
# So a session reading the build output afterwards can see EXACTLY what was
# (re)built vs reused vs skipped -- without having to know each target's
# internal chain. Every top-level step records one line; the dispatch prints
# the SUMMARY at the very end. `ledger` both echoes live and accumulates.
BUILD_LEDGER=""
ledger() {
    BUILD_LEDGER="${BUILD_LEDGER}    - $*"$'\n'
    echo "==> [build.sh] $*"
}

# disk_floor_check <stage> -- refuse to start <stage> on a nearly full volume.
# A stage that writes GBs (the usr/Rust builds, a pool generate + populate) does
# not fail alone when the disk fills: on 2026-10-05 a bake took the shared Mac's
# volume to 121 MB free mid-populate, and every agent's shell then failed before
# it ran, because the harness could not create its output file. Refusing while
# there is room keeps the failure inside this build.
disk_floor_check() {
    local stage="$1" floor="${THYLACINE_MIN_FREE_GB:-6}" dir="$BUILD_DIR" free_kb
    if ! [[ "$floor" =~ ^[0-9]+$ ]]; then
        echo "==> THYLACINE_MIN_FREE_GB must be a whole number of GB (got '$floor')" >&2
        exit 1
    fi
    (( floor == 0 )) && return 0
    [[ -d "$dir" ]] || dir="$REPO_ROOT"
    free_kb="$(df -Pk "$dir" | awk 'NR == 2 { print $4 }')"
    if ! [[ "$free_kb" =~ ^[0-9]+$ ]]; then
        echo "==> disk floor check: cannot read the free space of $dir's volume" >&2
        exit 1
    fi
    (( free_kb >= floor * 1024 * 1024 )) && return 0
    echo "==> REFUSING $stage: $(( free_kb / 1024 )) MB free on $dir's volume, below the" \
         "${floor} GB floor -- free space, or set THYLACINE_MIN_FREE_GB=<GB> (0 disables)" >&2
    echo "    largest entries under $BUILD_DIR (du counts APFS-cloned blocks in full):" >&2
    { du -sh "$BUILD_DIR"/* 2>/dev/null | sort -h | tail -6 | sed 's/^/      /' >&2; } || true
    exit 1
}

# One sum over the files under PATHS (named from the tree's root): their names and their
# bytes, in the same order on every machine. A document is no input.
files_sum() {
    ( cd "$REPO_ROOT" && find "$@" -type f ! -name '*.md' ! -name '*.pyc' ! -name .DS_Store | LC_ALL=C sort | tr '\n' '\0' | xargs -0 shasum -a 256 ) \
        | shasum -a 256 | cut -c1-64
}

# The recipes NAMED, as this file has them, without their comments, and every setting at the
# top of this file that they name: what a thing was made by, for a comparison. Read as text,
# never by `declare -f`, which every bash prints in its own way.
recipe_text() {
    local script="$REPO_ROOT/tools/build.sh"
    awk -v want="$*" '
        FNR == 1 { pass++ }
        /^[[:space:]]*#/ { next }
        pass == 1 && /^[a-z_0-9]+\(\) \{$/ { name = $1; sub(/\(\)$/, "", name); on = index(" " want " ", " " name " ") > 0; n += on }
        pass == 1 && on { print; line = $0; gsub(/[^A-Za-z0-9_]+/, " ", line); m = split(line, word, " "); for (i = 1; i <= m; i++) named[word[i]] = 1 }
        pass == 1 && /^\}/ { on = 0 }
        pass == 2 && /^[A-Z][A-Z0-9_]*=/ { name = $0; sub(/=.*/, "", name); on = (name in named); list = ($0 ~ /^[A-Z0-9_]*=\(/) }
        pass == 2 && on { print }
        pass == 2 && (!list || /\)[[:space:]]*$/) { on = 0 }
        END { exit (n != split(want, all, " ")) }' "$script" "$script" \
        || { echo "==> a recipe of these is not in $script: $*" >&2; return 1; }
}

# The compiler of the C library, the build host's own: what it says of itself, its directory
# included, and its file. The file alone tells nothing where it is a small front of a shared library.
host_compiler_sum() {
    local clang="$LLVM_PREFIX/bin/clang" said
    said="$("$clang" --version)" || return 1
    { echo "$said"; shasum -a 256 < "$clang"; } | shasum -a 256 | cut -c1-64
}

# What the environment changes in the C library, and what it is set to now.
sysroot_switches() {
    if [[ "${POUCH_MALLOCNG_DIAG:-0}" == "1" ]]; then echo "POUCH_MALLOCNG_DIAG"; else echo none; fi
}

# What the sysroot is built from, and by what: libc.a by the host's compiler, libc.so by the fork's.
sysroot_made_of() {
    local source recipes host fork
    source="$(files_sum third_party/musl third_party/compiler-rt third_party/libsodium third_party/mesa-gl-headers usr/lib/pouch)" \
        && recipes="$(recipe_text apply_patch_exact build_sysroot build_compiler_rt build_libc_shared build_libsodium | shasum -a 256 | cut -c1-64)" \
        && host="$(host_compiler_sum)" \
        || { echo "==> pouch sysroot: what it is built from could not be read" >&2; return 1; }
    fork="$(fork_compiler_sum)" || fork=none
    echo "source $source"
    echo "recipes $recipes"
    echo "compilers $host $fork"
    echo "switches $(sysroot_switches)"
}

# The C library's headers and those that lie beside them, summed when build_sysroot has put the
# last one there: ports install their own later (zlib's, SDL's), and those are no part of it. The
# system call headers are no library's: nothing that is installed in the sysroot includes one.
sysroot_headers_sum() {
    ( cd "$BUILD_DIR/sysroot/include" && find . -type f ! -path './thyla/*' ! -path './c++/*' | LC_ALL=C sort | tr '\n' '\0' | xargs -0 shasum -a 256 ) \
        | shasum -a 256 | cut -c1-64
}

# sysroot_is_stale — true (0) iff the pouch POSIX sysroot must be rebuilt: it
# is MISSING, or was built from something else than what this tree holds now
# (sysroot_made_of: the sources, the boundary-line series and the recipes).
#
# This is the cache-invalidation that makes `all` (and any target that links
# pouch code) TRUSTWORTHY. Without it, editing a pouch patch left `all` silently
# reusing a STALE libc -- the exact footgun that masked the A-2a t_stat 72->80
# ABI growth (the kernel wrote 80 bytes into stratumd's stale 72-byte buffer, a
# silent stack overflow a "passing" boot hid). Same class as the pool/key
# coupling on the `pool` target. A genuine full nuke is `build.sh clean`.
sysroot_is_stale() {
    local libc="$BUILD_DIR/sysroot/lib/libc.a"
    [[ -f "$libc" ]] || return 0
    [[ -f "$BUILD_DIR/sysroot/lib/libclang_rt.builtins.a" ]] || return 0
    [[ -f "$BUILD_DIR/sysroot/lib/libclang_rt.builtins_pic.a" ]] || return 0
    # B-1d: a sysroot built while the LLVM fork's clang was absent has no
    # libc.so, and no dynamic program links against it. Once the fork exists,
    # that sysroot is stale.
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    if [[ -x "${POUCH_CC:-$fork/build/bin/clang}" && \
          ! -f "$BUILD_DIR/sysroot/lib/libc.so" ]]; then
        return 0
    fi
    # The completion sentinel: build_sysroot rm -rf's the tree first and
    # touches this LAST, so a build that died mid-way (after libc.a +
    # builtins landed, before libsodium/GL/thyla headers) cannot read as
    # fresh. libc.a + builtins alone under-cover the artifact set.
    [[ -f "$BUILD_DIR/sysroot/.complete" ]] || return 0
    # The names its sources have in the image are an input too, and no file's date tells of them. The
    # directories they stand for are none: a clone of build/ in another tree has the same bytes.
    [[ "$(cat "$BUILD_DIR/sysroot/.source-names" 2>/dev/null)" == "${SOURCE_NAMES[*]##*=}" ]] || return 0
    # Everything in the tree that it is built from, by content. A file's date says nothing when the
    # file came from another machine or an older commit, and nothing at all about a recipe.
    # What cannot be read is no input that has stayed the same, though a missing record is empty too.
    local made; made="$(sysroot_made_of)" || return 0
    [[ -n "$made" && "$(cat "$BUILD_DIR/sysroot/.made-of" 2>/dev/null)" == "$made" ]] || return 0
    [[ -s "$BUILD_DIR/sysroot/.headers" ]] || return 0
    # The system call headers are copied, and nothing in the sysroot is built from them: a change
    # in them is a copy, not a new C library with everything that is linked with it.
    if ! diff -r "$REPO_ROOT/usr/lib/libt/include/thyla" "$BUILD_DIR/sysroot/include/thyla" > /dev/null 2>&1; then
        rm -rf "$BUILD_DIR/sysroot/include/thyla"
        cp -R "$REPO_ROOT/usr/lib/libt/include/thyla" "$BUILD_DIR/sysroot/include/" || return 0
    fi
    return 1
}

# stratum_host_tools_stale -- true (0) iff the host-native stratum tools
# (stratum-mkfs / stratumd / stratum-fs) must be rebuilt: a binary is missing,
# OR a Stratum C source / header is newer than the built stratumd. Mirrors
# sysroot_is_stale (the A-2a stale-consumer footgun fix). The prior guard in
# build_stratum_pool_fixture rebuilt ONLY when a binary was missing, so a
# Stratum source edit (e.g. A-3's --bake-owner-uid flag) silently shipped a
# stale host stratumd and the pool bake failed with "unknown option".
stratum_host_tools_stale() {
    local stratum_src; stratum_src="$(stratum_src_dir)"
    local hb="$BUILD_DIR/host-stratum"
    # A source that is not Stratum's tree is refused by build_stratum_host_tools, before
    # anything is dropped for it.
    stratum_src_ok "$stratum_src" "stratum host tools" 2>/dev/null || return 0
    # Tools configured from a tree that has since moved are not this tree's: with the
    # build dir dropped, the checks below report them missing.
    stratum_build_dir_fits "$hb" "$stratum_src"
    local sd="$hb/src/cmd/stratumd/stratumd"
    [[ -x "$hb/src/cmd/stratum-mkfs/stratum-mkfs" ]] || return 0
    [[ -x "$sd" ]]                                   || return 0
    [[ -x "$hb/src/cmd/stratum-fs/stratum-fs" ]]     || return 0
    # Completion sentinel: cmake --build writes binaries in place, so a
    # killed link leaves a fresh-mtime truncated binary all three -x
    # checks accept -- and with nothing newer in the source tree that
    # state is otherwise STUCK as "fresh" until someone hand-deletes it.
    [[ -f "$hb/.complete" ]] || return 0
    # third_party/ is compiled into the tools too (BLAKE3, xxHash, its CMakeLists).
    if [[ -n "$(find "$stratum_src/src" "$stratum_src/include" "$stratum_src/third_party" \
                     "$stratum_src/CMakeLists.txt" -newer "$sd" 2>/dev/null)" ]]; then
        return 0
    fi
    return 1
}

# How far the image may still grow before kernel.ld refuses it.
kernel_room() {
    local syms name; local -a at=()
    syms="$("$LLVM_PREFIX/bin/llvm-nm" --defined-only "$1")" || return 1
    for name in _kernel_start _kernel_end KERNEL_LOAD_PA KERNEL_WINDOW KERNEL_WINDOW_FLOOR; do
        at+=("$(awk -v n="$name" '$3 == n { print $1 }' <<< "$syms")")
        [[ ${at[${#at[@]}-1]} =~ ^[0-9a-f]+$ ]] || { echo "==> $1 has no $name" >&2; return 1; }
    done
    local end=$(( 16#${at[1]} - 16#${at[0]} + (16#${at[2]} & (16#${at[3]} - 1)) ))
    printf '==> the kernel ends at 0x%x of its window of 0x%x: %d KiB more, and the linker refuses it\n' \
        "$end" "$(( 16#${at[3]} ))" "$(( (16#${at[3]} - 16#${at[4]} - end) / 1024 ))"
}

build_kernel_image() {
    echo "==> Building kernel (build_type=$build_type, sanitize='${sanitize_cmake}', tests=$kernel_tests, dir=$KERNEL_BUILD)"
    cmake -S "$REPO_ROOT" -B "$KERNEL_BUILD" \
        -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN_FILE" \
        -DCMAKE_BUILD_TYPE="$build_type" \
        -DTHYLACINE_SANITIZE="$sanitize_cmake" \
        -DKERNEL_TESTS="$kernel_tests" \
        -DTHYLACINE_NO_TICKLESS="$no_tickless" \
        -DTHYLACINE_PRIVATE_ASYNC_QUALIFICATION="${private_async_qual:-OFF}" \
        ${extra_cmake_args[@]+"${extra_cmake_args[@]}"}
    cmake --build "$KERNEL_BUILD" $verbose
    # HX-2: bake the live symbol table from the linked ELF + re-link (two-pass;
    # shared with tools/test-fault.sh so every dump path is symbolized).
    "$REPO_ROOT/tools/regen-halls-symtab.sh" "$KERNEL_BUILD" "$verbose"
    kernel_room "$KERNEL_BUILD/thylacine.elf" || exit 1
    no_builder_paths "the kernel" "$KERNEL_BUILD/thylacine.bin" || exit 1
    bc_say_whom "$KERNEL_BUILD/thylacine.bin"

    # Cross-file declarations (.claude/rules/kernel-code.md; votes 19 + 20). C
    # compares a declaration with its definition only inside one TU, so a name
    # with two types across TUs, a .c declaring a name it does not define, or a
    # struct laid out in two files passes every compile -- a 17-parameter call to
    # a 16-parameter core did, for three months. This configuration's TUs, after
    # the symtab regen so the generated one is final. Fatal, no skip switch, and
    # the checker proves itself first (the floor check's argument in
    # build_ramfs). Measured 2026-10-27: ~7 s production, ~17 s with the tests.
    echo "==> cross-file declaration check"
    local decls_self
    decls_self="$(python3 "$REPO_ROOT/tools/check-decls.py" --self-test 2>&1)" \
        || { echo "$decls_self" >&2
             echo "==> check-decls cannot verify itself -- the build stops here" >&2
             exit 1; }
    python3 "$REPO_ROOT/tools/check-decls.py" --build-dir "$KERNEL_BUILD" \
        || { echo "==> cross-file declaration check FAILED -- see .claude/rules/kernel-code.md," >&2
             echo "    \"Cross-file declarations\"" >&2
             exit 1; }
    # A test g_tests does not name never runs, and no count notices
    # (devcap.clearance_audio_graph, 51 days; OPEN-BUGS 2026-10-27T07:48Z).
    # Textual, so it runs in every configuration. Fatal, self-testing.
    echo "==> kernel test registry check"
    python3 "$REPO_ROOT/tools/check-test-registry.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-test-registry.py" \
        || { echo "==> kernel test registry check FAILED -- register the test in" >&2
             echo "    kernel/test/test.c's g_tests and test_registry.h" >&2
             exit 1; }
    # A test_dying slot is on the runner's list for the boot and read after
    # every test, so it must have static storage; the harness cannot tell a
    # stack slot at run time (the boot thread's stack has no Thread bounds).
    # Textual, fatal, self-testing.
    echo "==> test_dying slot check"
    python3 "$REPO_ROOT/tools/check-test-dying-slots.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-test-dying-slots.py" \
        || { echo "==> test_dying slot check FAILED -- a slot is a file-scope static, and" >&2
             echo "    test_dying_start takes &<that slot> (kernel/test/test.h)" >&2
             exit 1; }
    # A raw acquire or release of a lock that defers hook walks compiles and
    # passes, and loses the walks it should have run (the corona join merged
    # eighteen such sites without a conflict). Textual, fatal, self-testing.
    echo "==> deferring-lock helper check"
    python3 "$REPO_ROOT/tools/check-lock-helpers.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-lock-helpers.py" \
        || { echo "==> deferring-lock helper check FAILED -- take the lock through its helper" >&2
             echo "    (client_lock, dpl_lock, proc_table_lock_acquire)" >&2
             exit 1; }
    # A kernel stack that overflows ends the machine, and no function shows which
    # call chain is the deepest: added up from the linked ELF, 3 KiB of the 16 have
    # to stay free. A sanitizer's frames are its own. Fatal, self-testing.
    echo "==> kernel stack check"
    if [[ -n "$sanitize_cmake" ]]; then
        python3 "$REPO_ROOT/tools/check-kernel-stack.py" --self-test || exit 1
        echo "    not measured: the frames of a sanitizer build are the sanitizer's"
    else
        python3 "$REPO_ROOT/tools/check-kernel-stack.py" --self-test \
            && python3 "$REPO_ROOT/tools/check-kernel-stack.py" --elf "$KERNEL_BUILD/thylacine.elf" \
            || { echo "==> kernel stack check FAILED -- what lies on the stack: a big local, a" >&2
                 echo "    deeper chain (--show prints it), or a call it cannot follow (ARCH 8.12)" >&2
                 exit 1; }
    fi
    # A plain volatile access to device memory leaves the instruction form to
    # the compiler, and a hypervisor cannot emulate a writeback form (QEMU's
    # HVF backend asserts, KVM refuses). Textual, fatal, self-testing.
    echo "==> device-access form check"
    python3 "$REPO_ROOT/tools/check-mmio-forms.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-mmio-forms.py" --root "$REPO_ROOT" \
        || { echo "==> device-access form check FAILED -- reach device memory through" >&2
             echo "    io_read*/io_write* (arch/arm64/mmio.h)" >&2
             exit 1; }
    # The fid table's cap is Stratum's STM_9P_MAX_FIDS (ARCH 21.12 part 3),
    # compared with Stratum's header rather than copied. Textual, fatal,
    # self-testing.
    echo "==> fid table cap check"
    python3 "$REPO_ROOT/tools/check-fid-cap.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-fid-cap.py" --stratum "$(stratum_src_dir)" \
        || { echo "==> fid table cap check FAILED -- P9_SESSION_FIDS_MAX must equal" >&2
             echo "    Stratum's STM_9P_MAX_FIDS (include/stratum/9p.h)" >&2
             exit 1; }
    echo "==> Kernel built: $KERNEL_BUILD/thylacine.elf"
    ledger "kernel ELF: BUILT ($build_type, sanitize='${sanitize_cmake:-none}', tests=$kernel_tests)"
    ls -la "$KERNEL_BUILD/thylacine.elf"
}

build_kernel() {
    build_kernel_image

    # P4-E: build the ramfs cpio alongside the kernel so QEMU's
    # -initrd has something to load. The cpio is independent of
    # the kernel ELF (loaded separately by the bootloader); rebuilding
    # it on every kernel build keeps the file table reproducible.
    #
    # P4-Ia1: build userspace first so build_ramfs picks up the latest
    # /hello (and future /<bin>) without an extra invocation.
    # P6-pouch-hello-smoke: build the pouch POSIX test programs too, so
    # build_ramfs ships /pouch-hello + /pouch-hello-stdio.
    build_userspace
    build_pouch_progs
    # G-7a: cross-build SDL2 + the /sdl-probe prover before the ramfs bake.
    build_sdl2
    # G-7b: cross-build TyrQuake + stage the shareware pak BEFORE the pool
    # fixture (populate_stratum_pool puts the stage at /quake).
    [[ "${THYLACINE_BAKE_QUAKE:-1}" == "1" ]] && build_tyrquake
    # DX-2 (Cryptid): cross-build DOSBox-X before the ramfs bake. DEFAULT-ON
    # (mirrors build_go_goroot's opt-out). THYLACINE_BAKE_DOSBOX=0 opts out for
    # a fast iteration loop; an absent LLVM C++ fork skips gracefully
    # (build_dosbox_x returns 0).
    [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" ]] && build_dosbox_x
    # DX-5/DX-8 (Cryptid): fetch + stage the game data BEFORE the pool fixture
    # (populate_stratum_pool puts the stages at /duke3d + /tombraider). Gated on
    # dosbox too: the game DATA is useless without the emulator that runs it, so
    # an emulator opt-out also skips the game data. THYLACINE_BAKE_DUKE3D=0 /
    # THYLACINE_BAKE_TOMBRAIDER=0 opt out of just one game (keep the emulator).
    [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" && "${THYLACINE_BAKE_DUKE3D:-1}" == "1" ]] && build_duke3d_fixture
    [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" && "${THYLACINE_BAKE_TOMBRAIDER:-1}" == "1" ]] && build_tombraider_fixture
    # DX-8: render the DOSBox-X system default config (-> /lib/dosbox-x) from the
    # build config's CPU preset (THYLACINE_DOSBOX_CPU_PRESET). Rides the
    # emulator's opt-in: no emulator, no config to default.
    [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" ]] && stage_dosbox_sysconf
    # Warp W-4: cross-build vkQuake over venus + the W-3e SDL Vulkan glue.
    # Self-skips (announced) without the fetched venus link set.
    build_vkquake
    # Clade CL-1c: cross-build GNU make (the first parallel-spawner port;
    # drives CL-1b's posix_spawn/wait4). Baked into the ramfs as /bin/make.
    build_gnumake
    # Clade CL-2: cross-build the C++ runtime (libunwind+libc++abi+libc++) into
    # the sysroot + the /pouch-hello-cxx prover. Skips if the LLVM fork is absent.
    build_libcxx
    # Track R (Rust std port), R-1: cross-build the cargo std hello (/r1hello).
    # Must FOLLOW build_libcxx: `panic = "unwind"` links -lunwind, and libunwind
    # is built by CL-2 above, not by build_sysroot. SKIPS cleanly off the track-R
    # box (no nightly / no libc fork / no patched rust-src / no libunwind), so
    # this is inert on a normal build and self-skips announced. Staged into
    # $progs_out for build_ramfs, like the pouch progs.
    build_rust_progs
    # Boosty B-0: ICU + JavaScriptCore (-> /webkit/jsc in the pool). DEFAULT-OFF:
    # ~40 min cold on this host, and the source is a sibling sparse clone. Must
    # follow build_libcxx (it links libc++) and precede the pool fixture.
    if [[ "${THYLACINE_BAKE_WEBKIT:-0}" == "1" ]]; then
        build_jsc
        webkit_stage_fits
        # An engine paints text, and the library tests that stage the fonts too may not be asked for.
        [[ ! -e "$BUILD_DIR/webkit/stage/boosty" ]] || build_font_runtime
    fi
    # Boosty B-3: the browser libraries' compiled upstream tests and their data
    # (-> /var/icu_tests in the pool; ls-libs runs them). DEFAULT-OFF: ~200 MiB
    # staged and ~10 min of ICU on a cold build.
    [[ "${THYLACINE_BAKE_LIBS:-0}" == "1" ]] && build_lib_tests
    # P6-pouch-stratumd-boot (sub-chunk 16a): cross-build stratumd so it
    # lands in the ramfs alongside the pouch hello binaries. Incremental
    # on no-source-change rebuilds (CMake/ninja dep tracking inside
    # $stratumd_build keep this <5s warm; cold rebuild is ~2-3 min).
    build_stratumd
    # GOOS=thylacine Stage 4b/6: stage a trimmed GOROOT BEFORE the pool fixture
    # so populate_stratum_pool can `stratum-fs put` it. DEFAULT-ON since Stage 6
    # (the toolchain ships in the default image); THYLACINE_BAKE_GOROOT=0 opts
    # out for a fast iteration loop, and an absent fork skips gracefully.
    build_go_goroot
    # Clade CL-5: assemble the build-storm payload (/storm) before the pool
    # fixture. Cheap (source copies + a generated Makefile) and derived from
    # the tree, so it must be re-staged on every clade-gate build rather than
    # left to a manual step like stage_clade's multi-hundred-MiB copy.
    # Gated on the SAME clade-stage-exists condition as the /clade pool put:
    # /storm without /clade is boot-fatal (joey's storm gate finds no
    # compiler), so a toolchain-less tree must bake neither half (#154, the
    # unannounced mirror of #101's staged-but-flag-unset case).
    if [[ "${THYLACINE_BAKE_CLADE:-0}" == "1" && -d "$BUILD_DIR/clade/stage/bin" ]]; then
        stage_storm
    fi

    # VIVARIUM V-7: stage the container bundles BEFORE the pool fixture so
    # populate_stratum_pool can `stratum-fs put` them at /vivarium.
    stage_viv_bundles
    # P6-pouch-stratumd-boot sub-chunk 16b-beta: produce the boot pool
    # fixture (pool.img + system.key) before build_ramfs so the keyfile
    # gets copied into the cpio at bin/system.key.
    build_stratum_pool_fixture
    # GOOS=thylacine Stage 1: cross-compile the Go boot probe before build_ramfs
    # bakes it. Skips cleanly if the Go fork is absent.
    build_go_probes
    # Go Stage 8c-1: cross-compile the Ambush debugger (the Thylacine Delve port)
    # before build_ramfs bakes it. Skips cleanly if the Go fork or the Ambush
    # fork is absent.
    build_ambush
    build_ramfs

    # P4-Ic5b2: produce build/disk.img alongside the kernel so
    # tools/test.sh's QEMU launch can attach it as virtio-blk-device's
    # backing store. Regeneration is cheap (~1 MiB sparse-write) and
    # keeps the on-disk signature byte-identical across rebuilds.
    build_disk
}

# A header a full spawn's look passes and nothing can run: one PT_INTERP, naming $2.
elf_with_interp() {   # <out> <interp-path>
    python3 - "$1" "$2" <<'PY'
import struct, sys
interp = sys.argv[2].encode() + b'\0'
ident = b'\x7fELF\x02\x01\x01' + bytes(9)
ehdr = ident + struct.pack('<HHIQQQIHHHHHH', 2, 183, 1, 0x400000, 64, 0, 0, 64, 56, 1, 0, 0, 0)
phdr = struct.pack('<IIQQQQQQ', 3, 4, 64 + 56, 0, 0, len(interp), len(interp), 1)
open(sys.argv[1], 'wb').write(ehdr + phdr + interp)
PY
    chmod 0755 "$1"
}

# A well-formed header I-12 refuses: one PT_LOAD, writable and executable.
elf_wx() {   # <out>
    python3 - "$1" <<'PY'
import struct, sys
ident = b'\x7fELF\x02\x01\x01' + bytes(9)
ehdr = ident + struct.pack('<HHIQQQIHHHHHH', 2, 183, 1, 0x400078, 64, 0, 0, 64, 56, 1, 0, 0, 0)
phdr = struct.pack('<IIQQQQQQ', 1, 7, 0, 0x400000, 0x400000, 120, 120, 0x1000)
open(sys.argv[1], 'wb').write(ehdr + phdr)
PY
    chmod 0755 "$1"
}

# TEST_LEVERS (BUILD-CONFIG-DESIGN.md 4.2, vote 136, #880): the display stack's
# test levers live behind each crate's `test-mode` feature, and each binary says
# TEST_LEVER_LINE at startup from code under that feature.
TEST_LEVER_BINS=(tapestryd halcyond lictor)
TEST_LEVER_LINE="test levers compiled in"

test_levers_resolved() {
    case "${THYLACINE_TEST_LEVERS:-1}" in
        1|0) echo "${THYLACINE_TEST_LEVERS:-1}" ;;
        *) echo "THYLACINE_TEST_LEVERS must be 0 or 1" >&2; return 1 ;;
    esac
}

# test_levers_verdict <dir> <where> <require>: judge the lever binaries in <dir>
# by content, both ways -- a stripped build that still carries the line did not
# strip, and a default build that lacks it would make the stripped build's
# absence prove nothing. <require>=1: a missing binary fails (it was just
# built); 0: a missing binary is skipped (an image may stage none).
test_levers_verdict() {
    local dir=$1 where=$2 require=$3 levers lb lf
    levers=$(test_levers_resolved) || return 1
    for lb in "${TEST_LEVER_BINS[@]}"; do
        lf="$dir/$lb"
        if [[ ! -f "$lf" ]]; then
            if (( require )); then echo "TEST_LEVERS: $lf was not built" >&2; return 1; fi
            continue
        fi
        if grep -a -q -F "$TEST_LEVER_LINE" "$lf"; then
            if (( levers == 0 )); then
                echo "TEST_LEVERS=n: $lb ($where) still carries '$TEST_LEVER_LINE' -- the strip did not take" >&2; return 1
            fi
        elif (( levers == 1 )); then
            echo "TEST_LEVERS=y: $lb ($where) lacks '$TEST_LEVER_LINE' -- the production check would prove nothing" >&2; return 1
        fi
    done
}

# test_mode_packages <cargo selection + feature args...>: the packages cargo's
# resolver turns `test-mode` on for in that one invocation, space-separated.
test_mode_packages() {
    local tree
    tree=$( cd "$REPO_ROOT/usr" && cargo tree --target "$USR_RS_TARGET" "$@" -e normal,build \
                --prefix none -f '{p}|{f}' ) || { echo "TEST_LEVERS: cargo tree failed ($*)" >&2; return 1; }
    awk -F'|' '{ sub(/ \(\*\)$/, "", $2); n = split($2, f, ","); for (i = 1; i <= n; i++) if (f[i] == "test-mode") { split($1, p, " "); print p[1] } }' \
        <<<"$tree" | sort -u | tr '\n' ' '
}

# A bake that was cut leaves files that look like a pool. A ramfs made beside them would not know of the system's disk.
whole_bake() {
    [[ -e "$BUILD_DIR/fixtures/system-disk.version.new" ]] || return 0
    echo "==> the last bake of the disks in $BUILD_DIR/fixtures did not come to its end: tools/build.sh kernel makes them anew" >&2
    return 1
}

build_ramfs() {
    local ramfs_src="$BUILD_DIR/ramfs-src"
    local ramfs_out="$BUILD_DIR/ramfs.cpio"
    # What people get has no key in it: each of their disks has its own, which the app puts in
    # (docs/SYSTEM-DISK-DESIGN.md 7.2).
    local ramfs_packed="$BUILD_DIR/ramfs-people.cpio"
    rm -f "$ramfs_packed" "$ramfs_packed.for" "$ramfs_out.for"

    # Rebuild from scratch so removed userspace binaries don't linger.
    rm -rf "$ramfs_src"
    mkdir -p "$ramfs_src"
    # The initrd root holds only bin/ and lib/ beside the kernel's synthetic
    # mount points (dec-2026-09-25-initrd-bin-directory): every program and
    # data file goes into bin/, so no staged name can meet a mount point's.
    # 0755 whatever the host's umask: every principal's X-search crosses it.
    local ramfs_bin="$ramfs_src/bin"
    mkdir -p "$ramfs_bin"
    chmod 0755 "$ramfs_bin"

    # Smoke files (read-side checks for devramfs).
    cat > "$ramfs_bin/welcome" <<'EOF'
Welcome to Thylacine ramfs.
EOF
    cat > "$ramfs_bin/version" <<'EOF'
Thylacine v0.1-dev
EOF
    # Go Stage 8c-1 (iteration 1): the Ambush non-interactive init script that
    # /bin/ambush-probe drives via `ambush attach <pid> /bin/ambush-child --init
    # /bin/ambush-init`. These commands run once against the attached, debug-stopped
    # /bin/ambush-child, then Ambush reads stdin -> EOF (the probe closes the child's
    # stdin) -> the REPL exits + detaches. No `exit` command (which would prompt
    # to kill the attached target and block on the EOF'd stdin).
    cat > "$ramfs_bin/ambush-init" <<'EOF'
goroutines
bt
print main.Sentinel
EOF
    # Go Stage 8c-4 (launch E2E): the Ambush init script /bin/ambush-probe drives via
    # `ambush exec /bin/ambush-child --init /bin/ambush-init-exec`. Ambush spawns the child
    # held and stops it at its ELF entry (`regs` first: the probe checks the launch
    # stop's PC against the entry, which tells a held launch from one that raced),
    # sets a HARDWARE breakpoint
    # at main.parkLoop (I-12/I-36 route every bp to the kernel hwbreak path), then
    # `continue` runs the target INTO the breakpoint (the whole-Proc stop). The
    # inspect commands then run against the bp-stopped multi-M target; stdin EOF
    # exits the REPL (killing the launched child). This is the 8c-2-fork
    # HW-breakpoint-routing + the kernel #95 focus-thread proof: break + continue +
    # bt/print at a real HW bp on a multi-M Go target.
    cat > "$ramfs_bin/ambush-init-exec" <<'EOF'
regs
break main.parkLoop
continue
goroutines
bt
print main.Sentinel
EOF
    # Stage D's abandoned-launch leg: `ambush dap-selftest /bin/ambush-child
    # /bin/ambush-nointerp` launches this first. A full spawn reads a file's header in
    # the parent and refuses one that is no image, so this is a header it passes: only
    # a PT_INTERP, naming nothing. The spawn makes a child, and that child dies in its
    # load before it runs; the failed launch must reap it. The mode is set rather than
    # left to the umask: without X the spawn is refused before any child exists, and
    # the leg fails saying so.
    elf_with_interp "$ramfs_bin/ambush-nointerp" /nonexistent/ld.so
    # execve.interpreter_says_why: interpreters that resolve and are no image. They live
    # here because the kernel tests run before anything is mounted but this.
    printf 'echo hi\n' > "$ramfs_bin/exec-notelf"
    : > "$ramfs_bin/exec-empty"
    chmod 0755 "$ramfs_bin/exec-notelf" "$ramfs_bin/exec-empty"
    elf_wx "$ramfs_bin/exec-wx"
    # U-6e-a: the `source` builtin's read fixture (/u-builtin-test sources
    # this and asserts the assignment + fn registration persist into the
    # caller's Env).
    cat > "$ramfs_bin/builtin-test.rc" <<'EOF'
let sourced_var = ok
fn sourced_fn { true }
EOF

    # D2 demo: a `#!/bin/ut` field-report script, baked 0755 so a logged-in
    # user can run it as a bare `fun.ut` (it lands in the initrd's bin/,
    # which joey binds at /bin). Exercises the shebang + `ut SCRIPT` execution path. The heredoc
    # is QUOTED so `$cwd` / `$(...)` stay literal for the script to interpret.
    cat > "$ramfs_bin/fun.ut" <<'EOF'
#!/bin/ut
# A little Thylacine field report -- a demo of script execution.
#   fun.ut      (it lives in /bin; runs from anywhere)

echo 'A thylacine field report:'
date

# Count the stripes on the pelt with a for-loop + arithmetic.
let stripes = $(seq 1 16)
let n = 0
for (s in $stripes) {
    let n = (( $n + 1 ))
}
echo "stripes on the pelt: $n"

# Shout the project creed through a pipe (echo | tr).
let creed = $(echo the thylacine is real | tr a-z A-Z)
echo "the creed: $creed"

# Sort the night's quarry by how its name ends, with case.
let quarry = $(echo wallaby potoroo eucalypt spinifex)
for (q in $quarry) {
    case $q {
        *oo => { echo "  hunt:  $q" }
        *by => { echo "  hunt:  $q" }
        *   => { echo "  graze: $q" }
    }
}

echo "the lair is at: $cwd"
echo 'the thylacine yips, and is gone.'
EOF
    chmod 0755 "$ramfs_bin/fun.ut"

    # aux/apps: a tour of the native /net tools, baked 0755 (runs as net-demo.ut).
    cp "$REPO_ROOT/usr/apps/net-demo.ut" "$ramfs_bin/net-demo.ut"
    chmod 0755 "$ramfs_bin/net-demo.ut"

    # P4-Ia1: copy any built C-side userspace binaries from build/usr
    # into the initrd's bin/. The list is curated below (not glob) so an
    # accidental CMake byproduct doesn't get shipped. Each binary's
    # source-of-truth comment lives in usr/<name>/CMakeLists.txt.
    local usr_bins=( "hello" "joey" "pipe-probe" "attach-probe" "stratumd-stub" "stub-driver" "stub-fs-probe" "stub-walk-probe" "thread-probe" "thread-fault-probe" "loom-bridge-probe" "loom-c-probe" "argwidth-probe" )
    for bin in "${usr_bins[@]}"; do
        local src="$USR_BUILD/$bin/$bin"
        if [[ -f "$src" ]]; then
            cp "$src" "$ramfs_bin/$bin"
            chmod 0755 "$ramfs_bin/$bin"
        fi
    done

    # P4-Ia2: copy any built Rust-side userspace binaries from
    # build/usr-rs/<target>/release/. Same curation discipline.
    # Binary name = crate's [[bin]] name = directory under usr/.
    local usr_rs_bins=( "hello-rs" "mmio-probe" "irq-probe" "virtio-blk-probe" "virtio-blk-rw" "virtio-net-probe" "virtio-net-arp" "virtio-net-loop" "netdev-driver" "netd" "nocturned" "virtio-serial" "power-key" "cardfs" "card-notice" "board-owner" "fshalt" "founding" "mac-line-probe" "newns" "nocturne-probe" "nocturne-vol" "nocturne-vol-probe" "nocturne-tap-probe" "nocturne-capture-probe" "ring-voice-probe" "lictor" "tapestryd" "tapestry-demo" "tapestry-battery" "aurora" "halcyon" "halcyond" "view" "view-decode" "gallery" "manual" "lantern" "warden" "menagerie-probe" "crash-probe" "virtio-mmio-source" "virtio-input" "virtio-gpu" "irq-bench" "corvus" "ptyfs" "pty-probe" "diorama" "diorama-probe" "viv" "viv-probe" "viv-pheno-probe" "ptyhost" "jc-probe" "susp-mask-child" "alloc-smoke" "protect-probe" "protect-guard-child" "bus-probe-child" "capacity-probe" "srvfull-probe" "heap-probe" "burrow-torture" "u-test" "u-redir-test" "u-builtin-test" "u-readdir-test" "u-glob-test" "u-subst-test" "u-repl-test" "u-6-test" "u-job-test" "u-7-test" "argv-smoke" "exec-probe" "fork-probe" "mycelium-probe" "coreutil-smoke" "fs-mut-smoke" "symlink-probe" "echo" "cat" "wc" "head" "tail" "true" "false" "seq" "sort" "uniq" "tr" "cut" "grep" "ls" "ps" "stat" "chmod" "clear" "mkdir" "rmdir" "rm" "touch" "cp" "mv" "tee" "basename" "dirname" "pwd" "sleep" "hexdump" "cmp" "yes" "realpath" "which" "env" "uname" "ns" "pelt" "qid" "realm" "ipconfig" "netstat" "nslookup" "ping" "nc" "dial" "con" "tcpproxy" "id" "whoami" "date" "aurora-push" "pipe-src" "pipe-sink" "legate-prover" "imperium-probe" "imperium" "jit-prover" "login" "ut" "nora" "prowl" "quarry" "loom-smoke" "loom-stress" "loom-bench" "loom-fixture" "loom-native-probe" "loom-death-probe" "debug-child" "debug-probe" "stack-child" "stack-probe" "hwbp-verify" "parley-echo" "parley-probe" "lsp-probe" "ambush-probe" "dap-probe" "cpubench" "fsbench" "net-echo" "netperf" "tlsperf" "sntp" "tls-smoke" "https" "curl" "wget" "httpd" "nettest" "weft-bench" "warp-prove" "haul" "kaua-term" "kaua-term-probe" "caps-probe" )
    local rs_release="$USR_RS_BUILD/$USR_RS_TARGET/release"
    for bin in "${usr_rs_bins[@]}"; do
        local src="$rs_release/$bin"
        if [[ -f "$src" ]]; then
            cp "$src" "$ramfs_bin/$bin"
            chmod 0755 "$ramfs_bin/$bin"
        fi
    done
    # At the consumer too: `build.sh ramfs`, or a host that skipped the Rust
    # build, stages whatever an earlier build left in $rs_release.
    test_levers_verdict "$ramfs_bin" "staged in the ramfs; rebuild userspace under this config" 0 || exit 1

    # Warp V-3b-3a (WARP-V3-DESIGN section 0.14): the Mesa Venus vn_renderer
    # backend loader-less ICD proof. A pouch/musl static ET_EXEC cross-built by
    # Mesa's meson (not a Thylacine crate, so it is not in the curated lists
    # above); fetched to build/clade/gl/ like the other Mesa prove bins, but
    # staged into the RAMFS ROOT (not the /clade pool tree) because the ICD
    # dispatch it exercises needs no GL/pool/FS -- so it rides a pool-less boot.
    # Optional + announced on the same terms as osmesa-prove: a tree without it
    # bakes fine and joey's venus smoke reports the binary absent.
    if [[ -f "$BUILD_DIR/clade/gl/thylacine-venus-prove" ]]; then
        local vp_src="$BUILD_DIR/clade/gl/thylacine-venus-prove"
        # STRIP into the ramfs (16.5 MiB unstripped -> the cpio each boot re-reads
        # + guest-resident RAM), keeping the unstripped source in build/clade/gl/
        # for fault-PC resolution -- the exact osmesa-prove posture. Fall back to a
        # raw copy if llvm-strip is absent: unlike the TLS bins, venus-prove needs
        # no strip to SPAWN (REVENANT R-4 retired the blob cap; exec demand-pages),
        # so this is pure economy, not correctness.
        "$LLVM_PREFIX/bin/llvm-strip" -o "$ramfs_bin/thylacine-venus-prove" "$vp_src" 2>/dev/null \
            || cp "$vp_src" "$ramfs_bin/thylacine-venus-prove"
        chmod 0755 "$ramfs_bin/thylacine-venus-prove"
        # Witness the SOURCE artifact's identity (size + short sha) so a STALE
        # stage is visible in the bake log: this binary is fetched from the
        # in-flux mesa fork and is covered by NO freshness check (the #120/#139
        # stale-fetch trap -- a re-fetch that did not happen stages old bytes and
        # announces green).
        local vp_sz vp_sha
        vp_sz=$(wc -c < "$vp_src" | tr -d ' ')
        vp_sha=$(shasum -a 256 "$vp_src" 2>/dev/null | cut -c1-12)
        echo "    ramfs: staged thylacine-venus-prove (Warp V-3b-3a; src ${vp_sz} B sha256:${vp_sha})"
    else
        echo "    ramfs: staging without thylacine-venus-prove: none at $BUILD_DIR/clade/gl/ (V-3b-3a venus smoke will report absent)"
    fi

    # Warp W-3e: the SDL2 Vulkan first-frame witness (SDL_thylacinevulkan glue
    # + the W-3d swapchain + presents that DIRECT-bind). Same terms as
    # venus-prove above in every respect: mesa-fork-fetched, ramfs bin/,
    # stripped, optional + announced, identity-witnessed against the stale-fetch
    # trap.
    if [[ -f "$BUILD_DIR/clade/gl/thylacine-vk-sdl-prove" ]] \
        && ! prebuilt_window_pays "$BUILD_DIR/clade/gl/thylacine-vk-sdl-prove"; then
        echo "    ramfs: NOT staging thylacine-vk-sdl-prove: it was linked with a window client that names nobody who pays, and tapestryd refuses its windows (TAPESTRY.md 18.3a); link it again"
    elif [[ -f "$BUILD_DIR/clade/gl/thylacine-vk-sdl-prove" ]]; then
        local vkp_src="$BUILD_DIR/clade/gl/thylacine-vk-sdl-prove"
        "$LLVM_PREFIX/bin/llvm-strip" -o "$ramfs_bin/thylacine-vk-sdl-prove" "$vkp_src" 2>/dev/null \
            || cp "$vkp_src" "$ramfs_bin/thylacine-vk-sdl-prove"
        chmod 0755 "$ramfs_bin/thylacine-vk-sdl-prove"
        local vkp_sz vkp_sha
        vkp_sz=$(wc -c < "$vkp_src" | tr -d ' ')
        vkp_sha=$(shasum -a 256 "$vkp_src" 2>/dev/null | cut -c1-12)
        echo "    ramfs: staged thylacine-vk-sdl-prove (Warp W-3e; src ${vkp_sz} B sha256:${vkp_sha})"
    else
        echo "    ramfs: staging without thylacine-vk-sdl-prove: none at $BUILD_DIR/clade/gl/ (W-3e vk-sdl smoke will report absent)"
    fi

    # Warp W-4: the vkQuake binary itself. Ramfs-resident (stripped it is
    # ~7 MB -- the venus ICD without any LLVM, so no /clade/bin launcher
    # detour); its DATA comes from the /quake pool bake (pak0.pak +
    # vkquake.pak), so a ramfs-only boot runs the engine to the "couldn't
    # load pak" error and no further. Optional + announced on the same
    # terms as the witnesses above.
    if [[ -f "$BUILD_DIR/clade/gl/vkquake" ]] && ! prebuilt_window_pays "$BUILD_DIR/clade/gl/vkquake"; then
        echo "    ramfs: NOT staging vkquake: it was linked with a window client that names nobody who pays, and tapestryd refuses its windows (TAPESTRY.md 18.3a); fetch the venus link set and build it again"
    elif [[ -f "$BUILD_DIR/clade/gl/vkquake" ]]; then
        local vkq_src="$BUILD_DIR/clade/gl/vkquake"
        "$LLVM_PREFIX/bin/llvm-strip" -o "$ramfs_bin/vkquake" "$vkq_src" 2>/dev/null \
            || cp "$vkq_src" "$ramfs_bin/vkquake"
        chmod 0755 "$ramfs_bin/vkquake"
        local vkq_sz vkq_sha
        vkq_sz=$(wc -c < "$vkq_src" | tr -d ' ')
        vkq_sha=$(shasum -a 256 "$vkq_src" 2>/dev/null | cut -c1-12)
        echo "    ramfs: staged vkquake (Warp W-4; src ${vkq_sz} B sha256:${vkq_sha})"
    else
        echo "    ramfs: no vkquake at $BUILD_DIR/clade/gl/ -- staging without it (the W-4 FPS gate will skip)"
    fi

    # GOOS=thylacine Stage 1: bake the Go boot probe (build_go_probes produced it
    # under $BUILD_DIR/go/). Shipped UNSTRIPPED (~1.5 MiB) -- the REVENANT
    # file-backed exec path carries it, like net-echo. Absent if the Go fork was
    # not present at build time (build_go_probes skipped); the joey go-hello
    # probe then degrades to "not spawned".
    local go_bins=( "go-hello" "go-goroutines" "go-threads" "go-fs" "go-exec" "go-net" "go-env" "go-web" "go-get" "ambush" "ambush-child" )
    local go_release="$BUILD_DIR/go"
    for bin in "${go_bins[@]}"; do
        local src="$go_release/$bin"
        if [[ -f "$src" ]]; then
            cp "$src" "$ramfs_bin/$bin"
            chmod 0755 "$ramfs_bin/$bin"
        fi
    done

    # net-7c-2 / net-8c-2: the native rustls TLS binaries link the full rustls +
    # RustCrypto stack and exceed the OLD SYS_SPAWN_BLOB_MAX (1 MiB) UNSTRIPPED
    # (tls-smoke ~1.11 MiB, https ~1.06 MiB, net-echo ~1.10 MiB). REVENANT R-4
    # (#231) RETIRED that cap: exec no longer slurps the whole binary -- it
    # demand-pages text + eager-copies data per segment -- so a >1 MiB binary
    # execs. **net-echo is now shipped UNSTRIPPED on purpose**: its boot probe
    # (joey: net-8 PROBE) execs a ~1.1 MiB binary via the file-backed path -- the
    # live R-4 >1-MiB-exec proof. The remaining TLS bins stay stripped purely for
    # ramfs-SIZE economy (-> ~520-543 KiB each; no userspace tool consumes their
    # symbols), NOT for correctness; un-stripping them is now safe but grows the
    # cpio (a separable build-economy choice). The UNSTRIPPED artifacts stay under
    # build/usr-rs/.../release/ for manual fault-PC resolution.
    local tls_strip_bins=( "tls-smoke" "https" "curl" "wget" "tlsperf" )
    local llvm_strip="$LLVM_PREFIX/bin/llvm-strip"
    if [[ ! -x "$llvm_strip" ]]; then
        echo "==> ramfs: llvm-strip not found at $llvm_strip -- the TLS bins exceed" >&2
        echo "    SYS_SPAWN_BLOB_MAX unstripped and would fail to spawn. Set LLVM_PREFIX." >&2
        exit 1
    fi
    for bin in "${tls_strip_bins[@]}"; do
        if [[ -f "$ramfs_bin/$bin" ]]; then
            "$llvm_strip" --strip-all "$ramfs_bin/$bin" \
                || { echo "==> ramfs: llvm-strip $bin FAILED" >&2; exit 1; }
        fi
    done
    ledger "ramfs.cpio: TLS bins stripped for ramfs economy (tls-smoke + https + curl + wget + tlsperf); net-echo ships UNSTRIPPED (~1.1 MiB) -- the live REVENANT R-4 >1-MiB-exec proof"

    # P6-pouch-hello-smoke: copy the pouch POSIX test binaries (built
    # against the pouch sysroot by build_pouch_progs) into the initrd's bin/.
    # Same curation discipline — explicit list, not a glob.
    # Track R (Rust std port): /r1hello is the R-1 witness (built by
    # build_rust_progs, staged into $pouch_progs like the pouch binaries). The
    # -f guard in the copy loop below stages nothing when build_rust_progs
    # self-skipped off the track-R box, so this entry is inert there.
    local pouch_bins=( "pouch-hello" "pouch-hello-stdio" "pouch-hello-printf" "pouch-hello-malloc" "pouch-hello-mallocng-torture" "pouch-hello-threads" "pouch-hello-cancel" "pouch-hello-exitgroup" "pouch-hello-poll" "pouch-hello-getrandom" "pouch-hello-sockets" "pouch-hello-net" "pouch-hello-pair" "pouch-hello-dgram" "pouch-hello-stream" "pouch-hello-signals" "pouch-hello-sodium" "pouch-hello-argv" "pouch-hello-fault" "pouch-hello-pty" "pouch-hello-fopen" "pouch-hello-fd" "pouch-hello-links" "pouch-hello-times" "pouch-hello-tz" "pouch-hello-locks" "pouch-hello-fs" "pouch-hello-env" "pouch-hello-spawn" "pouch-hello-susp" "pouch-hello-reentry" "pouch-hello-identity" "pouch-hello-mem" "pouch-hello-guard" "pouch-hello-jitthunk" "pouch-hello-descriptor-ops" "pouch-hello-dup2-self" "pouch-hello-handle-query" "pouch-hello-spawn-actions" "pouch-hello-fdfull" "pouch-hello-dlopen" "pouch-hello-cxx" "sdl-probe" "sdl-audio-probe" "make" "r1hello" )
    local pouch_progs="$BUILD_DIR/pouch/progs"
    # DX-2 (Cryptid): dosbox-x (17.6 MB) is DEFAULT-ON (operator direction
    # 2026-09-03; mirrors build_go_goroot's opt-out). THYLACINE_BAKE_DOSBOX=0
    # opts out for a fast iteration loop; an absent LLVM C++ fork leaves no
    # binary, so the -f guard below stages nothing.
    [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" ]] && pouch_bins+=( "dosbox-x" )
    [[ "${THYLACINE_BAKE_QUAKE:-1}" == "1" ]] && pouch_bins+=( "tyr-quake" "tyr-glquake" )
    for bin in "${pouch_bins[@]}"; do
        local src="$pouch_progs/$bin"
        if [[ -f "$src" ]]; then
            cp "$src" "$ramfs_bin/$bin"
            chmod 0755 "$ramfs_bin/$bin"
        fi
    done

    # B-1d: /lib, the dynamic loader's directory (ARCH 6.5 "Dynamic loading";
    # the vote of 2026-09-24): libc.so, the interpreter every dynamic Pouch
    # program names, and the prover's plugin, which it finds there by bare
    # name. Pre-pivot /lib is this directory; post-pivot joey binds it in
    # front of the disk's /lib. The prover itself rides pouch_bins. Without
    # the LLVM fork there is no libc.so, no prover and no lib/; with it, all
    # three must reach the archive (mkcpio --require below), and joey fails
    # a boot that ships the prover without its loader.
    local dynbin
    # joey spawns bin/stratumd from this archive to mount the root, so an archive
    # without it cannot boot -- and the copy below is quiet when the binary is
    # absent (a sysroot rebuild empties build/pouch; `ramfs` and `go-probes` bake
    # without building stratumd). Required, so such a bake fails here instead.
    local cpio_require=( --require bin/joey --require bin/stratumd )
    if [[ -f "$BUILD_DIR/sysroot/lib/libc.so" ]]; then
        cpio_require+=( --require lib/libc.so )
        # The prover and its plugin are no part of an image for people.
        [[ "$first_start" == ON ]] || cpio_require+=( --require lib/libdlprobe.so --require bin/pouch-hello-dlopen )
        # 0755 whatever the host's umask: every principal's X-search crosses it.
        mkdir -p "$ramfs_src/lib"
        chmod 0755 "$ramfs_src/lib"
        for dynbin in "$BUILD_DIR/sysroot/lib/libc.so" "$pouch_progs/libdlprobe.so"; do
            if [[ -f "$dynbin" ]]; then
                cp "$dynbin" "$ramfs_src/lib/$(basename "$dynbin")"
                chmod 0755 "$ramfs_src/lib/$(basename "$dynbin")"
            fi
        done
    fi

    # The keyboard layouts that can be chosen by name (TAPESTRY.md 18.4), with the
    # licence of the tables that they were made of. The compositor and the trusted
    # screen read them, and have this archive for their root; behind the pivot it is
    # the first of /lib, so everybody else sees the same files.
    mkdir -p "$ramfs_src/lib/keymap"
    cp "$REPO_ROOT"/usr/lib/keymap/* "$ramfs_src/lib/keymap/"
    chmod 0755 "$ramfs_src/lib" "$ramfs_src/lib/keymap"
    chmod 0444 "$ramfs_src"/lib/keymap/*

    # DX-2c (Cryptid: run a real DOS program): emit the DX2C.COM DOS program
    # into the initrd's bin/. It is a DATA file (a DOS .COM the emulated guest
    # runs, NOT a Thylacine binary), so it rides the bake directly rather than
    # pouch_bins. The ls-gfx-dosbox gate mounts a writable guest dir as C:,
    # copies this in, runs it, and reads back C:\OUT.TXT ("DX-2C-OK"). Same
    # THYLACINE_BAKE_DOSBOX default-on gate as the emulator binary above.
    if [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" ]]; then
        python3 "$REPO_ROOT/tools/dx2c-dosprog.py" "$ramfs_bin/DX2C.COM" \
            || { echo "==> ramfs: DX2C.COM emit FAILED" >&2; exit 1; }
        chmod 0644 "$ramfs_bin/DX2C.COM"
        ledger "ramfs.cpio: staged DX2C.COM (DX-2c DOS run-a-program witness)"
        # DX-3: the DX3K.COM keystroke witness -- prints a prompt, reads ONE key
        # (INT 21h AH=08h), writes "KEY=<c>" to C:\OUT.TXT. The
        # ls-gfx-dosbox-input gate injects a key via QMP and reads the file
        # back, proving the QMP -> virtio-keyboard -> tapestryd -> SDL -> DOS
        # input path end to end.
        python3 "$REPO_ROOT/tools/dx3-keyprog.py" "$ramfs_bin/DX3K.COM" \
            || { echo "==> ramfs: DX3K.COM emit FAILED" >&2; exit 1; }
        chmod 0644 "$ramfs_bin/DX3K.COM"
        ledger "ramfs.cpio: staged DX3K.COM (DX-3 DOS keystroke witness)"
        # DX-3b: a sample DOSBox-X config demonstrating declarative startup.
        # `dosbox-x -conf <file>` loads settings + runs the [autoexec] section
        # (the file-based equivalent of -c flags). The ls-gfx-dosbox-conf gate
        # proves -conf loads the [autoexec] from a file (OUT.TXT appears with NO
        # -c flags passed).
        cat > "$ramfs_bin/dosbox-x.conf" <<'DOSBOXCONF'
# Thylacine DOSBox-X sample config (DX-3b). Load it with:
#   dosbox-x -conf /path/to/dosbox-x.conf
# The [autoexec] section runs at startup -- the declarative form of -c flags.
# Sound plays through Nocturne on Thylacine (N-2a-4): DOSBox-X's mixer reaches
# the SDL thylacine audio backend, so a card is detected and heard.
[sdl]
output=surface

[autoexec]
@echo off
mount c /home/michael
c:
DX2C.COM
DOSBOXCONF
        chmod 0644 "$ramfs_bin/dosbox-x.conf"
        ledger "ramfs.cpio: staged dosbox-x.conf (DX-3b sample config/autoexec)"
    fi


    # P6-pouch-stratumd-boot (sub-chunk 16a): copy the cross-built stratumd
    # daemon binary if build_stratumd has produced it. Separate from
    # pouch_bins because stratumd is the real daemon (not a hello test
    # binary) — by sub-chunk 16c it will be spawned by joey + drive the
    # /sysroot mount + ramfs pivot. At 16a it's a "does it actually run
    # in Thylacine" probe.
    local pouch_daemon_bins=( "stratumd" )
    for bin in "${pouch_daemon_bins[@]}"; do
        local src="$pouch_progs/$bin"
        if [[ -f "$src" ]]; then
            cp "$src" "$ramfs_bin/$bin"
            chmod 0755 "$ramfs_bin/$bin"
        fi
    done

    # P6-pouch-stratumd-boot (sub-chunk 16b-gamma): copy the boot pool
    # keyfile into the initrd's bin/ as /bin/system.key per the K1 initramfs-
    # literal-key boot decision (scripture commit e82e945; v1.0 root
    # placement per the 16b-gamma scope; an FHS-shaped /etc/stratum/ is a
    # v1.x lift).
    # joey passes this path to stratumd via argv[--keyfile]. The
    # fixture is generated by build_stratum_pool_fixture before this.
    # With FIRST_START=y it comes in behind everything else, below.
    local keyfile_src="$BUILD_DIR/fixtures/system.key"
    if [[ -f "$keyfile_src" && "$first_start" != ON ]]; then
        cp "$keyfile_src" "$ramfs_bin/system.key"
        chmod 0400 "$ramfs_bin/system.key"
    fi
    whole_bake || exit 1
    # The key of the system's own disk, and what joey expects to find on it (docs/SYSTEM-DISK-DESIGN.md 4).
    if [[ -f "$BUILD_DIR/fixtures/system-disk.version" ]]; then
        cp "$BUILD_DIR/fixtures/system-disk.key" "$BUILD_DIR/fixtures/system-disk.version" "$ramfs_bin/"
        chmod 0400 "$ramfs_bin/system-disk.key" && chmod 0444 "$ramfs_bin/system-disk.version"
    fi

    # The root holds bin/ and lib/ only; the six mount points are the kernel's.
    # A file staged beside them would load and then vanish at the pivot, where
    # joey carries only bin/ and lib/ across.
    local stray
    stray="$(find "$ramfs_src" -mindepth 1 -maxdepth 1 ! -name bin ! -name lib -print)"
    if [[ -n "$stray" ]]; then
        echo "==> ramfs: staged outside bin/ and lib/: $stray" >&2
        exit 1
    fi

    people_image ramfs "$ramfs_src" || exit 1
    no_builder_paths "the ramfs" "$ramfs_src" || exit 1
    [[ "$first_start" == ON ]] || ramfs_packed="$ramfs_out"
    python3 "$REPO_ROOT/tools/mkcpio.py" "$ramfs_src" "$ramfs_packed" \
        ${cpio_require[@]+"${cpio_require[@]}"}
    bc_say_whom "$ramfs_packed"
    # The one that starts here is made as the app makes a person's.
    if [[ "$first_start" == ON ]]; then
        python3 "$REPO_ROOT/tools/mkcpio.py" --add "$ramfs_packed" "$ramfs_out" bin/system.key "$keyfile_src" || exit 1
    fi
    echo "==> ramfs cpio: $ramfs_out"
    ledger "ramfs.cpio: REBUILT (bakes the current userspace binaries + system.key)"

    # #91: the ARMv8.0 floor, checked HERE because this is the chokepoint --
    # every path that bakes a ramfs passes through it, so a new toolchain site
    # cannot ship an above-floor binary without meeting this. (The #101
    # lesson: verify at the chokepoint, not by copying a check into each
    # harness.) ~7 s. The big pool payloads -- /clade, /goroot -- are the
    # `--all` scan, run by `make check-floor`; they are ~6 min and change only
    # when the builder rebuilds them.
    #
    # Deliberately FATAL, and deliberately without a skip switch: #71 shipped
    # for months precisely because nothing failed. A checker that cannot
    # verify itself stops the build rather than passing quietly.
    echo "==> v8.0 floor check (task #91)"
    python3 "$REPO_ROOT/tools/check-v80-floor.py" \
        || { echo "==> v8.0 floor check FAILED -- see PORTABILITY.md section 3" >&2
             exit 1; }

    # #173: the invariant registries. CLAUDE.md instructs "keep the ROW SET in
    # sync with ARCH section 28", records that the drift already happened once
    # (RW-10), and had drifted again by four rows -- while I-45, enforced in
    # code and prosecuted by name, had no row in either table. The repair left
    # nothing that could fail, so it recurred. Same argument as the floor check
    # above: fatal, no skip switch. Sub-second.
    echo "==> invariant registry check (task #173)"
    python3 "$REPO_ROOT/tools/check-invariants.py" \
        || { echo "==> invariant registry check FAILED -- ARCH section 28 and" >&2
             echo "    CLAUDE.md's condensed table must carry the same rows" >&2
             exit 1; }

    # A pipe in a row's text, or a blank line inside a table, hides the rest of the
    # row when the page is rendered, and an editor shows nothing wrong.
    echo "==> document table check (every cell of a scripture table renders)"
    bash "$REPO_ROOT/tools/check-doc-tables.sh" \
        || { echo "==> document table check FAILED -- see tools/check-doc-tables.sh" >&2
             exit 1; }

    # /bin/bash is 3.2 on macOS, and a Mac without another one builds with it. It
    # stops in the middle of a script that it cannot read.
    echo "==> shell script check (the system's own bash reads the build's scripts)"
    local script
    for script in "$REPO_ROOT"/tools/*.sh "$REPO_ROOT"/macrunner/*.sh "$REPO_ROOT"/macrunner/*/*.sh; do
        /bin/bash -n "$script" \
            || { echo "==> shell script check FAILED -- /bin/bash cannot read $script" >&2
                 exit 1; }
    done

    # A scenario needle reading across two console writes misses when another
    # process's line lands between them, and the gate reports the wrong failure.
    echo "==> console line check (a needle reads one write)"
    python3 "$REPO_ROOT/tools/check-console-lines.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-console-lines.py" --root "$REPO_ROOT" \
        || { echo "==> console line check FAILED -- see tools/check-console-lines.py" >&2
             exit 1; }

    # expect takes -timeout beside a braced block as one pattern, so no arm fires.
    echo "==> expect form check (a bounded wait arms its arms)"
    python3 "$REPO_ROOT/tools/check-expect-forms.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-expect-forms.py" --root "$REPO_ROOT" \
        || { echo "==> expect form check FAILED -- see tools/check-expect-forms.py" >&2
             exit 1; }

    # An unbound chord does nothing and says nothing, and the scenario blames the system.
    echo "==> scenario chord check (a scenario presses what is bound)"
    python3 "$REPO_ROOT/tools/check-scenario-chords.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-scenario-chords.py" --root "$REPO_ROOT" \
        || { echo "==> scenario chord check FAILED -- see tools/check-scenario-chords.py" >&2
             exit 1; }

    # WebKit's patches carry call numbers and limits of the kernel's, and most builds
    # do not compile WebKit.
    echo "==> WebKit number check (the patches and the kernel's headers agree)"
    python3 "$REPO_ROOT/tools/check-webkit-numbers.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-webkit-numbers.py" --root "$REPO_ROOT" \
        || { echo "==> WebKit number check FAILED -- see tools/check-webkit-numbers.py" >&2
             exit 1; }

    # The scenarios that read the glass take the trusted screen's ground colour
    # from the renderer's source; a reworded declaration fails them minutes in.
    echo "==> trusted ground check (the glass scenarios can read lictor's colour)"
    python3 "$REPO_ROOT/tools/interactive/sak_glass.py" "$REPO_ROOT/usr/lictor/src/render.rs" \
        || { echo "==> trusted ground check FAILED -- tools/interactive/sak_glass.py" \
                  "finds no BG in usr/lictor/src/render.rs" >&2
             exit 1; }

    # libthyla-rs runs on no host, so its errno tables are checked here: each
    # variant's errno decodes back to it, and each has a text.
    echo "==> libthyla-rs errno tables (err.rs encode, decode and text agree)"
    python3 "$REPO_ROOT/tools/check-err-rs.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-err-rs.py" --root "$REPO_ROOT" \
        || { echo "==> errno table check FAILED -- see tools/check-err-rs.py" >&2
             exit 1; }

    # joey's stratumd drain reader must never write to the console: an IM-1
    # episode would park it, and stratumd would block on its full pipe. joey's
    # boot selftest runs while joey still owns the console, so it cannot see
    # that; this reads the built joey. Fatal, self-testing, about a second.
    echo "==> drain reader check (joey's reader cannot reach a console write)"
    python3 "$REPO_ROOT/tools/check-drain-reader.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-drain-reader.py" --root "$REPO_ROOT" \
               --elf "$USR_BUILD/joey/joey" --objdump "$LLVM_PREFIX/bin/llvm-objdump" \
        || { echo "==> drain reader check FAILED -- see tools/check-drain-reader.py" >&2
             exit 1; }

    # ERRORS.md principle 6: a syscall argument that does not fit is refused,
    # never cast down. Fatal, self-testing, sub-second.
    echo "==> argument width check (ERRORS.md principle 6)"
    python3 "$REPO_ROOT/tools/check-arg-width.py" "$REPO_ROOT/kernel/syscall.c" "$REPO_ROOT/kernel/filelock.c" \
        || { echo "==> argument width check FAILED -- a raw syscall argument is" >&2
             echo "    narrowed with no full-width check first" >&2
             exit 1; }

    # A session finds its audit row by the first cell. Merges lost the
    # VMO / BURROW row and copied five others with divergent addenda, and
    # nothing failed (OPEN-BUGS 2026-10-28T02:20Z). Fatal, self-testing,
    # sub-second.
    echo "==> audit-trigger row check"
    python3 "$REPO_ROOT/tools/check-audit-rows.py" --self-test \
        && python3 "$REPO_ROOT/tools/check-audit-rows.py" \
        || { echo "==> audit-trigger row check FAILED -- a row is duplicated, or an" >&2
             echo "    unpushed merge dropped one and this tree still lacks it" >&2
             exit 1; }

    # The kernel suite's skip verdict (vote 17), on the host: the bootargs
    # run-vm.sh declares for each launcher configuration against the skips
    # test.sh's skip block lets pass. Nothing ran it, and it went stale for
    # nine days (OPEN-BUGS 2026-11-19T07:17Z); operator vote M39 put it here.
    # It runs a copy of run-vm.sh in a scratch tree under a stand-in QEMU, so
    # it never touches a boot from this tree. Fatal, about 7 s.
    echo "==> skip verdict check (run-vm.sh's declarations against test.sh's skip block)"
    python3 "$REPO_ROOT/tools/test-skip-verdict.py" --logs "$BUILD_DIR/skip-verdict" \
        > "$BUILD_DIR/skip-verdict.log" 2>&1 \
        || { tail -20 "$BUILD_DIR/skip-verdict.log" >&2
             echo "==> skip verdict check FAILED -- see tools/test-skip-verdict.py" >&2
             echo "    and $BUILD_DIR/skip-verdict.log" >&2
             exit 1; }

    # The symbol table's second link (regen-halls-symtab.sh): it went on when the
    # link failed, with no kernel left and exit 0. Under stand-ins; a second.
    python3 "$REPO_ROOT/tools/test-regen-halls-symtab.py" --logs "$BUILD_DIR/regen-halls-symtab" \
        > "$BUILD_DIR/regen-halls-symtab.log" 2>&1 \
        || { tail -20 "$BUILD_DIR/regen-halls-symtab.log" >&2
             echo "==> symbol table link check FAILED -- see tools/test-regen-halls-symtab.py" >&2
             exit 1; }

    # The key that test.sh sends to the guest's input probe goes out whether or not
    # the injector's log can be written. Under a stand-in QEMU; about two seconds.
    python3 "$REPO_ROOT/tools/test-qmp-inject-key.py" > "$BUILD_DIR/qmp-inject-key.log" 2>&1 \
        || { tail -20 "$BUILD_DIR/qmp-inject-key.log" >&2
             echo "==> key injector check FAILED -- see tools/test-qmp-inject-key.py" >&2
             exit 1; }
}

# GOOS=thylacine Go-port (Stage 1): cross-compile the runtime-direct Go probe
# binaries with the Thylacine Go fork ($GOFORK) and stage them under
# $BUILD_DIR/go/ so build_ramfs bakes them into the initrd's bin/. The Go fork lives
# outside this repo; if it is absent, skip cleanly (the binary is not baked and
# joey's go-hello probe degrades to "not spawned" -- a fresh checkout still
# builds). The Go binary is shipped UNSTRIPPED (>1 MiB) -- the REVENANT
# file-backed exec path carries it, like net-echo.
build_go_probes() {
    local go_bin="$GOFORK/bin/go"
    local go_out="$BUILD_DIR/go"
    local -a probes=( go-hello go-goroutines go-threads go-fs go-exec go-net go-env go-web go-get ambush-child )
    local probe
    if [[ ! -x "$go_bin" ]]; then
        echo "==> Go-port: fork toolchain not found at $go_bin -- skipping go-hello (set GOFORK)"
        # Drop the probes an earlier build left: build_ramfs bakes whatever is
        # here, and joey would run a binary no current fork built.
        for probe in "${probes[@]}"; do rm -f "$go_out/$probe"; done
        return 0
    fi
    mkdir -p "$go_out"
    echo "==> Building Go probes (GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0, fork=$GOFORK)"
    # `go build` infers GOROOT from the fork's own bin/go location, so the fork's
    # GOOS=thylacine runtime is used. Each probe is its own module (go.mod), which
    # keeps the build self-contained.
    #   go-hello      -- Stage 1: println hello (single goroutine, exit).
    #   go-goroutines -- Stage 2: GOMAXPROCS(4) workers, channels, WaitGroup,
    #                    sync/atomic, and a concurrent runtime.GC() (multi-M
    #                    SYS_THREAD_SPAWN + torpor sched-sync + STW GC + decommit).
    #   go-threads    -- the thread budget (ARCH 7.3.5): 300 goroutines locked to
    #                    300 Ms at once; joey runs it as a user under the default
    #                    budget (must pass) and under 256 (must die).
    #   go-fs         -- Stage 3a: os/syscall file I/O (create/write/read/stat/
    #                    seek/readdir/rename/remove) against the post-pivot FS.
    #   go-exec       -- Stage 3b: os/exec (spawn a /bin coreutil via
    #                    SYS_SPAWN_FULL_ARGV, capture stdout through a pipe,
    #                    reap via SYS_WAIT_PID, read the exit status).
    #   go-net        -- Stage 3c: net (the plan9-shaped net package over netd's
    #                    /net) -- listen + accept + dial + TCP round-trip on the
    #                    resident lo (cs/clone/connect/announce/data; blocking
    #                    accept-open + Read ride the entersyscall path).
    #   go-web        -- Stage 5 (half 1): net/http against a real URL (DNS via
    #                    /net/cs -> slirp, TLS + x509 against the baked system
    #                    CA bundle, h2 via ALPN). EXTERNAL-NETWORK dependent:
    #                    never boot-wired; driven by go5.exp + by hand.
    #   go-get        -- Stage 5 (half 2): the module workflow driver (embedded
    #                    demo project; /env-set module env; go mod tidy pulls
    #                    from proxy.golang.org through /net; build; run the
    #                    result). EXTERNAL-NETWORK dependent, like go-web.
    for probe in "${probes[@]}"; do
        ( cd "$REPO_ROOT/usr/$probe" && \
          GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 "$go_bin" build -trimpath -o "$go_out/$probe" . ) \
            || { echo "==> Go-port: go build $probe FAILED" >&2; return 1; }
        echo "==> Go probe built: $go_out/$probe"
        ls -la "$go_out/$probe"
    done
    ledger "go-hello + go-goroutines + go-threads + go-fs + go-exec + go-net + go-env + go-web + go-get: Go cross-compile (GOOS=thylacine) -> ramfs (Stage 1/2/3a/3b/3c/4a boot probes + Stage 5 on-demand probes)"
}

# Go Stage 8c-1: cross-compile the Ambush debugger -- the Thylacine port of Delve
# (a Go program) -- with the Go fork's toolchain ($GOFORK/bin/go), so its
# GOOS=thylacine runtime + the proc_thylacine debug-fs backend are used. The
# Ambush fork source lives OUTSIDE this repo ($AMBUSHFORK, default
# ~/projects/ambush); it is self-contained (vendored deps) so the build is
# offline (-mod=vendor). STRIPPED (-s -w): Ambush reads the TARGET's debug info,
# never its own, so its symbols are dead weight in the ramfs (the ~15 MiB
# unstripped binary halves to ~9 MiB). Skips cleanly if EITHER fork is absent --
# Ambush is optional infra (like the Go probes): the binary is unbaked and joey's
# /ambush-probe SKIPs, so a fresh checkout still builds + boots.
build_ambush() {
    local go_bin="$GOFORK/bin/go"
    local ambush_src="${AMBUSHFORK:-$HOME/projects/ambush}"
    local go_out="$BUILD_DIR/go"
    if [[ ! -x "$go_bin" ]]; then
        echo "==> Ambush: Go fork toolchain not found at $go_bin -- skipping (set GOFORK)"
        rm -f "$go_out/ambush"   # an earlier build's binary is not this build's
        return 0
    fi
    if [[ ! -d "$ambush_src/cmd/dlv" ]]; then
        echo "==> Ambush: fork source not found at $ambush_src -- skipping (set AMBUSHFORK)"
        rm -f "$go_out/ambush"
        return 0
    fi
    mkdir -p "$go_out"
    ambush_fork_check "$ambush_src" || return 1
    echo "==> Building Ambush (GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0, fork=$ambush_src)"
    ( cd "$ambush_src" && \
      GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 "$go_bin" build -trimpath -mod=vendor \
        -ldflags="-s -w" -o "$go_out/ambush" ./cmd/dlv ) \
        || { echo "==> Ambush: go build FAILED" >&2; return 1; }
    echo "==> Ambush built: $go_out/ambush"
    ls -la "$go_out/ambush"
    ledger "ambush: Delve port cross-compile (GOOS=thylacine, stripped) -> ramfs (Stage 8c-1 debugger)"
}

# GOOS=thylacine Stage 4b: assemble a trimmed thylacine GOROOT (the cross-built
# toolchain binaries + the stdlib SOURCE) under $BUILD_DIR/go/goroot, for the
# on-device `go build` (Stage 4c). DEFAULT-ON since Stage 6: the toolchain
# ships in the default image (GO-PORT-PLAN "BY DEFAULT"), retiring the
# every-invocation THYLACINE_BAKE_GOROOT=1 recipe and its forgot-the-flag
# footgun (a pool without /goroot broke every go probe). Set
# THYLACINE_BAKE_GOROOT=0 to opt out for a fast iteration loop (a pool sized for
# the staged data alone, no cross-build/populate); an absent fork skips gracefully either way. When
# staged, build_stratum_pool_fixture grows pool.img and populate_stratum_pool
# `stratum-fs put`s this tree at /goroot. The `go` driver shells out to
# $GOROOT/pkg/tool/thylacine_arm64/{compile,link,asm,...} and compiles a
# program's imports from $GOROOT/src on the device.
build_go_goroot() {
    if [[ "${THYLACINE_BAKE_GOROOT:-1}" != "1" ]]; then
        # Explicit opt-out: remove any stale stage so the pool-size + populate
        # sites (which also key on the -d check) cannot bake a leftover tree.
        rm -rf "$BUILD_DIR/go/goroot"
        return 0
    fi
    local go_bin="$GOFORK/bin/go"
    if [[ ! -x "$go_bin" ]]; then
        echo "==> Go GOROOT bake: fork toolchain not found at $go_bin -- skipping (set GOFORK)"
        forage_hint go "the Go toolchain fork" "$go_bin"
        # Drop any stale stage from an earlier build: baking a tree the current
        # fork can no longer rebuild would ship outdated toolchain bytes.
        rm -rf "$BUILD_DIR/go/goroot"
        return 0
    fi
    if ! command -v rsync >/dev/null 2>&1; then
        echo "==> Go GOROOT bake: rsync not found (needed to stage src/) -- skipping" >&2
        return 1
    fi
    # People get what the fork's repository has, and nothing that lies beside it in the checkout.
    if [[ "$first_start" == ON ]]; then
        local beside
        beside="$(git -C "$GOFORK" status --porcelain --untracked-files=all --ignored -- src lib VERSION go.env)" || return 1
        [[ -z "$beside" ]] || { echo "==> Go GOROOT bake: REFUSED for an image for people: $GOFORK has files that are not its repository's: $(head -5 <<< "$beside" | tr '\n' ' ')" >&2; return 1; }
    fi
    local stage="$BUILD_DIR/go/goroot"
    echo "==> Building Go GOROOT staging (thylacine/arm64, stripped) at $stage"
    rm -rf "$stage"
    mkdir -p "$stage/bin" "$stage/pkg/tool/thylacine_arm64"
    # The `go` command driver.
    ( cd "$GOFORK" && GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 \
        "$go_bin" build -trimpath -ldflags="-s -w" -o "$stage/bin/go" cmd/go ) \
        || { echo "==> Go GOROOT bake: build cmd/go FAILED" >&2; return 1; }
    # gofmt lives at $GOROOT/bin like every real GOROOT (not pkg/tool). Stage 6
    # consumers: nora's format-on-save + the bare `gofmt` at the ut prompt.
    ( cd "$GOFORK" && GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 \
        "$go_bin" build -trimpath -ldflags="-s -w" -o "$stage/bin/gofmt" cmd/gofmt ) \
        || { echo "==> Go GOROOT bake: build cmd/gofmt FAILED" >&2; return 1; }
    # The toolchain commands the driver execs.
    local tool
    for tool in compile link asm pack buildid cover vet; do
        ( cd "$GOFORK" && GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 \
            "$go_bin" build -trimpath -ldflags="-s -w" \
            -o "$stage/pkg/tool/thylacine_arm64/$tool" "cmd/$tool" ) \
            || { echo "==> Go GOROOT bake: build cmd/$tool FAILED" >&2; return 1; }
    done
    # The assembler headers ($GOROOT/pkg/include/{textflag,funcdata,asm_*}.h).
    # Every stdlib .s file `#include`s textflag.h (and many funcdata.h), so the
    # on-device `asm` step of any assembly-bearing package (internal/cpu,
    # runtime, internal/bytealg, sync/atomic, crypto, ...) fails without them --
    # i.e. effectively every real build. Tiny (~40 KB); always stage it.
    # cmd/dist copies them there from src/runtime, and no repository has the copies: the names are
    # the directory's, and the files the repository's.
    local header
    mkdir -p "$stage/pkg/include"
    for header in "$GOFORK"/pkg/include/*; do
        cp "$GOFORK/src/runtime/${header##*/}" "$stage/pkg/include/" \
            || { echo "==> Go GOROOT bake: $header is not one of src/runtime's headers" >&2; return 1; }
    done
    # The stdlib SOURCE (go build compiles a program's imports from here on the
    # device). Deref symlinks; drop *_test.go + testdata + src/cmd (the
    # toolchain source -- needed only to self-host [Stage 7], never to build a
    # user program, whose imports never reach into cmd).
    rsync -aL --exclude='*_test.go' --exclude='testdata/' --exclude='/cmd/' \
        "$GOFORK/src/" "$stage/src/" \
        || { echo "==> Go GOROOT bake: rsync src FAILED" >&2; return 1; }
    # cmd/gofmt + cmd/compile and their cmd-internal/vendor deps -- the #34
    # REAL multi-package on-device build target (gofmt, 91 pkgs, the CHASE W1
    # bar workload) + the CHASE W2 triangulation workload (cmd/compile, the
    # heaviest pure-std real program; docs/CHASE.md section 3). The blanket
    # /cmd/ exclusion above stands; these subtrees are the union of the exact
    # `go list -deps` closures under cmd/ for both. Per-dir rsync + mkdir
    # (macOS openrsync does not honor the -R "/./" relative anchor).
    local gocmd_sub
    for gocmd_sub in cmd/gofmt cmd/compile \
                     cmd/internal/archive cmd/internal/bio cmd/internal/cov \
                     cmd/internal/dwarf cmd/internal/goobj cmd/internal/hash \
                     cmd/internal/obj cmd/internal/objabi cmd/internal/pgo \
                     cmd/internal/src cmd/internal/sys cmd/internal/telemetry \
                     cmd/vendor/golang.org/x/telemetry \
                     cmd/vendor/golang.org/x/sync; do
        mkdir -p "$stage/src/$(dirname "$gocmd_sub")"
        rsync -aL --exclude='*_test.go' --exclude='testdata/' \
            "$GOFORK/src/$gocmd_sub" "$stage/src/$(dirname "$gocmd_sub")/" \
            || { echo "==> Go GOROOT bake: rsync $gocmd_sub FAILED" >&2; return 1; }
    done
    # Go Stage 8d: gopls -- the LSP editing-intelligence server (a Thylacine port
    # of golang.org/x/tools/gopls). It lands at $GOROOT/bin/gopls, in the POOL
    # beside `go`/`gofmt` -- on PATH by construction, disk-backed not ramfs: gopls
    # is a post-login dev tool that REQUIRES the toolchain it ships beside, so its
    # bake is correctly coupled to (and gated by) the GOROOT bake, and its ~24 MiB
    # never bloats the memory-resident initrd. Self-contained (vendored) -> offline
    # (-mod=vendor). STRIPPED (-s -w): gopls reads the TARGET program's types, not
    # its own symbols. Skips cleanly if the gopls fork is absent (the goroot still
    # bakes; /gopls-probe SKIPs) -- so a fresh checkout still builds + boots.
    local gopls_src="${GOPLSFORK:-$HOME/projects/gopls}"
    if [[ -f "$gopls_src/main.go" ]]; then
        echo "==> Building gopls (GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0, fork=$gopls_src)"
        ( cd "$gopls_src" && GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 \
            "$go_bin" build -trimpath -mod=vendor -ldflags="-s -w" -o "$stage/bin/gopls" ./ ) \
            || { echo "==> gopls: go build FAILED" >&2; return 1; }
        echo "==> gopls built: $stage/bin/gopls ($(du -h "$stage/bin/gopls" | cut -f1 | tr -d ' '))"
        ledger "gopls: LSP server cross-compile (GOOS=thylacine, stripped) -> /goroot/bin (Stage 8d)"
    else
        echo "==> gopls: fork source not found at $gopls_src -- skipping (set GOPLSFORK)"
    fi

    # Go Stage 8e-3e: the Ambush debugger + a debuggable target for nora's
    # in-editor `:debug` surface. nora runs POST-pivot, so unlike /ambush-probe
    # (pre-pivot, ramfs) these must be disk-backed at /goroot/bin like gopls --
    # dev tools on the login PATH, coupled to the toolchain. Built HERE (not
    # copied from build_ambush) so the bake is self-contained + ordered before
    # populate_stratum_pool; the ramfs copy (build_ambush) still ships for the
    # pre-pivot /ambush-probe. ambush is STRIPPED (it reads the TARGET's debug
    # info, not its own); ambush-child keeps its DWARF (it IS the debuggee). Each
    # skips cleanly if its source is absent (nora's :debug reports "not
    # installed").
    local ambush_src="${AMBUSHFORK:-$HOME/projects/ambush}"
    if [[ -d "$ambush_src/cmd/dlv" ]]; then
        ambush_fork_check "$ambush_src" || return 1
        echo "==> Building Ambush for /goroot/bin (GOOS=thylacine, stripped, fork=$ambush_src)"
        ( cd "$ambush_src" && GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 \
            "$go_bin" build -trimpath -mod=vendor -ldflags="-s -w" -o "$stage/bin/ambush" ./cmd/dlv ) \
            || { echo "==> Ambush /goroot bake FAILED" >&2; return 1; }
        echo "==> Ambush (/goroot) built: $stage/bin/ambush ($(du -h "$stage/bin/ambush" | cut -f1 | tr -d ' '))"
        ledger "ambush: Delve port -> /goroot/bin (Stage 8e-3e nora :debug)"
        if [[ "$first_start" != ON && -d "$REPO_ROOT/usr/ambush-child" ]]; then
            echo "==> Building ambush-child (debuggee, unstripped) for /goroot/bin"
            ( cd "$REPO_ROOT/usr/ambush-child" && GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 \
                "$go_bin" build -trimpath -o "$stage/bin/ambush-child" . ) \
                || { echo "==> ambush-child /goroot bake FAILED" >&2; return 1; }
            echo "==> ambush-child (/goroot) built: $stage/bin/ambush-child"
        fi
    else
        echo "==> Ambush: fork source not found at $ambush_src -- skipping /goroot bake"
    fi

    # A friendly demo program for exploring nora's Go debugger + IDE features
    # (the dashboard tiles + the cross-boundary "-- kernel --" stack + variable
    # inspection). Unstripped so :debug can break by function + read locals; the
    # SOURCE is baked beside it (/goroot/demo) so `nora /goroot/demo/nora-demo.go`
    # opens it. Independent of the Ambush fork -- needs only the Go toolchain, so
    # the source stays openable even where the debugger is absent.
    if [[ -d "$REPO_ROOT/usr/nora-demo" ]]; then
        echo "==> Building nora-demo (debug demo, unstripped) for /goroot/bin"
        ( cd "$REPO_ROOT/usr/nora-demo" && GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 \
            "$go_bin" build -trimpath -o "$stage/bin/nora-demo" . ) \
            || { echo "==> nora-demo /goroot bake FAILED" >&2; return 1; }
        mkdir -p "$stage/demo"
        # Bake go.mod beside the source so /goroot/demo is a real module -> gopls
        # gives the demo full diagnostics/hover/go-to-def when it is opened.
        cp "$REPO_ROOT/usr/nora-demo/go.mod" "$REPO_ROOT/usr/nora-demo/nora-demo.go" "$stage/demo/"
        echo "==> nora-demo (/goroot) built: $stage/bin/nora-demo + source /goroot/demo/nora-demo.go"
        ledger "nora-demo: Go debug demo (unstripped) + source -> /goroot/bin + /goroot/demo (nora :debug demo)"
    fi

    # GOROOT metadata the toolchain reads (version string, go.env, timezone db).
    cp "$GOFORK/VERSION" "$GOFORK/go.env" "$stage/" 2>/dev/null || true
    [[ -d "$GOFORK/lib" ]] && cp -RL "$GOFORK/lib" "$stage/" 2>/dev/null
    echo "==> Go GOROOT staged: $(du -sh "$stage" | cut -f1) ($(find "$stage" -type f | wc -l | tr -d ' ') files)"
    ledger "Go GOROOT: cross-built toolchain + trimmed stdlib src staged at $stage (Stage 6 default-on)"

    # Stage 4c: warm a GOCACHE for the on-device probe's stdlib deps + stage the
    # probe source. The correct production design (not a timeout hack): real Go
    # delivers a snappy edit->build->run loop via the build cache -- a from-cold
    # stdlib compile is always slow, even on Linux. Exactly the probe's stdlib set
    # is compiled INTO the cache, by the packages' names: no main of the host's is
    # cached (it would name this machine's paths), so the on-device `go build` of the
    # probe cold-compiles only the user package + links (a GENUINE device
    # compile+link), with every stdlib dep a cache HIT. Portability is exact: Go's
    # build-cache action IDs key on (target arm64/thylacine + tool version + source
    # + flags), and the tool IDs are VERSION-ONLY (`compile version go1.25.3`, no
    # per-binary hash -- verified), so a cache warmed by the darwin-cross compiler
    # is hit byte-for-byte by the thylacine-native compiler on-device. The cache is
    # content-keyed + relocatable. GO111MODULE=off (GOPATH/script mode) matches the
    # device build exactly + avoids any module resolution walking the pool over 9P.
    local gocache="$BUILD_DIR/go/gocache"
    local go4c="$BUILD_DIR/go/go4c"
    rm -rf "$gocache" "$go4c"
    [[ "$first_start" != ON ]] || return 0    # a person's own cache is in the home
    mkdir -p "$gocache" "$go4c"
    # The probe source (baked; never built on the host, so its main stays COLD on
    # the device -> the device's compile+link actually run). Its imports are the
    # packages compiled below, so all stdlib deps are warm. No -trimpath there: a
    # package's place in the cache follows from the flags, and the device has none.
    cat > "$go4c/hello.go" <<'GO4CEOF'
package main

import (
	"fmt"
	"os"
	"sort"
	"strings"
)

func main() {
	xs := []int{5, 3, 8, 1, 9, 2, 7, 4, 6, 0}
	sort.Ints(xs)
	parts := make([]string, len(xs))
	for i, v := range xs {
		parts[i] = fmt.Sprintf("%d", v)
	}
	fmt.Fprintf(os.Stdout, "go-4c on-device build OK: %s\n", strings.Join(parts, ","))
}
GO4CEOF
    ( cd "$go4c" && GOOS=thylacine GOARCH=arm64 CGO_ENABLED=0 GO111MODULE=off \
        GOCACHE="$gocache" GOPATH="$BUILD_DIR/go/gopath" \
        GOPROXY=off GOTELEMETRY=off GOENV=off \
        "$go_bin" build fmt os sort strings ) \
        || { echo "==> Go 4c: warming the cache FAILED" >&2; return 1; }
    echo "==> Go 4c: GOCACHE warmed ($(du -sh "$gocache" | cut -f1)); probe source staged at $go4c"
    ledger "Go 4c: seed-warmed GOCACHE + probe source staged (Stage 4c; baked at /go-cache + /go4c)"
}

# A-5c-c: emit the host-baked system recovery phrase as a C header BEFORE the
# userspace build, so joey #includes it for the live RECOVER(system) boot E2E.
# corvus-mint derives the phrase from CORVUS_SYSTEM_RECOVERY_SEED (or its
# default) -- the SAME seed the pool-stage bake uses for system-recovery-wrap,
# so the header phrase opens the baked wrap by construction. Pure derivation (no
# pool/keypair), so it can run here, before the pool bake. Best-effort: a build
# failure is fatal (it would silently drop the E2E), but cargo is required for
# the Rust workspace anyway.
emit_corvus_recovery_header() {
    local cm_manifest="$REPO_ROOT/tools/corvus-mint/Cargo.toml"
    local cm_bin="$REPO_ROOT/tools/corvus-mint/target/release/corvus-mint"
    echo "==> Generating system recovery phrase header (corvus-mint emit-phrase)"
    # Subshell-cd to the repo root: cargo discovers .cargo/config from the CWD,
    # not the manifest path, so a build.sh invoked from usr/ would silently pin
    # usr/.cargo/config.toml's bare-metal target onto this HOST tool (getrandom
    # then fails E0463 "can't find crate for std").
    ( cd "$REPO_ROOT" && cargo build --manifest-path "$cm_manifest" --release $verbose ) \
        || { echo "==> corvus-mint BUILD FAILED (recovery header)" >&2; exit 1; }
    mkdir -p "$GEN_DIR"
    "$cm_bin" emit-phrase "$CORVUS_RECOVERY_HEADER" \
        || { echo "==> corvus-mint emit-phrase FAILED" >&2; exit 1; }
    ledger "system recovery phrase header: GENERATED ($CORVUS_RECOVERY_HEADER; seed=${CORVUS_SYSTEM_RECOVERY_SEED:-corvus-mint default})"
}

# The userspace Rust workspace (cargo), and the TEST_LEVERS strip and its two
# checks. Its own function so tools/test-test-levers.py can drive it against a
# stub cargo.
build_userspace_rust() {
    echo "==> Building userspace Rust (target=$USR_RS_TARGET, dir=$USR_RS_BUILD)"
    python3 "$REPO_ROOT/tools/patch-crates.py" || return 1
    # TEST_LEVERS=n (BUILD-CONFIG-DESIGN.md 4.2): the workspace build
    # leaves out the lever crates, which take test-mode by default, and
    # one stripped invocation builds them without it. Leaving them out
    # matters for the crates that stay: resolver 2 unifies a shared
    # dependency's features across one invocation, so building lictor
    # (or tapestryd, whose test-mode turns lictor's on) with its defaults
    # would hand corvus and caps-probe a test-mode lictor library that no
    # by-content check of theirs can see.
    local levers lb
    levers=$(test_levers_resolved) || return 1
    local ws_sel=() strip_sel=() hi_features=()
    local strip_features=tapestryd/guest,halcyond/guest,lictor/backend
    if (( levers == 0 )); then
        ws_sel=(--workspace)
        for lb in "${TEST_LEVER_BINS[@]}"; do ws_sel+=(--exclude "$lb"); strip_sel+=(-p "$lb"); done
    fi
    case "${THYLACINE_INTERACTION_QUALIFICATION:-0}" in
        0) ;;
        1) if (( levers == 1 )); then hi_features=(--features halcyond/interaction-qualification)
           else strip_features+=,halcyond/interaction-qualification; fi
           echo "==> Halcyon interaction qualification ENABLED (not a release default)" ;;
        *) echo "THYLACINE_INTERACTION_QUALIFICATION must be 0 or 1" >&2; return 1 ;;
    esac
    case "${THYLACINE_READINESS_QUALIFICATION:-0}" in
        0) ;;
        1) if (( levers == 0 )); then
               echo "THYLACINE_READINESS_QUALIFICATION=1 cannot combine with THYLACINE_TEST_LEVERS=0: the readiness probe puts libthyla-rs's test hooks in every binary" >&2
               return 1
           fi
           hi_features+=(--features kaua-term-probe/readiness-qualification)
           echo "==> Native readiness qualification probe ENABLED (libthyla-rs test hooks in every binary; not a release default)" ;;
        *) echo "THYLACINE_READINESS_QUALIFICATION must be 0 or 1" >&2; return 1 ;;
    esac
    # Cargo's own resolver says which crates get test-mode, both ways: none
    # in either stripped invocation, and in the default build every lever
    # crate -- including lictor when it is NOT selected, so the check is
    # shown to see a test-mode that reaches a crate only through another
    # one's features (tapestryd's turns lictor's on), which is how a
    # workspace build would hand corvus and caps-probe a test-mode lictor.
    local tm_pkgs
    tm_pkgs=" $(test_mode_packages ${ws_sel[@]+"${ws_sel[@]}"} ${hi_features[@]+"${hi_features[@]}"})" || return 1
    if (( levers == 0 )); then
        tm_pkgs+="$(test_mode_packages "${strip_sel[@]}" --no-default-features --features "$strip_features")" || return 1
        if [[ -n "${tm_pkgs// /}" ]]; then
            echo "TEST_LEVERS=n: cargo resolves test-mode on for:$tm_pkgs" >&2; return 1
        fi
    else
        for lb in "${TEST_LEVER_BINS[@]}"; do
            if [[ "$tm_pkgs " != *" $lb "* ]]; then
                echo "TEST_LEVERS=y: cargo does not resolve test-mode on for $lb (got:$tm_pkgs) -- the TEST_LEVERS=n check would prove nothing" >&2; return 1
            fi
        done
        tm_pkgs=" $(test_mode_packages --workspace --exclude lictor ${hi_features[@]+"${hi_features[@]}"})" || return 1
        if [[ "$tm_pkgs " != *" lictor "* ]]; then
            echo "TEST_LEVERS=y: cargo does not resolve test-mode on for lictor as a dependency (got:$tm_pkgs) -- the TEST_LEVERS=n check would not see it reach corvus or caps-probe" >&2; return 1
        fi
    fi
    ( cd "$REPO_ROOT/usr" && cargo build --config "$(rust_source_names "$USR_RS_TARGET")" --release $verbose ${ws_sel[@]+"${ws_sel[@]}"} ${hi_features[@]+"${hi_features[@]}"} ) || return 1
    if (( levers == 0 )); then
        echo "==> Stripping the test levers (TEST_LEVERS=n): ${TEST_LEVER_BINS[*]} without test-mode"
        ( cd "$REPO_ROOT/usr" && cargo build --config "$(rust_source_names "$USR_RS_TARGET")" --release $verbose "${strip_sel[@]}" \
              --no-default-features --features "$strip_features" ) || return 1
    fi
    test_levers_verdict "$USR_RS_BUILD/$USR_RS_TARGET/release" "built" 1 || return 1
    if (( levers == 1 )); then
        ledger "test levers: COMPILED IN (TEST_LEVERS=y; ${TEST_LEVER_BINS[*]} each carry '$TEST_LEVER_LINE'; cargo resolves test-mode on for each)"
    else
        ledger "test levers: STRIPPED (TEST_LEVERS=n; none of ${TEST_LEVER_BINS[*]} carries '$TEST_LEVER_LINE'; cargo resolves test-mode on for no crate)"
    fi
    echo "==> Userspace Rust built under $USR_RS_BUILD"
    ls -la "$USR_RS_BUILD/$USR_RS_TARGET/release/hello-rs" 2>/dev/null || true
}

build_userspace() {
    # A-5c-c: the generated recovery-phrase header must exist before joey compiles.
    [[ "$first_start" == ON ]] || emit_corvus_recovery_header
    # C side — CMake.
    echo "==> Building userspace C (dir=$USR_BUILD, boot_probes=$boot_probes)"
    cmake -S "$REPO_ROOT/usr" -B "$USR_BUILD" \
        -DCMAKE_TOOLCHAIN_FILE="$USR_TOOLCHAIN_FILE" \
        -DCMAKE_BUILD_TYPE="$build_type" \
        -DTHYLA_GENERATED_DIR="$GEN_DIR" \
        -DTHYLA_BOOT_PROBES="$boot_probes" \
        -DTHYLA_DEV_ACCOUNTS="$dev_accounts" \
        ${extra_cmake_args[@]+"${extra_cmake_args[@]}"}
    cmake --build "$USR_BUILD" $verbose
    echo "==> Userspace C built under $USR_BUILD"
    ledger "userspace: BUILT (native libt C binaries + the Rust workspace below; boot_probes=$boot_probes)"
    ls -la "$USR_BUILD/hello/hello" 2>/dev/null || true

    # Rust side — cargo. Optional: if rustup hasn't installed the
    # aarch64-unknown-none target, skip with a notice rather than
    # erroring. Native Thylacine binaries still ship via the C path;
    # Rust binaries (hello-rs, future driver crates) need the target.
    # Captured before it is matched: under pipefail a `| grep -q` that exits on
    # its match can break rustup's next write (Rust panics on EPIPE), and the
    # failed pipeline would read as "not installed" and skip the Rust build.
    local rs_targets
    rs_targets=$(rustup target list --installed 2>/dev/null || true)
    if grep -q "^$USR_RS_TARGET$" <<<"$rs_targets"; then
        build_userspace_rust
    else
        echo "==> Skipping userspace Rust: rustup target $USR_RS_TARGET not installed."
        echo "    Install via: rustup target add $USR_RS_TARGET"
    fi
}

# VIVARIUM V-7: stage the container bundles (docs/VIVARIUM.md section 7.2) for
# populate_stratum_pool to `put` at /vivarium. The PROBE bundle (the V-7 boot
# gate's fixture: rootfs = the native viv-probe + a marker + the recipe's
# mount anchors, manifest = run it) is synthetic and always staged when
# viv-probe built -- no network, no external input, so the default build stays
# hermetic. The ALPINE bundle stages only when a minirootfs tarball is
# available (THYLACINE_ALPINE_TARBALL=<path>, or dropped into build/cache/);
# its consumer is the ARC gate ("an Alpine shell runs" -- needs V-1b + V-2),
# so absence is a loud skip, never a build failure.
stage_viv_bundles() {
    local probe_bin="$USR_RS_BUILD/$USR_RS_TARGET/release/viv-probe"
    local vstage="$BUILD_DIR/vivarium"
    rm -rf "$vstage" "${BUILD_DIR:?}/shcompat"    # the shim's link leads into the first
    if [[ ! -f "$probe_bin" ]]; then
        echo "==> viv bundles: viv-probe not built -- skipping the stage" >&2
        return 0
    fi
    local pb="$vstage/probe" leaf
    mkdir -p "$pb/rootfs/bin" "$pb/rootfs/etc" "$pb/rootfs/proc" "$pb/rootfs/sys" \
             "$pb/rootfs/dev" "$pb/rootfs/net" "$pb/rootfs/env"
    cp "$probe_bin" "$pb/rootfs/bin/viv-probe"
    chmod 0755 "$pb/rootfs/bin/viv-probe"
    echo "thylacine-vivarium-probe-bundle" > "$pb/rootfs/etc/viv-marker"
    # Mount ANCHORS for the /dev leaves + /dev/tty: plain empty files the
    # recipe binds the devdev leaves over (a mount needs an existing mount
    # point to key on; the proc/sys/net/env anchor DIRS above likewise).
    for leaf in null zero full random urandom tty; do
        : > "$pb/rootfs/dev/$leaf"
        chmod 0666 "$pb/rootfs/dev/$leaf"
    done
    # The gate manifest. VIV_EXPECT_UID = PRINCIPAL_SYSTEM (0xFFFFFFFE): the
    # boot gate's invoker is joey, and the probe compares getuid() against the
    # value -- the expectation travels with the bundle (the gate's fixture),
    # so viv itself adds no state to the container.
    cat > "$pb/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": true },
    "process": {
        "args": ["/bin/viv-probe"],
        "env": ["VIV_EXPECT_UID=4294967294"],
        "cwd": "/"
    },
    "annotations": {}
}
VIVEOF
    echo "==> viv bundles: probe bundle staged at $pb"

    # The V-1b phenotype bundle. Same recipe shape as the probe bundle, but its
    # manifest DECLARES `org.thylacine.phenotype: linux` -- the only thing in
    # the system that can set PHENO_LINUX (VIVARIUM section 12.1 rule 1). Its
    # entrypoint then speaks raw Linux syscall numbers and nothing else, so a
    # clean exit proves the whole chain: manifest -> viv -> the spawn
    # declaration -> the kernel's syscall-entry branch -> the translated call.
    local pheno_bin="$USR_RS_BUILD/$USR_RS_TARGET/release/viv-pheno-probe"
    if [[ -f "$pheno_bin" ]]; then
        local hb="$vstage/pheno"
        mkdir -p "$hb/rootfs/bin" "$hb/rootfs/proc" "$hb/rootfs/sys" \
                 "$hb/rootfs/dev" "$hb/rootfs/net" "$hb/rootfs/env"
        cp "$pheno_bin" "$hb/rootfs/bin/viv-pheno-probe"
        chmod 0755 "$hb/rootfs/bin/viv-pheno-probe"
        # An empty writable file the probe fills through Linux write(64) and
        # then reads back: a write proven by its return value proves only the
        # renumber; proven by the bytes coming back it proves the data path.
        # The bundle supplies it, so that the leg proves the write and not whether this
        # principal may create in the root.
        : > "$hb/rootfs/pheno-scratch"
        chmod 0666 "$hb/rootfs/pheno-scratch"
        # L369, L370: files that may run and are no image.
        printf 'echo hi\n' > "$hb/rootfs/pheno-notelf"
        : > "$hb/rootfs/pheno-empty"
        chmod 0755 "$hb/rootfs/pheno-notelf" "$hb/rootfs/pheno-empty"
        # L373: a program that is fine, and whose interpreter is one of those.
        elf_with_interp "$hb/rootfs/pheno-badinterp" /pheno-notelf
        # L374: an image I-12 refuses, which is no reason to run it as a script.
        elf_wx "$hb/rootfs/pheno-wx"
        for leaf in null zero full random urandom tty; do
            : > "$hb/rootfs/dev/$leaf"
            chmod 0666 "$hb/rootfs/dev/$leaf"
        done
        cat > "$hb/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": false },
    "process": {
        "args": ["/bin/viv-pheno-probe", "linux"],
        "env": [],
        "cwd": "/"
    },
    "annotations": {
        "org.thylacine.phenotype": "linux",
        "org.thylacine.sigpipe-selftest": "yes",
        "org.thylacine.net": "granted"
    }
}
VIVEOF
        echo "==> viv bundles: pheno bundle staged at $hb"
        # Its twin without the grant of /net: for a machine that has no network, where
        # what needs no socket is still to be seen. A copy, for a container writes in its rootfs.
        cp -Rp "$hb" "$hb-offline"
        cat > "$hb-offline/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": false },
    "process": {
        "args": ["/bin/viv-pheno-probe", "linux-offline"],
        "env": [],
        "cwd": "/"
    },
    "annotations": {
        "org.thylacine.phenotype": "linux",
        "org.thylacine.sigpipe-selftest": "yes"
    }
}
VIVEOF
        echo "==> viv bundles: pheno-offline bundle staged at $hb-offline"
    else
        echo "==> viv bundles: viv-pheno-probe not built -- pheno bundle skipped" >&2
    fi

    # The ARC gate bundle (LINEAGE L-6c): a real Alpine rootfs whose /bin/sh is
    # Alpine's OWN busybox, running a script that exercises fork + execve +
    # wait4 through the shell.
    #
    # TWO external inputs, both optional, both auto-discovered in build/cache/:
    #
    #   alpine-minirootfs-*-aarch64.tar.gz   the rootfs
    #   busybox-static-*.apk                 the SHELL
    #
    # The second is not a convenience. MEASURED 2026-08-03: the minirootfs
    # contains exactly two ELF binaries (bin/busybox, sbin/apk) and BOTH are
    # ET_DYN PIE linked against /lib/ld-musl-aarch64.so.1 -- there is not one
    # statically-linked file in the image.
    #
    # FULLY CLEARED as of DISTRO D-4 (2026-08-10). elf.c accepted neither
    # ET_DYN nor PT_DYNAMIC when this was written; D-2 accepted both, and D-4
    # made PT_INTERP dispatch to the interpreter instead of refusing -- so the
    # stock dynamic busybox in this tarball IS runnable now, and the D4 legs in
    # the gate script below prove it on a stock dynamic getconf named without
    # its interpreter.
    #
    # busybox-static NEVERTHELESS STAYS the /bin/sh here, deliberately, and the
    # reason is now blast radius rather than capability: /bin/sh is what every
    # L6C-* leg runs through, so flipping it to the dynamic binary would make
    # the entire leg list depend on D-4 and turn any D-4 hiccup into "the shell
    # did not run" with no first-missing signal. Task #145 is closed by D-4.
    #
    # AND D-5 DID NOT FLIP IT. The flip was this comment's plan; D-5 measured the
    # trade and rejected it, staging a SECOND bundle (/vivarium/alpine-stock,
    # below) from the same tarball instead. Keeping the two apart is what buys
    # the discrimination: a red stock gate beside a green L6C-A..I isolates the
    # fault to the stock-dynamic path, where one flipped bundle would only have
    # said "the shell did not run". The cost is a second 8.1 MiB pool copy.
    #
    # /bin/sh is also a SYMLINK to /bin/busybox in the stock image. D-1 made
    # the resolver follow symlinks (task #146), but the static binary is still
    # installed at BOTH paths as a real file: what /bin/sh must point AT here
    # is the substitute, not the stock PIE the link names.
    local tarball="${THYLACINE_ALPINE_TARBALL:-}"
    if [[ -z "$tarball" ]]; then
        tarball="$(ls "$REPO_ROOT/build/cache"/alpine-minirootfs-*-aarch64.tar.gz 2>/dev/null | head -1 || true)"
    fi
    local bbapk="${THYLACINE_BUSYBOX_STATIC_APK:-}"
    if [[ -z "$bbapk" ]]; then
        bbapk="$(ls "$REPO_ROOT/build/cache"/busybox-static-*.apk 2>/dev/null | head -1 || true)"
    fi
    if [[ "${THYLACINE_BAKE_ALPINE:-1}" != "1" ]]; then
        echo "==> viv bundles: the Alpine bundles are switched off (CHUNK_ALPINE)"
        tarball= bbapk=
    fi

    # DISTRO D-5: both external inputs are sha256-PINNED.
    #
    # Discovery stays a GLOB on purpose. Pinning the filename instead would turn
    # a wrong-version drop into "no tarball found" -- a silent hermetic skip of
    # the arc gate, which is the failure mode this project keeps re-learning. A
    # glob plus a hash check gives the three outcomes we actually want: absent is
    # a skip (the default build stays hermetic), present-and-matching proceeds,
    # and present-but-different is a LOUD build failure.
    #
    # A mismatch has to be fatal because every expected value downstream was
    # derived from these exact bytes -- the D2/D3/D4 legs' output strings, and
    # D-5's in-guest VERSION_ID assertion. A different image would quietly move
    # what "PASS" means. To adopt one, change the pin here AND the stock bundle's
    # VERSION_ID leg below, together, in one reviewable edit.
    local alpine_sha="f31202c4070c4ef7de9e157e1bd01cb4da3a2150035d74ea5372c5e86f1efac1"
    local bbapk_sha="6fd7ea97062beb51fa785ba858f823e1dfe4daf6bfa91ff4d5359b1061988c69"
    local got_sha
    if [[ -n "$tarball" && -f "$tarball" ]]; then
        got_sha="$(shasum -a 256 "$tarball" | awk '{print $1}')"
        if [[ "$got_sha" != "$alpine_sha" ]]; then
            echo "==> viv bundles: Alpine minirootfs sha256 MISMATCH -- refusing to stage" >&2
            echo "      file     $tarball" >&2
            echo "      got      $got_sha" >&2
            echo "      expected $alpine_sha (alpine-minirootfs-3.21.0-aarch64)" >&2
            echo "    The gate legs' expected output was measured against the pinned image;" >&2
            echo "    update the pin in tools/build.sh AND the stock bundle's VERSION_ID leg." >&2
            exit 1
        fi
    fi
    if [[ -n "$bbapk" && -f "$bbapk" ]]; then
        got_sha="$(shasum -a 256 "$bbapk" | awk '{print $1}')"
        if [[ "$got_sha" != "$bbapk_sha" ]]; then
            echo "==> viv bundles: busybox-static apk sha256 MISMATCH -- refusing to stage" >&2
            echo "      file     $bbapk" >&2
            echo "      got      $got_sha" >&2
            echo "      expected $bbapk_sha (busybox-static-1.37.0-r14)" >&2
            exit 1
        fi
    fi
    if [[ -n "$tarball" && -f "$tarball" ]]; then
        local ab="$vstage/alpine"
        mkdir -p "$ab/rootfs"
        if tar -xzf "$tarball" -C "$ab/rootfs" 2>/dev/null; then
            mkdir -p "$ab/rootfs/proc" "$ab/rootfs/sys" "$ab/rootfs/dev" \
                     "$ab/rootfs/net" "$ab/rootfs/env"
            for leaf in null zero full random urandom tty; do
                : > "$ab/rootfs/dev/$leaf"
                chmod 0666 "$ab/rootfs/dev/$leaf"
            done
            local bb_ok=0
            if [[ -n "$bbapk" && -f "$bbapk" ]]; then
                local bbx="$vstage/.bbx"
                rm -rf "$bbx"; mkdir -p "$bbx"
                # An .apk is a gzip'd tar; the payload member is bin/busybox.static.
                if tar -xzf "$bbapk" -C "$bbx" 2>/dev/null && \
                   [[ -f "$bbx/bin/busybox.static" ]]; then
                    rm -f "$ab/rootfs/bin/sh" "$ab/rootfs/bin/busybox"
                    cp "$bbx/bin/busybox.static" "$ab/rootfs/bin/busybox"
                    cp "$bbx/bin/busybox.static" "$ab/rootfs/bin/sh"
                    chmod 0755 "$ab/rootfs/bin/busybox" "$ab/rootfs/bin/sh"
                    bb_ok=1
                fi
                rm -rf "$bbx"
            fi
            # The gate script. Every leg prints its own marker, so a failure
            # names the exact mechanism rather than "the shell did not run".
            # ABSOLUTE paths throughout: envp[0] is always NULL (#140), so the
            # container has no PATH and a bare command name cannot resolve --
            # which keeps this a test of fork/exec/wait rather than of $PATH.
            mkdir -p "$ab/rootfs/gate"
            cat > "$ab/rootfs/gate/run.sh" <<'GATEEOF'
echo L6C-A-shell-runs
/bin/busybox echo L6C-B-external-exec
/bin/busybox true  && echo L6C-C-status-zero
/bin/busybox false || echo L6C-D-status-nonzero
/bin/busybox echo pipe-in | /bin/busybox cat && echo L6C-E-pipeline
sub=$(/bin/busybox echo captured); [ "$sub" = captured ] && echo L6C-F-substitution
i=0; for w in a b c; do i=$(/bin/busybox expr $i + 1); done; [ "$i" = 3 ] && echo L6C-G-loop
/bin/busybox sh -c '/bin/busybox echo nested' && echo L6C-H-nested-shell
err=$( { /bin/busybox yes 2>&3 | /bin/busybox head -n 1 >&3; } 3>&1 ); [ "$err" = y ] && echo L6C-J-sigpipe-kills-silently
err2=$( { { trap "" PIPE; i=0; while [ $i -lt 4000 ]; do echo yyyyyyyyyyyyyyyy || break; i=$((i+1)); done; } 2>&3 | /bin/busybox head -n 1 >&3; } 3>&1 ); case "$err2" in *"write error"*) echo L6C-K-sigign-epipe-message ;; esac
echo L6C-K-RAW:$err2
err3=$( { { i=0; while [ $i -lt 4000 ]; do echo yyyyyyyyyyyyyyyy || break; i=$((i+1)); done; } 2>&3 | /bin/busybox head -n 1 >&3; } 3>&1 ); [ "$err3" = yyyyyyyyyyyyyyyy ] && echo L6C-L-dfl-writer-killed-silently
/bin/busybox false; echo L6C-I-exitcode=$?
echo D2-LDSO-BEGIN
/lib/ld-musl-aarch64.so.1 2>&1
echo D2-LDSO-END-rc=$?
ldso_out=$(/lib/ld-musl-aarch64.so.1 2>&1)
case "$ldso_out" in *"Dynamic Program Loader"*) echo D2-A-stock-ldso-usage ;; esac
case "$ldso_out" in *"musl libc (aarch64)"*) echo D2-B-stock-ldso-arch ;; esac
echo D3-GETCONF-BEGIN
/lib/ld-musl-aarch64.so.1 /usr/bin/getconf PAGESIZE 2>&1
echo D3-GETCONF-END-rc=$?
d3_out=$(/lib/ld-musl-aarch64.so.1 /usr/bin/getconf PAGESIZE 2>&1); d3_rc=$?
[ "$d3_rc" = 0 ] && [ "$d3_out" = 4096 ] && echo D3-A-getconf-pagesize-4096
echo D4-BYNAME-BEGIN
/usr/bin/getconf PAGESIZE 2>&1
echo D4-BYNAME-END-rc=$?
d4_out=$(/usr/bin/getconf PAGESIZE 2>&1); d4_rc=$?
[ "$d4_rc" = 0 ] && [ "$d4_out" = 4096 ] && echo D4-A-byname-getconf-4096
d4b=$(/usr/bin/getconf 2>&1)
echo D4-USAGE-RAW:$d4b
case "$d4b" in "Usage: /usr/bin/getconf system_var"*) echo D4-B-argv0-is-the-program ;; esac
echo L6C-DONE
# #213 regression -- emitted AFTER L6C-DONE, on purpose, and asserted by joey on
# the BYTE COUNT rather than a marker. joey's acc buffer is 2048 bytes, so
# nothing past it is reachable to a marker check; the only honest assertion is
# the counter. 16*8*8 = 1024 per $L, five of them = 5120 bytes, comfortably past
# the 4096-byte pipe ring. Under a reap-before-drain joey the container blocks
# in write() here on a full ring while joey waits for it to exit, and the boot
# hangs -- which is the defect's true symptom. It lives in THIS bundle and not
# the stock one for two reasons: this bundle is OURS (a mechanism gate, which is
# what a pipe-drain regression is), and the stock bundle drives its script
# through `sh -c`, whose whole string viv bounds at PATH_MAX=512 -- measured, it
# had 81 bytes of headroom and this needs more. A script FILE has no such cap.
L=0123456789abcdef
L=$L$L$L$L$L$L$L$L
L=$L$L$L$L$L$L$L$L
echo $L$L$L$L$L
GATEEOF
            chmod 0644 "$ab/rootfs/gate/run.sh"
            cat > "$ab/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": true },
    "process": {
        "args": ["/bin/sh", "/gate/run.sh"],
        "env": [],
        "cwd": "/"
    },
    "annotations": {
        "org.thylacine.phenotype": "linux"
    }
}
VIVEOF
            if [[ "$bb_ok" == 1 ]]; then
                echo "==> viv bundles: Alpine bundle staged from $tarball (/bin/sh <- $(basename "$bbapk"))"
                # The INTERACTIVE twin: the same rootfs, no gate script, args
                # ["/bin/sh", "-i"] -- for expect scenarios that drive a
                # phenotype ash at its prompt from a session shell
                # (tools/interactive/viv-run.exp: the interactive `viv run`
                # path no boot gate runs, and the R5-F9 experiment). A COPY of
                # the rootfs, not a symlink: viv requires root.path == "rootfs"
                # literally, and the pool put's symlink handling is not
                # something a fixture should be the first test of (~4 MB).
                local ib="$vstage/alpine-ash"
                rm -rf "$ib"; mkdir -p "$ib"
                cp -R "$ab/rootfs" "$ib/rootfs"
                rm -rf "$ib/rootfs/gate"
                cat > "$ib/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": true },
    "process": {
        "args": ["/bin/sh", "-i"],
        "env": [],
        "cwd": "/"
    },
    "annotations": {
        "org.thylacine.phenotype": "linux"
    }
}
VIVEOF
                echo "==> viv bundles: Alpine INTERACTIVE twin staged at $ib (args /bin/sh -i -- ioctl is unserved, so isatty() is false and ash needs the flag to be interactive)"

                # X-2 (AUX-ROADMAP Stream 0): the /viv/abin PRODUCTION busybox
                # tree -- the applet twin of the viv-bin git tree, staged as a
                # PLAIN pool tree for joey to bind at /viv/abin with
                # MPHENO_LINUX. Puts `tar`, `gzip`, `find`, `sed` and ~80 more
                # on ut's PATH, running under the Linux phenotype BY LOCATION,
                # usable anywhere in the Thylacine namespace rather than only
                # inside a container rootfs.
                #
                # THE WHOLE POINT IS THAT THESE LINKS ARE **RELATIVE**. Alpine
                # ships its applets as absolute `-> /bin/busybox`, and `stalk`
                # re-anchors an absolute target at the CALLER's own root
                # (kernel/stalk.c:383 -- I-28 working as designed, and exactly
                # why they resolve inside a chroot'd container and dangle
                # outside one). `-> busybox` resolves relative to the containing
                # directory, so the same tree works from both sides. This is why
                # the tree is BUILT here rather than copied from the rootfs.
                #
                # Deliberately NOT a mutation of $ab/rootfs: alpine-stock is a
                # sha256-pinned image behind a boot-fatal DISTRO gate (D-5), and
                # a fixture that a gate asserts is stock must stay stock.
                if [[ "$bb_ok" == 1 ]]; then
                    local vabin="$vstage/viv-abin"
                    rm -rf "$vabin"; mkdir -p "$vabin"
                    cp "$ab/rootfs/bin/busybox" "$vabin/busybox"
                    chmod 0755 "$vabin/busybox"
                    # The applet roster comes from what Alpine itself installed
                    # -- every name in the stock tree that points at busybox --
                    # so the set tracks the pinned image instead of a hand list
                    # here that would rot the first time the pin moves.
                    local abin_n=0 appdir app appname apptgt
                    for appdir in bin sbin usr/bin usr/sbin; do
                        [[ -d "$ab/rootfs/$appdir" ]] || continue
                        for app in "$ab/rootfs/$appdir"/*; do
                            [[ -L "$app" ]] || continue
                            apptgt="$(readlink "$app")"
                            [[ "$(basename "$apptgt")" == busybox ]] || continue
                            appname="$(basename "$app")"
                            [[ -e "$vabin/$appname" ]] && continue
                            ln -s busybox "$vabin/$appname"
                            abin_n=$((abin_n + 1))
                        done
                    done
                    # `sh` is a real copy in the stock tree (not a link), so the
                    # roster above misses it; it is the one name most worth
                    # having, so add it explicitly as a relative link too.
                    [[ -e "$vabin/sh" ]] || { ln -s busybox "$vabin/sh"; abin_n=$((abin_n + 1)); }
                    if [[ "$abin_n" -lt 20 ]]; then
                        echo "==> viv bundles: /viv/abin roster is only $abin_n applets -- the stock tree's layout changed; refusing to stage a crippled tree" >&2
                        exit 1
                    fi
                    echo "==> viv bundles: /viv-abin production busybox tree staged at $vabin ($abin_n applets as RELATIVE links -> busybox, so they resolve from outside a container too; joey binds it at /viv/abin MPHENO_LINUX)"

                    # UM-6 (X-11): the /bin/sh compat shim. A DEDICATED pool dir
                    # holding one ABSOLUTE symlink `sh -> /viv/abin/sh`. joey
                    # grafts it MAFTER onto the devramfs /bin (making /bin a
                    # union), so execve("/bin/sh") misses devramfs (no native sh)
                    # and hits this symlink; Design D re-anchors the absolute
                    # target at the caller's root and the walk crosses /viv/abin's
                    # MPHENO_LINUX mount -> busybox ash, LINUX. This unblocks
                    # git's local transports (file:// / --no-local build one
                    # quoted command handed to SHELL_PATH /bin/sh), config
                    # scripts, make recipes, any system()/popen(). Staged INSIDE
                    # the bb_ok guard because the symlink target /viv/abin/sh
                    # exists only when the busybox tree is staged; the link is
                    # dangling at host-stage time (the target is a runtime mount
                    # path) but stratum-fs put carries it verbatim.
                    local shcompat="$BUILD_DIR/shcompat"
                    rm -rf "$shcompat"; mkdir -p "$shcompat"
                    ln -s /viv/abin/sh "$shcompat/sh"
                    echo "==> viv bundles: /bin/sh compat shim staged at $shcompat (sh -> /viv/abin/sh; joey grafts it MAFTER at /bin -- UM-6/X-11)"
                fi
                # The CONSOLE ^C twin (item 12): the same rootfs, a
                # non-interactive entrypoint that PRE-INSTALLS a SIGINT trap and
                # then blocks. This is the vehicle for the console-^C-forward
                # regression (tools/interactive/viv-console-ctrlc.exp): the bare
                # console has no job-control fan, so a container's ^C arrives as
                # the OWNER-routed `interrupt` note that ut forwards to viv and
                # viv forwards to this entrypoint -- a path that needs NO console
                # input to the container (the interactive-ash-on-console input
                # path is racy and is not what item 12 exercises). The trap fires
                # GOTINT-CONSOLE only if viv forwarded the interrupt; without the
                # fix viv masks it on the console and the trap never runs. `sh -c`
                # inline (viv bounds the whole string at PATH_MAX=512; this is ~85).
                local tb="$vstage/alpine-trap"
                rm -rf "$tb"; mkdir -p "$tb"
                cp -R "$ab/rootfs" "$tb/rootfs"
                rm -rf "$tb/rootfs/gate"
                cat > "$tb/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": true },
    "process": {
        "args": ["/bin/sh", "-c", "trap 'echo GOTINT-CONSOLE; exit 0' INT; echo READY-FOR-CTRLC; while :; do sleep 1; done"],
        "env": [],
        "cwd": "/"
    },
    "annotations": {
        "org.thylacine.phenotype": "linux"
    }
}
VIVEOF
                echo "==> viv bundles: Alpine CONSOLE-^C twin staged at $tb (args sh -c 'trap ... INT; echo READY; sleep-loop' -- the item-12 console-^C-forward regression vehicle)"
                # The NET-GRANTED twin: the same rootfs, an interactive ash, but
                # the manifest sets org.thylacine.net=granted so viv binds /net
                # into the container -- without it socket() is ENOENT (network is
                # an opt-in per-container capability). Plus /etc/resolv.conf
                # (slirp DNS 10.0.2.3) and an /etc/hosts pin for example.com so a
                # by-IP connect can be tested without depending on DNS. For
                # probing whether a real Linux binary reaches the network under
                # the phenotype (curl/wget/git).
                local nb="$vstage/alpine-net"
                rm -rf "$nb"; mkdir -p "$nb"
                cp -R "$ab/rootfs" "$nb/rootfs"
                rm -rf "$nb/rootfs/gate"
                printf 'nameserver 10.0.2.3\n' > "$nb/rootfs/etc/resolv.conf"
                printf '172.66.147.243 example.com\n' >> "$nb/rootfs/etc/hosts"
                # A REAL curl (stunnel/static-curl release: musl static-PIE,
                # aarch64 -- ET_DYN with no PT_INTERP, the D-2 direct-load
                # shape). Same absent/matching/different trichotomy as the
                # rootfs pins above: absent skips (bundle stays busybox-only),
                # matching stages /usr/bin/curl, different is a LOUD failure --
                # the demo gate's PASS strings were derived from these bytes.
                local curltar="${THYLACINE_STATIC_CURL_TAR:-}"
                if [[ -z "$curltar" ]]; then
                    curltar="$(ls "$REPO_ROOT/build/cache"/curl-linux-aarch64-musl-*.tar.xz 2>/dev/null | head -1 || true)"
                fi
                local curltar_sha="4df5282b8ef0e336c64faa52b546272b421146d522733606ae5343b416b646b2"
                if [[ -n "$curltar" && -f "$curltar" ]]; then
                    got_sha="$(shasum -a 256 "$curltar" | awk '{print $1}')"
                    if [[ "$got_sha" != "$curltar_sha" ]]; then
                        echo "==> viv bundles: static-curl tarball sha256 MISMATCH -- refusing to stage" >&2
                        echo "      file     $curltar" >&2
                        echo "      got      $got_sha" >&2
                        echo "      expected $curltar_sha (curl-linux-aarch64-musl-8.18.0)" >&2
                        exit 1
                    fi
                    local cx="$vstage/.curlx"
                    rm -rf "$cx"; mkdir -p "$cx"
                    if tar -xJf "$curltar" -C "$cx" curl 2>/dev/null && [[ -f "$cx/curl" ]]; then
                        mkdir -p "$nb/rootfs/usr/bin"
                        cp "$cx/curl" "$nb/rootfs/usr/bin/curl"
                        chmod 0755 "$nb/rootfs/usr/bin/curl"
                        echo "==> viv bundles: static curl 8.18.0 staged at $nb/rootfs/usr/bin/curl (the ROADMAP 9.2 curl-fetches-a-URL vehicle)"
                    else
                        echo "==> viv bundles: static-curl tarball extract FAILED -- alpine-net stays busybox-only" >&2
                    fi
                    rm -rf "$cx"
                else
                    echo "==> viv bundles: no static-curl tarball -- alpine-net stages busybox-only (drop curl-linux-aarch64-musl-*.tar.xz in build/cache/ or set THYLACINE_STATIC_CURL_TAR)"
                    forage_hint static-curl "the static-curl tarball" "build/cache/curl-linux-aarch64-musl-*.tar.xz"
                fi
                # OPENSSL_armcap=0: OpenSSL's aarch64 armcap init SIGILL-probes
                # CPU features (sha512su0/eor3/sve/xar/sm3 + mrs MIDR_EL1) under
                # a SIGILL handler it expects to catch. Thylacine's phenotype
                # cannot deliver a catchable SIGILL (snare notes are terminal;
                # sigaction(SIGILL) is honestly refused), so the probe is fatal
                # -- curl died snare:ill at _armv8_sve_probe before any output.
                # The env var is OpenSSL's own documented probe-skip. The
                # underlying gap (Linux binaries that SIGILL-probe features die
                # under viv) is tracked as mission work, not fixed by this.
                cat > "$nb/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": true },
    "process": {
        "args": ["/bin/sh", "-i"],
        "env": ["OPENSSL_armcap=0"],
        "cwd": "/"
    },
    "annotations": {
        "org.thylacine.phenotype": "linux",
        "org.thylacine.net": "granted"
    }
}
VIVEOF
                echo "==> viv bundles: Alpine NET-GRANTED twin staged at $nb (org.thylacine.net=granted + resolv.conf + hosts pin + OPENSSL_armcap=0 -- the phenotype-network probe vehicle)"
                # The GIT twin (the git-under-VIVARIUM mission, milestone A):
                # the same rootfs plus a REAL static git (built on thyla-pi:
                # git 2.51.2, musl-gcc -static, WITH curl [static OpenSSL +
                # libcurl for milestone B https], keeping NO_OPENSSL [https via
                # libcurl] / NO_PTHREADS / NO_EXPAT / NO_ICONV / NO_UNIX_SOCKETS
                # / NO_REGEX=NeedsStartEnd; source tarballs sha-pinned in the
                # commit message). Staged at /usr/bin/git with dashed
                # upload/receive-pack SYMLINKS beside it: `clone file://`
                # spawns `sh -c "git-upload-pack '<path>'"` (connect.c
                # use_shell=1), so the dashed name must resolve on PATH --
                # git's main() dispatches dashed argv[0] to the builtin.
                # /etc/gitconfig (the system file; no HOME dependency)
                # carries the milestone-A posture: single-threaded
                # (pack.threads=1 + checkout.workers=1; the binary is also
                # NO_PTHREADS so no code path can reach clone(CLONE_THREAD)),
                # core.fsync=none (the native fsync gate wants RIGHT_WRITE
                # while Linux allows rdonly-fsync), core.createObject=rename
                # (no linkat). The probe FORCES reflogs ON (gitprobe.sh) so the
                # git 6.27 O_APPEND path is exercised. Local-only: NO net grant.
                # Same absent/matching/different trichotomy as curl.
                #
                # It runs as a BOOT PROBE spawned by joey (PRINCIPAL_SYSTEM),
                # NOT interactively: the pool 9P mount is system-owned, so a
                # container's files are stamped PRINCIPAL_SYSTEM, and git's
                # config write chmods its own lockfile (chmod requires
                # ownership). A SYSTEM-principal container OWNS those files, so
                # the chmod succeeds. Running git as a real non-SYSTEM USER
                # needs per-principal 9P ownership (A-3, unbuilt at v1.0) --
                # tracked as a separate arc; this bundle proves git init / add
                # / commit / clone WORK under the phenotype. The entrypoint is
                # a baked /gitprobe.sh emitting GITPROBE-* markers the joey gate
                # asserts.
                local gb="$vstage/git-probe"
                local gittar="${THYLACINE_STATIC_GIT_TAR:-}"
                if [[ -z "$gittar" ]]; then
                    gittar="$(ls "$REPO_ROOT/build/cache"/git-static-*-curl-aarch64-musl.tar.gz 2>/dev/null | head -1 || true)"
                fi
                local gittar_sha="cea4a1d1712905f457509b0941108451d6b43576888aa9ca714f726eae374329"
                if [[ -n "$gittar" && -f "$gittar" ]]; then
                    got_sha="$(shasum -a 256 "$gittar" | awk '{print $1}')"
                    if [[ "$got_sha" != "$gittar_sha" ]]; then
                        echo "==> viv bundles: static-git tarball sha256 MISMATCH -- refusing to stage" >&2
                        echo "      file     $gittar" >&2
                        echo "      got      $got_sha" >&2
                        echo "      expected $gittar_sha (git-static-2.51.2-curl-aarch64-musl)" >&2
                        exit 1
                    fi
                    local gx="$vstage/.gitx"
                    rm -rf "$gx"; mkdir -p "$gx"
                    if tar -xzf "$gittar" -C "$gx" 2>/dev/null && [[ -f "$gx/viv-bin/git" ]]; then
                        rm -rf "$gb"; mkdir -p "$gb"
                        cp -R "$ab/rootfs" "$gb/rootfs"
                        rm -rf "$gb/rootfs/gate"
                        mkdir -p "$gb/rootfs/usr/bin" \
                                 "$gb/rootfs/usr/share/git-core/templates"
                        cp "$gx/viv-bin/git" "$gb/rootfs/usr/bin/git"
                        chmod 0755 "$gb/rootfs/usr/bin/git"
                        ln -sf git "$gb/rootfs/usr/bin/git-upload-pack"
                        ln -sf git "$gb/rootfs/usr/bin/git-receive-pack"
                        # The boot-probe script. Each step emits a GITPROBE-*
                        # marker the joey gate scans for; a failure emits
                        # GITPROBE-FAIL-<step> and stops. rm -rf first for
                        # fixture freshness (the pool is PRESERVEd across boots,
                        # so a stale /tmp/repo would fail `git init`). git's own
                        # stdout is quieted; stderr stays live for diagnosis.
                        cat > "$gb/rootfs/gitprobe.sh" <<'VIVEOF'
#!/bin/sh
rm -rf /tmp/repo /tmp/clone1 2>/dev/null
cd /tmp || { echo GITPROBE-FAIL-CD; exit 1; }
git init repo >/dev/null && echo GITPROBE-INIT || { echo GITPROBE-FAIL-INIT; exit 1; }
cd /tmp/repo || { echo GITPROBE-FAIL-CD2; exit 1; }
# Force reflogs ON in THIS repo (explicit, not relying on git init's non-bare
# default -- which the system /etc/gitconfig can suppress). A ref update
# (commit) then creates + appends the reflog .git/logs/HEAD with O_CREAT|O_APPEND
# -> the git 6.27 O_APPEND path, positioned server-side by Stratum at EOF. This
# is what makes the gate ACTUALLY exercise O_APPEND (R1-F2: without a written
# reflog, commit/clone pass without the append path ever running).
git config core.logallrefupdates true
echo hello > f.txt
git add f.txt && echo GITPROBE-ADD || { echo GITPROBE-FAIL-ADD; exit 1; }
# COMMIT: writes the commit object, updates refs/heads, and appends the reflog
# (the O_APPEND path). The author/committer identity comes from /etc/gitconfig.
git commit -m first >/dev/null 2>&1 && echo GITPROBE-COMMIT || { echo GITPROBE-FAIL-COMMIT; exit 1; }
git log --oneline >/dev/null 2>&1 && echo GITPROBE-LOG || { echo GITPROBE-FAIL-LOG; exit 1; }
# The append-at-EOF CONTROL (R1-F2): the FIRST commit created a fresh
# .git/logs/HEAD (cursor 0 == EOF 0), so it lands correctly even if the O_APPEND
# EOF-override chain is broken. A SECOND commit opens the now-NONEMPTY reflog
# with cursor 0 != EOF, so its append fails (overwrites entry 1 at offset 0) iff
# the override regressed. Assert the reflog carries BOTH entries in order.
git commit --allow-empty -m second >/dev/null 2>&1 && echo GITPROBE-COMMIT2 || { echo GITPROBE-FAIL-COMMIT2; exit 1; }
# The reflog FILE line count is the direct O_APPEND witness: one line per ref
# update, so TWO commits == 2 lines iff the second append landed at EOF. A broken
# EOF-override overwrites entry 1 at offset 0 -> 1 line (or corrupt) -> the gate
# reddens. This is the control the single-commit chain lacked (R1-F2).
[ "$(wc -l < .git/logs/HEAD 2>/dev/null | tr -d ' ')" = "2" ] && echo GITPROBE-REFLOG2 || { echo GITPROBE-FAIL-REFLOG2; exit 1; }
# CLONE file:// -- a fresh repo built from the first (git spawns git-upload-pack
# via the dashed symlink + sh), itself updating refs + reflog in the clone.
cd /tmp || { echo GITPROBE-FAIL-CD3; exit 1; }
git clone file:///tmp/repo clone1 >/dev/null 2>&1 && echo GITPROBE-CLONE || { echo GITPROBE-FAIL-CLONE; exit 1; }
# VERIFY: the cloned working tree actually carries the committed file.
test -f /tmp/clone1/f.txt && echo GITPROBE-VERIFY || { echo GITPROBE-FAIL-VERIFY; exit 1; }
# Full chain proven under the phenotype: init + add + commit + log + clone +
# verify, reflogs ON (the O_APPEND path live), as SYSTEM.
echo GITPROBE-DONE
VIVEOF
                        chmod 0755 "$gb/rootfs/gitprobe.sh"
                        cat > "$gb/rootfs/etc/gitconfig" <<'VIVEOF'
[user]
	name = Thylacine
	email = thyla@extinct.local
[init]
	defaultBranch = main
[core]
	fsync = none
	createObject = rename
	logAllRefUpdates = true
[pack]
	threads = 1
[checkout]
	workers = 1
[safe]
	directory = *
VIVEOF
                        cat > "$gb/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": true },
    "process": {
        "args": ["/bin/sh", "/gitprobe.sh"],
        "env": ["PATH=/usr/bin:/bin:/sbin:/usr/sbin", "HOME=/tmp", "GIT_EXEC_PATH=/usr/bin"],
        "cwd": "/"
    },
    "annotations": {
        "org.thylacine.phenotype": "linux",
        "org.thylacine.csprng": "granted"
    }
}
VIVEOF
                        echo "==> viv bundles: git-probe staged at $gb (static git 2.51.2 + /gitprobe.sh boot script -- joey spawns it as SYSTEM; the git-under-VIVARIUM milestone-A gate)"

                        # The /viv/bin PRODUCTION git tree (VIVARIUM section 13,
                        # the resolver-subtree-scope channel). The SAME static
                        # git, staged as a PLAIN pool tree -- NOT a container
                        # bundle -- for joey to bind at /viv/bin with
                        # MPHENO_LINUX: ship git on ut's PATH, run under the
                        # Linux phenotype BY LOCATION (docs/VIVARIUM.md 13). The
                        # dashed upload/receive-pack symlinks ride beside it (git
                        # spawns `git-upload-pack` on PATH for clone). A gitconfig
                        # sits alongside; the joey gate points GIT_CONFIG_SYSTEM
                        # here (no dependency on an /etc in the pool root). It is
                        # deliberately separate from the git-probe BUNDLE above:
                        # that is a test container (config.json + gitprobe.sh),
                        # this is the product mount source.
                        local vbin="$vstage/viv-bin"
                        rm -rf "$vbin"; mkdir -p "$vbin"
                        cp -R "$gx/viv-bin/"* "$vbin/"
                        chmod 0755 "$vbin/git" "$vbin/git-remote-http"
                        cat > "$vbin/gitconfig" <<'VIVEOF'
[user]
	name = Thylacine
	email = thyla@extinct.local
[init]
	defaultBranch = main
	templateDir = /viv/bin/templates
[core]
	fsync = none
	createObject = rename
	pager = cat
	editor = nora
[sequence]
	editor = nora
[http]
	sslCAInfo = /etc/ssl/certs/ca-certificates.crt
[safe]
	directory = *
VIVEOF
                        echo "==> viv bundles: /viv-bin production git tree staged at $vbin (static git 2.51.2 WITH curl -- git + git-remote-http[s] + git-http-fetch + dashed pack symlinks + templates + gitconfig[http.sslCAInfo]; joey binds it at /viv/bin MPHENO_LINUX; the phenotype-BY-LOCATION product mount, https-capable on git's default protocol v2 -- N-5 served readv)"

                        # The git-NET bundle (milestone B3): the SAME curl-git,
                        # NET-GRANTED, running a clone-https boot script. It
                        # proves `git clone https://` end to end under the
                        # phenotype -- DNS (github.com via netd -> slirp 10.0.2.3;
                        # git's libcurl uses the SYNCHRONOUS resolver because the
                        # build set --disable-threaded-resolver, so a by-name
                        # clone needs no --resolve pin the way curl-the-binary did
                        # to dodge its resolver thread's CLONE_THREAD refusal) +
                        # TLS (OpenSSL over the socket, the server cert validated
                        # against the baked Mozilla CA bundle) + smart-http + pack.
                        #
                        # HERMETICITY: staged ONLY under THYLACINE_BAKE_GITNET=1.
                        # The default image OMITS it, so joey's do_git_https_gate
                        # SOFT-SKIPS the absent bundle and every hermetic boot
                        # (test.sh, the SMP gate, LS-CI) stays internet-free. The
                        # gate is BOOT-FATAL only when the bundle is present --
                        # i.e. only on an explicit tools/test-git-https.sh bake on
                        # a networked host, which OWNS that network dependency.
                        # This is the git-probe SKIP-if-absent / FATAL-if-present
                        # idiom carried to a network test (the NP-3 precedent for
                        # keeping a real-NIC probe out of the hermetic ladder).
                        if [[ "${THYLACINE_BAKE_GITNET:-0}" == "1" ]]; then
                            local gnb="$vstage/git-net"
                            rm -rf "$gnb"; mkdir -p "$gnb"
                            cp -R "$ab/rootfs" "$gnb/rootfs"
                            rm -rf "$gnb/rootfs/gate"
                            mkdir -p "$gnb/rootfs/usr/bin" \
                                     "$gnb/rootfs/usr/share/git-core"
                            # The FLAT git tree (git + the real git-remote-http
                            # ELF + the git-remote-https symlink + git-http-fetch +
                            # the dashed pack symlinks) into /usr/bin, with
                            # GIT_EXEC_PATH pointed there so git finds
                            # git-remote-https (NOT a builtin, unlike the
                            # upload/receive-pack symlinks). templates ride at the
                            # compiled default (/usr/share/git-core/templates,
                            # prefix=/usr) so a clone installs hooks with no
                            # "templates not found" noise + no config.
                            cp -R "$gx/viv-bin/"* "$gnb/rootfs/usr/bin/"
                            mv "$gnb/rootfs/usr/bin/templates" \
                               "$gnb/rootfs/usr/share/git-core/templates"
                            chmod 0755 "$gnb/rootfs/usr/bin/git" \
                                       "$gnb/rootfs/usr/bin/git-remote-http"
                            # resolv.conf: the slirp DNS (10.0.2.3). Since net-4d
                            # LANDED, musl's getaddrinfo queries it over the
                            # phenotype UDP path (unconnected sendto + non-blocking
                            # recvmsg) and the clone RESOLVES github.com by name --
                            # no /etc/hosts pin needed (the git-https gate's default).
                            printf 'nameserver 10.0.2.3\n' \
                                > "$gnb/rootfs/etc/resolv.conf"
                            # /etc/hosts: an OPTIONAL host->IP pin, passed in
                            # THYLACINE_GITNET_HOSTS (getaddrinfo checks /etc/hosts
                            # BEFORE any DNS query). No longer the default -- it
                            # exists only to RE-ISOLATE the transport proof (TLS +
                            # netd TCP + smart-http + pack) from the resolver when
                            # debugging one independently of the other. Absent (the
                            # default) -> the clone resolves by name, as it should.
                            if [[ -n "${THYLACINE_GITNET_HOSTS:-}" ]]; then
                                printf '%s\n' "$THYLACINE_GITNET_HOSTS" \
                                    >> "$gnb/rootfs/etc/hosts"
                                echo "==> viv bundles: git-net /etc/hosts pinned ($THYLACINE_GITNET_HOSTS -- optional transport isolation; DNS-by-name works by default since net-4d)"
                            fi
                            cat > "$gnb/rootfs/etc/gitconfig" <<'VIVEOF'
[user]
	name = Thylacine
	email = thyla@extinct.local
[core]
	fsync = none
	createObject = rename
	pager = cat
[http]
	sslCAInfo = /etc/ssl/certs/ca-certificates.crt
[pack]
	threads = 1
[checkout]
	workers = 1
[safe]
	directory = *
VIVEOF
                            cat > "$gnb/rootfs/githttps.sh" <<'VIVEOF'
#!/bin/sh
# B3: prove `git clone https://` under the Linux phenotype through netd + the
# baked Mozilla CA bundle. NET-GRANTED + CSPRNG-GRANTED, run as SYSTEM. Each step
# emits a GITHTTPS-* marker the joey gate scans; a failure emits
# GITHTTPS-FAIL-<step> and stops, so a DNS failure, a TLS failure and a pack
# failure are distinct diagnoses. stderr stays LIVE -- the resolver/TLS error is
# the diagnostic when a step reddens.
rm -rf /tmp/hw 2>/dev/null
cd /tmp || { echo GITHTTPS-FAIL-CD; exit 1; }
git version >/dev/null 2>&1 && echo GITHTTPS-GIT-OK || { echo GITHTTPS-FAIL-GIT; exit 1; }
# net-4d DNS-by-name: prove musl's getaddrinfo resolves a name over the vivarium
# UDP path (unconnected sendto + non-blocking recvmsg -> netd -> slirp 10.0.2.3).
# getent ahostsv4 is single-threaded getaddrinfo (res_msend), the EXACT path git's
# THREADED resolver cannot use -- so this isolates the kernel DNS capability from
# the orthogonal pthread gap. example.com is NEVER in this bundle's /etc/hosts
# (only github.com may be pinned), so a printed IPv4 is a real resolver round-trip.
getent ahostsv4 example.com 2>/dev/null | grep -qE '^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+ ' && echo GITHTTPS-DNS || { echo GITHTTPS-FAIL-DNS; exit 1; }
# This clone runs git's DEFAULT protocol v2: the [protocol] version=0 force was
# retired at N-5 once the kernel served readv (the syscall the v2 stateless-connect
# path reads the helper response through). So this gate is now the end-to-end v2
# regression net -- a readv regression re-breaks it here, while the hermetic
# suite's phenotype routing test asserts readv is served (T2).
git clone --depth 1 https://github.com/octocat/Hello-World.git hw && echo GITHTTPS-CLONE || { echo GITHTTPS-FAIL-CLONE; exit 1; }
test -d /tmp/hw/.git && echo GITHTTPS-VERIFY || { echo GITHTTPS-FAIL-VERIFY; exit 1; }
cd /tmp/hw || { echo GITHTTPS-FAIL-CD2; exit 1; }
# --unshallow, not --depth 1: the clone above is shallow (tip only), so a second
# --depth 1 fetch would ask git to traverse the tip's absent parents and fail
# ("remote did not send all necessary objects") -- a shallow-repo quirk, native
# too, not a phenotype gap. --unshallow is the correct op AND it downloads a REAL
# pack (the parent history) over https, so it proves the fetch path in full.
git fetch --unshallow origin >/dev/null 2>&1 && echo GITHTTPS-FETCH || { echo GITHTTPS-FAIL-FETCH; exit 1; }
# N-6: push over https. Runs ONLY when the bake provisioned a push target
# (THYLACINE_GITNET_PUSH_URL + a PAT) -- absent by default, so the standard
# git-net gate stays clone+fetch only and the hermetic suite never pushes. The
# token reaches the guest as /etc/gitnet/push-token, a 0600 file the bake wrote
# from the operator's env (a gitignored build artifact -- NEVER a tracked file).
# The remote URL is CLEAN: the token is supplied by an inline credential helper
# (git never echoes helper output), so it appears in NO git output and NO boot
# log. The push proves the smart-push path (git-remote-https POST
# git-receive-pack) end to end -- the helper-pipe I/O rides readv (served at
# N-5) + writev, the SAME transport the clone above proved.
if [ -f /etc/gitnet/push-url ] && [ -f /etc/gitnet/push-token ]; then
	GITNET_PUSH_URL=$(cat /etc/gitnet/push-url)
	GITNET_TOK=$(cat /etc/gitnet/push-token)
	export GITNET_TOK
	git config --global credential.helper \
		'!f() { test "$1" = get && printf "username=x-access-token\npassword=%s\n" "$GITNET_TOK"; }; f' \
		|| { echo GITHTTPS-FAIL-PUSHCRED; exit 1; }
	rm -rf /tmp/pushrepo
	mkdir -p /tmp/pushrepo && cd /tmp/pushrepo || { echo GITHTTPS-FAIL-PUSHDIR; exit 1; }
	git init -q || { echo GITHTTPS-FAIL-PUSHINIT; exit 1; }
	echo "pushed by the thylacine linux phenotype" > witness.txt
	git add witness.txt || { echo GITHTTPS-FAIL-PUSHADD; exit 1; }
	git commit -q -m "thylacine phenotype push witness" || { echo GITHTTPS-FAIL-PUSHCOMMIT; exit 1; }
	# A unique branch per run: re-runs never collide (non-ff) and the sandbox
	# stays tidy. $$ (shell pid) + a wall-clock second if the phenotype date works.
	PUSHREF="thylacine-push-$$-$(date +%s 2>/dev/null || echo 0)"
	git push "$GITNET_PUSH_URL" "HEAD:refs/heads/$PUSHREF" \
		&& echo "GITHTTPS-PUSH $PUSHREF" || { echo GITHTTPS-FAIL-PUSH; exit 1; }
fi
echo GITHTTPS-DONE
VIVEOF
                            chmod 0755 "$gnb/rootfs/githttps.sh"
                            cat > "$gnb/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": true },
    "process": {
        "args": ["/bin/sh", "/githttps.sh"],
        "env": ["PATH=/usr/bin:/bin:/sbin:/usr/sbin", "HOME=/tmp", "GIT_EXEC_PATH=/usr/bin", "OPENSSL_armcap=0"],
        "cwd": "/"
    },
    "annotations": {
        "org.thylacine.phenotype": "linux",
        "org.thylacine.net": "granted",
        "org.thylacine.csprng": "granted"
    }
}
VIVEOF
                            # N-6 push witness: when a push target + PAT are in the
                            # env, provision them into the guest as files (a gitignored
                            # build artifact under build/, NEVER a tracked file). The
                            # token is written in a subshell with trace OFF + umask 077
                            # so it cannot reach a build log, and this (tracked) script
                            # holds only the env var NAME, never the secret. Absent ->
                            # the gate is clone+fetch only (the default). They sit in
                            # /etc/gitnet, not /tmp: viv binds the invoker's own
                            # directory over the container's /tmp, hiding anything
                            # baked there. The put bakes every file 0644; populate
                            # restamps the token 0600.
                            if [[ -n "${THYLACINE_GITNET_PUSH_URL:-}" && -n "${THYLACINE_GITNET_PAT:-}" ]]; then
                                mkdir -p "$gnb/rootfs/etc/gitnet"
                                printf '%s\n' "$THYLACINE_GITNET_PUSH_URL" \
                                    > "$gnb/rootfs/etc/gitnet/push-url"
                                ( set +x 2>/dev/null; umask 077
                                  printf '%s\n' "$THYLACINE_GITNET_PAT" \
                                      > "$gnb/rootfs/etc/gitnet/push-token" )
                                echo "==> viv bundles: git-net PUSH target provisioned (URL ${THYLACINE_GITNET_PUSH_URL}; token in the gitignored guest artifact only, never a tracked file or log)"
                            fi
                            echo "==> viv bundles: git-net staged at $gnb (THYLACINE_BAKE_GITNET=1: net-granted clone-https boot vehicle -- the B3 gate; default bakes OMIT it, so the hermetic suite stays internet-free)"
                        fi

                        # The git-WORKFLOW bundle (milestone C1): the SAME static
                        # git, HERMETIC (no net), running the non-interactive
                        # developer workflow a real self-hosting user hits --
                        # branch / checkout / diff / status / merge (fast-forward
                        # AND a 3-way with a real CONFLICT resolved by editing the
                        # marked file, no editor spawned) / rebase (non-interactive)
                        # / reset / stash / worktree / manual gc. Every verb rides
                        # ALREADY-PROVEN primitives (O_CREAT|O_EXCL, rename,
                        # O_APPEND, fork+exec, stat/readdir), so this is the C1
                        # "verify" half: it should be GREEN today, and whatever
                        # reddens is the precise "fill" work. It is deliberately
                        # INSENSITIVE to #91 (the exit(N) boolean collapse): every
                        # leg branches on 0-vs-nonzero (which the collapse
                        # preserves) or on file content, never on a specific exit
                        # code -- exit-code FIDELITY stays owned by the L-6c leg-I
                        # measurement, and its fix promotes THAT leg to an assertion.
                        #
                        # HERMETICITY: staged ONLY under THYLACINE_BAKE_GITWF=1 while
                        # the arc is in flight, so it does not redden the default
                        # suite / SMP gate before it is proven green; once green it
                        # promotes to always-stage (a pure local git test belongs in
                        # every boot, like git-probe). Driven by
                        # tools/test-git-workflow.sh -- no network preflight (unlike
                        # git-net); it is the git-probe SKIP-if-absent / FATAL-if-
                        # present idiom on a hermetic local fixture.
                        if [[ "${THYLACINE_BAKE_GITWF:-0}" == "1" ]]; then
                            local gwb="$vstage/git-workflow"
                            rm -rf "$gwb"; mkdir -p "$gwb"
                            cp -R "$ab/rootfs" "$gwb/rootfs"
                            rm -rf "$gwb/rootfs/gate"
                            mkdir -p "$gwb/rootfs/usr/bin" \
                                     "$gwb/rootfs/usr/share/git-core"
                            # The flat git tree (git + the dashed pack symlinks +
                            # templates). No network is exercised, but the whole
                            # tree is harmless and keeps this identical to the other
                            # git bundles; GIT_EXEC_PATH points at /usr/bin. The
                            # templates ride at the compiled default so `git init`
                            # installs hooks with no "templates not found" noise.
                            cp -R "$gx/viv-bin/"* "$gwb/rootfs/usr/bin/"
                            mv "$gwb/rootfs/usr/bin/templates" \
                               "$gwb/rootfs/usr/share/git-core/templates"
                            chmod 0755 "$gwb/rootfs/usr/bin/git"
                            # gc.auto=0: correctness FIRST (no automatic self-fork
                            # gc mid-script surprising the many commits below); the
                            # gate then exercises MANUAL `git gc` explicitly, which
                            # drives the same machinery (fork-self -> repack/prune,
                            # opendir/readdir on the object fanout, the gc.pid lock).
                            # If manual gc is green, auto-gc is a config flip.
                            cat > "$gwb/rootfs/etc/gitconfig" <<'VIVEOF'
[user]
	name = Thylacine
	email = thyla@extinct.local
[init]
	defaultBranch = main
[core]
	fsync = none
	createObject = rename
	pager = cat
	symlinks = false
[gc]
	auto = 0
[pack]
	threads = 1
[checkout]
	workers = 1
[safe]
	directory = *
VIVEOF
                            cat > "$gwb/rootfs/gitworkflow.sh" <<'VIVEOF'
#!/bin/sh
# C1 git-workflow gate: verify the NON-INTERACTIVE developer workflow under the
# VIVARIUM phenotype. ALL git output is quieted -- the joey gate keeps only the
# FIRST 4 KiB of stdout, so ONLY the GITWF-* markers may reach it. Each verb test
# is self-contained + NON-FATAL: one boot surfaces the COMPLETE gap picture
# (verify-then-fill). Only the structural prerequisites (cd/init/base) are fatal.
# A leg emits GITWF-<STEP> on success or GITWF-FAIL-<STEP> on failure; the joey
# gate scans for the positive markers in order and reports the first missing one.
# No scanned marker is a substring of another (the substring-pollution trap).
rm -rf /tmp/wf 2>/dev/null
mkdir -p /tmp/wf && cd /tmp/wf || { echo GITWF-FAIL-CD; exit 1; }

# exit(N) fidelity DIAGNOSTIC (#91) -- NOT a scanned marker (WF-DIAG-* prefix so
# it can never collide with a GITWF-* scan). Linux prints 42; the #91 collapse
# prints 1. Owned as an ASSERTION by L-6c leg I; here it is a context readout.
sh -c 'exit 42'; ec=$?
echo WF-DIAG-exit=$ec

# Reliable multi-line file writer. busybox `printf` is a shell BUILTIN that writes
# via musl stdio, whose fully-buffered output to a redirected file is NEVER
# flushed under the phenotype (busybox ash _exit()s without an atexit flush, and
# its per-builtin flush does not reach the file) -- so `printf ... > f` produces
# an EMPTY file. `echo` is a direct write() and works. This gate tests GIT verbs,
# not printf, and git's own file I/O is direct write() (unaffected); the printf/
# stdio gap is tracked separately. wl f a b c -> "a\nb\nc\n" (first '>' truncates,
# rest append; both direct/write-through and reliable).
wl() { _f="$1"; shift; _fst=1; for _ln in "$@"; do
         if [ "$_fst" = 1 ]; then echo "$_ln" > "$_f"; _fst=0;
         else echo "$_ln" >> "$_f"; fi; done; }

# --- structural spine (FATAL) ---
git init -q repo && echo GITWF-INIT || { echo GITWF-FAIL-INIT; exit 1; }
cd repo || { echo GITWF-FAIL-CD2; exit 1; }
git config core.logallrefupdates true
wl f.txt a b c
git add f.txt && git commit -qm base && echo GITWF-BASE || { echo GITWF-FAIL-BASE; exit 1; }

# --- branch + checkout ---
git branch feat 2>/dev/null && git checkout -q feat 2>/dev/null && echo GITWF-BRANCH || echo GITWF-FAIL-BRANCH

# --- diff (piped, non-interactive): same-size line edit (b -> B) ---
wl f.txt a B c
git diff > /tmp/wf/d 2>/dev/null
grep -q '^+B$' /tmp/wf/d && echo GITWF-DIFF || echo GITWF-FAIL-DIFF

# --- status --porcelain ---
git status --porcelain > /tmp/wf/s 2>/dev/null
grep -q 'f.txt' /tmp/wf/s && echo GITWF-STATUS || echo GITWF-FAIL-STATUS

# commit the feat edit (so merge has divergence)
git commit -qam featedit 2>/dev/null && echo GITWF-FCOMMIT || echo GITWF-FAIL-FCOMMIT

# --- log --oneline --graph ---
git log --oneline --graph > /tmp/wf/l 2>/dev/null && [ -s /tmp/wf/l ] && echo GITWF-LOG || echo GITWF-FAIL-LOG

# --- merge fast-forward (main <- feat) ---
git checkout -q main 2>/dev/null
git merge -q feat 2>/dev/null && grep -q '^B$' f.txt && echo GITWF-MERGEFF || echo GITWF-FAIL-MERGEFF

# --- 3-way merge WITH conflict (git writes markers, spawns NOTHING; the user
#     edits the marked file + git add -- no editor is ever needed) ---
git checkout -q -b ca main 2>/dev/null
echo x > g.txt; git add g.txt; git commit -qm ca 2>/dev/null
git checkout -q -b cb main 2>/dev/null
echo y > g.txt; git add g.txt; git commit -qm cb 2>/dev/null
git merge ca > /tmp/wf/m 2>&1
grep -q '^<<<<<<<' g.txt && grep -q '^>>>>>>>' g.txt && echo GITWF-CONFLICT || echo GITWF-FAIL-CONFLICT
echo z > g.txt; git add g.txt; git commit -qm resolved 2>/dev/null && echo GITWF-RESOLVE || echo GITWF-FAIL-RESOLVE

# --- rebase (non-interactive): rt(q) onto rb(p,r) ---
git checkout -q -b rb main 2>/dev/null
echo p > p.txt; git add p.txt; git commit -qm p 2>/dev/null
git checkout -q -b rt rb 2>/dev/null
echo q > q.txt; git add q.txt; git commit -qm q 2>/dev/null
git checkout -q rb 2>/dev/null
echo r > r.txt; git add r.txt; git commit -qm r 2>/dev/null
git checkout -q rt 2>/dev/null
git rebase rb > /tmp/wf/rb 2>&1 && [ -f p.txt ] && [ -f q.txt ] && [ -f r.txt ] && echo GITWF-REBASE || echo GITWF-FAIL-REBASE

# --- reset --hard ---
git checkout -q main 2>/dev/null
echo dirt >> f.txt
git reset -q --hard HEAD 2>/dev/null
grep -q dirt f.txt && echo GITWF-FAIL-RESET || echo GITWF-RESET

# --- stash save + pop (the non-blocking-pipe fill, C1) ---
# git stash's async pump sets its subprocess pipe non-blocking via fcntl(F_SETFL,
# O_NONBLOCK), served since the CNONBLOCK devpipe fill (kernel/pipe.c). A round-
# trip witness, not a bare exit code: save must REVERT the change (clean tree),
# pop must RESTORE it -- an exit code alone would pass a stash that silently
# dropped the edit.
echo stashline >> f.txt
git stash > /tmp/wf/st 2>/tmp/wf/sterr && ! grep -q stashline f.txt \
    && echo GITWF-STASHSV || echo GITWF-FAIL-STASHSV
git stash pop > /tmp/wf/sp 2>/tmp/wf/sperr && grep -q stashline f.txt \
    && echo GITWF-STASHPOP || echo GITWF-FAIL-STASHPOP
git checkout -q -- f.txt 2>/dev/null; git stash clear 2>/dev/null

# --- worktree (pointer FILES, no symlinks -> works) ---
git worktree add /tmp/wf/wt feat > /tmp/wf/wtl 2>&1 && test -f /tmp/wf/wt/f.txt && echo GITWF-WORKTREE || echo GITWF-FAIL-WORKTREE

# --- manual gc (fork-self -> repack/prune, opendir/readdir, gc.pid lock) ---
git gc > /tmp/wf/gc 2>&1 && git log --oneline >/dev/null 2>&1 && echo GITWF-GC || echo GITWF-FAIL-GC

echo GITWF-DONE
VIVEOF
                            chmod 0755 "$gwb/rootfs/gitworkflow.sh"
                            cat > "$gwb/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": true },
    "process": {
        "args": ["/bin/sh", "/gitworkflow.sh"],
        "env": ["PATH=/usr/bin:/bin:/sbin:/usr/sbin", "HOME=/tmp", "GIT_EXEC_PATH=/usr/bin"],
        "cwd": "/"
    },
    "annotations": {
        "org.thylacine.phenotype": "linux",
        "org.thylacine.csprng": "granted"
    }
}
VIVEOF
                            echo "==> viv bundles: git-workflow staged at $gwb (THYLACINE_BAKE_GITWF=1: HERMETIC C1 verify -- branch/checkout/diff/status/merge/conflict/rebase/reset/stash/worktree/gc; no net; the self-hosting-floor gate)"
                        fi
                    else
                        echo "==> viv bundles: static-git tarball extract FAILED -- git-probe skipped" >&2
                    fi
                    rm -rf "$gx"
                else
                    echo "==> viv bundles: no static-git tarball -- git-probe skipped (drop git-static-*-aarch64-musl.tar.gz in build/cache/ or set THYLACINE_STATIC_GIT_TAR)"
                    forage_hint static-git "the static-git tarball" "build/cache/git-static-*-aarch64-musl.tar.gz"
                fi
            else
                rm -rf "$ab"
                echo "==> viv bundles: Alpine bundle SKIPPED -- the minirootfs is present but no busybox-static apk is (every stock Alpine ELF is dynamic PIE, which the loader rejects; task #145). Drop busybox-static-*.apk in build/cache/ or set THYLACINE_BUSYBOX_STATIC_APK." >&2
                forage_hint alpine "the Alpine busybox-static apk" "build/cache/busybox-static-*.apk" >&2
            fi
        else
            rm -rf "$ab"
            echo "==> viv bundles: untar of $tarball FAILED -- Alpine bundle skipped" >&2
        fi
    else
        echo "==> viv bundles: no Alpine minirootfs tarball -- Alpine + stock bundles skipped (the L-6c and DISTRO ARC gate fixtures, not the V-7 probe gate's; set THYLACINE_ALPINE_TARBALL or drop one in build/cache/)"
        forage_hint alpine "the Alpine minirootfs" "build/cache/alpine-minirootfs-*-aarch64.tar.gz"
    fi

    # DISTRO D-5, THE ARC GATE fixture: the SAME tarball, staged UNMODIFIED.
    #
    # "Unmodified" is the whole point and it is meant literally: no stock file is
    # replaced, removed or edited. The bundle above substitutes busybox-static
    # over /bin/sh and /bin/busybox, so whatever else it proves, it does not
    # prove that a stock distro runs. This one changes nothing, which is why
    # /bin/sh is still the image's own SYMLINK to a stock ET_DYN PIE busybox --
    # and following it is the D-1..D-4 chain end to end, on a rootfs nobody
    # prepared for us.
    #
    # The only additions are the mount ANCHORS the recipe structurally requires
    # (a bind needs an existing mount point). /proc, /sys and /dev are already
    # in the image; /net and /env are Thylacine-shaped and are not. Nothing is
    # written into the rootfs to carry the gate itself: the script rides in
    # process.args, so the staged tree is the tarball plus anchors and nothing
    # else. Measured: 520 entries, 335 of them symlinks, ZERO device nodes -- so
    # there is no privileged tar operation here and no node-skipping to do.
    #
    # It stages WITHOUT the busybox-static apk, unlike the bundle above. That is
    # the D-5 dependency inversion: needing a substitute shell was exactly the
    # condition D-4 removed.
    #
    # #126 applies VERBATIM: this bundle is pool-resident, so a PRESERVE=1 build
    # runs the OLD rootfs. The in-guest VERSION_ID leg is the detector -- it is
    # the one assertion here that a stale bake cannot satisfy.
    if [[ -n "$tarball" && -f "$tarball" ]]; then
        local sb="$vstage/alpine-stock"
        mkdir -p "$sb/rootfs"
        if tar -xzf "$tarball" -C "$sb/rootfs" 2>/dev/null; then
            mkdir -p "$sb/rootfs/proc" "$sb/rootfs/sys" "$sb/rootfs/dev" \
                     "$sb/rootfs/net" "$sb/rootfs/env"
            for leaf in null zero full random urandom tty; do
                : > "$sb/rootfs/dev/$leaf"
                chmod 0666 "$sb/rootfs/dev/$leaf"
            done
            # The gate script, inline in the manifest. Five legs, each adding
            # EXACTLY ONE mechanism to the one before it, so a first-missing
            # marker names a cause instead of a symptom:
            #
            #   A  the stock shell starts AT ALL -- /bin/sh (absolute pool
            #      symlink) -> stock ET_DYN PIE busybox -> PT_INTERP -> stock
            #      ldso -> applet dispatch on basename(argv[0]). Printed by a
            #      BUILTIN echo, so no second exec is in the way of the signal.
            #   B  fork+exec of a stock dynamic binary FROM a stock dynamic
            #      parent, in busybox's multiplexer form: a real file, and
            #      argv[0]-independent, so B isolates exec from both symlinks
            #      and argv[0].
            #   C  a second absolute pool symlink resolved for EXEC, plus argv[0]
            #      applet dispatch. C is the leg that reddens if the kernel ever
            #      leaks the symlink-RESOLVED path into argv[0]: busybox would
            #      then see basename == "busybox", treat the filename as an
            #      applet name, and emit nothing. (It does NOT discriminate
            #      --argv0 from passing the path alone -- nothing on this rootfs
            #      can produce a vector where those differ; that claim stays at
            #      the unit level in exec.interp_argv_shape.)
            #
            #      C READS A REAL FILE THROUGH A SYMLINKED APPLET, and the target
            #      being real is the point. The first version ran `/bin/ls /`,
            #      which needs directory ENUMERATION on top of applet dispatch --
            #      two mechanisms in one leg, against this file's own rule. It
            #      failed on the second: openat declines O_DIRECTORY by design
            #      (kernel/vivarium.c:470) and getdents64 has no row at all, so
            #      no Linux program can list a directory here (task #209). The
            #      dispatch it was actually testing had WORKED -- busybox printed
            #      "ls: can't open '/'", naming itself by applet -- but the
            #      marker could not fire, so the leg reported a mechanism that
            #      was fine. Reading /usr/lib/os-release (a plain file) through
            #      /bin/cat (a symlink) leaves argv[0] dispatch as the only
            #      untested variable.
            #   D  a RELATIVE pool symlink crossing `..` (/etc/os-release ->
            #      ../usr/lib/os-release), read through B's already-proven
            #      multiplexer form so the link is the only new variable. C and D
            #      are now INDEPENDENT: C is symlinked-applet + real target, D is
            #      multiplexer + symlinked target, so neither can mask the other.
            #      The loader path cannot cover D's class:
            #      libc.musl-aarch64.so.1 matches the "c." entry of musl's
            #      reserved list (dynlink.c:1074-1082), so load_library
            #      short-circuits it to &ldso and never opens the file.
            #   E  the pool holds the PINNED image, asserted from inside the
            #      guest. This is the #126 stale-bake detector.
            #
            # NO `>` REDIRECTION ANYWHERE. When this leg was written that was
            # forced (#201: openat refused ALL O_CREAT until #50 landed the
            # create arm); it STAYS by choice -- these legs assert loader/
            # dispatch/symlink mechanisms, and a redirect would splice the
            # unrelated create machinery (own gates: viv-run.exp's mutation
            # legs) into every one of them. Every assertion is a $( ) capture
            # (a pipe) or a 2>&1 dup.
            #
            # The RAW line is diagnostics, never the assertion, and it cannot
            # forge one (#186): os-release contains no "DISTRO-" string.
            cat > "$sb/config.json" <<'VIVEOF'
{
    "ociVersion": "1.0.2",
    "root": { "path": "rootfs", "readonly": true },
    "process": {
        "args": ["/bin/sh", "-c", "echo DISTRO-A-stock-sh\nb=$(/bin/busybox echo bb-ok); [ \"$b\" = bb-ok ] && echo DISTRO-B-stock-exec\nc=$(/bin/cat /usr/lib/os-release); echo DISTRO-RAW-C:$c\ncase \"$c\" in *\"Alpine Linux\"*) echo DISTRO-C-applet-by-symlink ;; esac\no=$(/bin/busybox cat /etc/os-release); echo DISTRO-RAW-OSREL:$o\ncase \"$o\" in *\"Alpine Linux\"*) echo DISTRO-D-relative-symlink ;; esac\ncase \"$o\" in *VERSION_ID=3.21.0*) echo DISTRO-E-pinned-image ;; esac\necho DISTRO-DONE"],
        "env": [],
        "cwd": "/"
    },
    "annotations": {
        "org.thylacine.phenotype": "linux"
    }
}
VIVEOF
            echo "==> viv bundles: STOCK Alpine bundle staged at $sb (3.21.0 UNMODIFIED -- /bin/sh is the image's own symlink to its own dynamic busybox)"
        else
            rm -rf "$sb"
            echo "==> viv bundles: untar of $tarball into the stock bundle FAILED -- DISTRO ARC gate bundle skipped" >&2
        fi
    fi
    ledger "viv bundles: /vivarium staged (probe$( [[ -d "$vstage/alpine" ]] && echo " + alpine" )$( [[ -d "$vstage/alpine-ash" ]] && echo " + alpine-ash" )$( [[ -d "$vstage/alpine-trap" ]] && echo " + alpine-trap" )$( [[ -d "$vstage/alpine-net" ]] && echo " + alpine-net" )$( [[ -d "$vstage/git-probe" ]] && echo " + git-probe" )$( [[ -d "$vstage/alpine-stock" ]] && echo " + alpine-stock" ))"
}

# apply_patch_exact <tree> <patch> <label>: apply one -p1 patch to <tree>, or
# exit naming it. Every patch(1) site in this file applies through it.
#   -F 0: a hunk whose context does not match EXACTLY fails. GNU patch
#   (the Linux builders) fuzzes up to 2 context lines by default and
#   says so only on stdout -- a hand-maintained patch that drifted would
#   apply somewhere near its target, exit 0. A perturbed context line
#   applies under -F 2 and fails under -F 0 (B-0 audit round 4 F6).
#   An offset is refused too: exact context found away from its header
#   is a hunk that drifted, and a context that recurs in the file is
#   placed at the nearest copy. The hunk lines come from --verbose,
#   which BSD and GNU patch print in the same form.
#   -N: a patch already in the tree fails. -t alone answers it by
#   applying it in reverse, exit 0, which takes its bytes out again.
#   -E: a file the patch deletes goes; BSD patch leaves it empty without.
#   check-hunk-context.py: GNU patch matches a hunk with less trailing
#   than leading context only at the end of its file, where BSD patch
#   matches it anywhere, so a patch applied here could fail there.
apply_patch_exact() {
    local tree="$1" p="$2" label="$3" name out
    name="$(basename "$p")"
    python3 "$REPO_ROOT/tools/check-hunk-context.py" "$tree" "$p" >&2 \
        || { echo "==> $label: $name has a hunk GNU patch cannot place" >&2; exit 1; }
    out="$(patch --verbose -E -p1 -t -N -F 0 -d "$tree" -i "$p" 2>&1)" \
        || { echo "$out" >&2; echo "==> $label: $name does not apply" >&2; exit 1; }
    if grep -Eq '^Hunk #.*(offset|fuzz)' <<< "$out"; then
        grep -E '^Hunk #' <<< "$out" >&2
        echo "==> $label: $name applies away from its hunk headers -- correct them" >&2
        exit 1
    fi
}

build_sysroot() {
    # Phase 6 (Pouch) — build the pouch POSIX libc + cross-compilation sysroot.
    #
    # pouch is a musl derivative: vendored-pristine musl (third_party/musl/)
    # plus the boundary-line patch series (usr/lib/pouch/patches/). This
    # target copies the vendored tree to a disposable working copy, applies
    # the series, cross-builds the libc for aarch64-thylacine, and installs
    # headers + libc.a + CRT objects into build/sysroot/. third_party/musl/
    # is never edited. See docs/POUCH-DESIGN.md §4-5 + docs/reference/78-pouch.md.
    #
    # The build is from-scratch each run (~1-2 min): the working copy and
    # object tree are removed and rebuilt so a stale patch never lingers.
    local sysroot="$BUILD_DIR/sysroot"
    local pouch_dir="$BUILD_DIR/pouch"
    local musl_src="$pouch_dir/musl-src"
    local musl_obj="$pouch_dir/musl-obj"
    local vendored="$REPO_ROOT/third_party/musl"
    local patches_dir="$REPO_ROOT/usr/lib/pouch/patches"
    local clang="$LLVM_PREFIX/bin/clang"
    local jobs
    jobs="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"

    if [[ ! -x "$clang" ]]; then
        echo "==> pouch sysroot: clang not found at $clang" >&2
        echo "    override with LLVM_PREFIX=/path tools/build.sh sysroot" >&2
        exit 1
    fi
    if [[ ! -d "$vendored" ]]; then
        echo "==> pouch sysroot: vendored musl missing at $vendored" >&2
        exit 1
    fi

    # Asked before anything is read: a file that changes meanwhile makes the result another tree's.
    local made; made="$(sysroot_made_of)" || exit 1

    echo "==> pouch sysroot: $sysroot"

    # 1. fresh working copy — third_party/musl/ stays pristine.
    rm -rf "$pouch_dir" "$sysroot"
    mkdir -p "$pouch_dir" "$musl_obj" "$sysroot"
    cp -R "$vendored" "$musl_src"

    # 2. apply the boundary-line patch series, each patch under
    #    apply_patch_exact's rules. A rejected hunk also leaves a .rej file,
    #    caught below. The read loop's || [[ -n ]] guard handles a final
    #    newline-less line in series.
    echo "==> applying pouch patch series"
    while IFS= read -r patch_line || [[ -n "$patch_line" ]]; do
        case "$patch_line" in ''|\#*) continue ;; esac
        echo "    patch: $patch_line"
        apply_patch_exact "$musl_src" "$patches_dir/$patch_line" "pouch sysroot"
    done < "$patches_dir/series"
    local rej
    rej="$(find "$musl_src" -name '*.rej')"
    if [[ -n "$rej" ]]; then
        echo "==> pouch sysroot: patch series left rejected hunks:" >&2
        echo "$rej" >&2
        exit 1
    fi

    # 2b. the Pouch adapters' host checkers, on the tree just patched: kill and
    #     getppid, openat's close-on-exec arms, dup2 onto itself, the
    #     descriptor calls, and spawn's handle order, each against a mocked
    #     kernel (host_boundary_check and host_boundary_sets, defined beside
    #     the pre-target checks).
    host_boundary_check "$BUILD_DIR/host-boundaries/pouch" --musl "$musl_src" \
        ${HOST_BOUNDARY_POUCH[@]+"${HOST_BOUNDARY_POUCH[@]}"} || exit 1

    # 3. configure the pouch libc out-of-tree for aarch64-thylacine. Same
    #    toolchain tools/pouch-clang wraps; clang treats "thylacine" as an
    #    unknown OS, so pouch drives the target explicitly (invariant P-1).
    #
    # POUCH_MALLOCNG_DIAG=1 in the env opts into the 0013-pouch-mallocng-
    # diag.patch's gated diagnostic: a sc/idx/maplen/stride/p+-8 dump
    # fires from enframe BEFORE the mallocng assertion that would
    # otherwise abort() with no message. Off by default (zero perf cost).
    local musl_cflags="${SOURCE_NAMES[*]}"
    if [[ "${POUCH_MALLOCNG_DIAG:-0}" == "1" ]]; then
        musl_cflags="$musl_cflags -DPOUCH_MALLOCNG_DIAG"
        echo "==> pouch sysroot: POUCH_MALLOCNG_DIAG=1 (mallocng enframe-assert dump enabled)"
    fi
    echo "==> configuring musl (aarch64-thylacine)"
    ( cd "$musl_obj" && sh "$musl_src/configure" \
        --target=aarch64-thylacine \
        --prefix="$sysroot" \
        --disable-shared \
        CC="$clang --target=aarch64-thylacine" \
        CFLAGS="$musl_cflags" \
        AR="$LLVM_PREFIX/bin/llvm-ar" \
        RANLIB="$LLVM_PREFIX/bin/llvm-ranlib" )

    # 4. build, then install headers + libc.a + CRT objects. install-tools
    #    is skipped — pouch ships tools/pouch-clang, not musl's musl-gcc.
    echo "==> building pouch libc (-j$jobs)"
    ( cd "$musl_obj" && make -j"$jobs" )
    ( cd "$musl_obj" && make install-libs install-headers )

    # 5. verify the install, that the syscall-seam retarget landed (all eight
    #    1:1 numbers + the sentinel — pins the awk retarget against
    #    kernel/include/thylacine/syscall.h), and that the cancellable-path
    #    sentinel guard is present.
    local syscall_h="$sysroot/include/bits/syscall.h"
    local fail=0
    [[ -f "$sysroot/lib/libc.a" ]]   || { echo "    MISSING: lib/libc.a"   >&2; fail=1; }
    [[ -f "$sysroot/lib/crt1.o" ]]   || { echo "    MISSING: lib/crt1.o"   >&2; fail=1; }
    [[ -f "$sysroot/lib/crti.o" ]]   || { echo "    MISSING: lib/crti.o"   >&2; fail=1; }
    [[ -f "$sysroot/lib/crtn.o" ]]   || { echo "    MISSING: lib/crtn.o"   >&2; fail=1; }
    [[ -f "$sysroot/include/stdio.h" ]] || { echo "    MISSING: include/stdio.h" >&2; fail=1; }
    if [[ -f "$syscall_h" ]]; then
        local seam
        # F5 audit close (P6-pouch-threads-b): the seam list MUST be kept in
        # sync with the patch series' actual retargets. Adding a Thylacine
        # number to bits/syscall.h.in without also adding it here would let
        # a typo (e.g. swapped __NR_torpor_wait and __NR_thread_spawn) compile
        # and link without error — the kernel would receive the wrong syscall
        # number and execute the wrong handler. Programs would mysteriously
        # fail. The seam check IS the structural gate against that.
        for seam in 'SYS_read 9' 'SYS_write 10' 'SYS_close 11' 'SYS_exit 0' \
                    'SYS_exit_group 60' 'SYS_mlockall 16' 'SYS_getrandom 20' \
                    'SYS_set_tid_address 36' 'SYS_writev 0xFFFF' \
                    'SYS_socket 0xFFFF' \
                    'SYS_torpor_wait 39' 'SYS_torpor_wake 40' \
                    'SYS_thread_spawn 41' 'SYS_thread_exit 42' \
                    'SYS_walk_create 54' 'SYS_open 65' \
                    'SYS_poll 29' 'SYS_ppoll 0xFFFF' \
                    'SYS_pselect6 0xFFFF' \
                    'SYS_note_open 44' 'SYS_notify 45' 'SYS_noted 46' \
                    'SYS_postnote 47' 'SYS_note_mask 48' \
                    'SYS_rt_sigaction 0xFFFF' 'SYS_rt_sigprocmask 0xFFFF' \
                    'SYS_tkill 0xFFFF' 'SYS_kill 0xFFFF' \
                    'SYS_rt_sigreturn 0xFFFF' \
                    'SYS_mmap 0xFFFF' 'SYS_munmap 38' \
                    'SYS_srv_accept 27' 'SYS_srv_peer 28' \
                    'SYS_mmio_create 2' 'SYS_irq_create 3' 'SYS_irq_wait 4' \
                    'SYS_mmio_map 5' 'SYS_dma_create 6' 'SYS_dma_map 7' \
                    'SYS_walk_open 34' \
                    'SYS_fstat 50' 'SYS_lseek 51'; do
            grep -q "^#define $seam\$" "$syscall_h" || {
                echo "    SEAM: '#define $seam' missing from bits/syscall.h" >&2
                fail=1
            }
        done
        # fstat/lseek are #undef'd from their 0xFFFF base then redefined to
        # 50/51 by 0010. The value-grep above proves the 50/51 define exists,
        # but both defines coexist in the header; require the #undef so a
        # re-vendor that drops it (leaving 0xFFFF to win) fails here, not at
        # runtime with a silent ENOSYS on the stratumd keyfile path.
        local undef
        for undef in SYS_fstat SYS_lseek; do
            grep -qE "^#undef[[:space:]]+$undef\$" "$syscall_h" || {
                echo "    SEAM: '#undef $undef' (0010 retarget) missing from bits/syscall.h" >&2
                fail=1
            }
        done
        # B-1b (0044): SYS_mmap is a SENTINEL again -- the mapper's prot is
        # exact now, and a raw Linux-shaped mmap reaching 83 would mint RW
        # whatever it asked (the Clade CL-4 arm reads the length alone) -- and
        # the mapper's numbers live in the internal header the seam's mman/
        # files include. Require the header and its numbers, so a re-vendor
        # that loses the patch fails here, not as a silent loss of every prot.
        local mman_h="$musl_src/src/internal/_pouch_mman.h"
        local ext
        for ext in 'SYS_thyla_burrow_reserve 124' 'SYS_thyla_burrow_protect 125' \
                   'SYS_thyla_burrow_decommit 84' 'SYS_thyla_burrow_detach 38' \
                   'SYS_thyla_burrow_map_file 126'; do
            grep -qE "^#define[[:space:]]+${ext% *}[[:space:]]+${ext#* }([[:space:]]|\$)" "$mman_h" 2>/dev/null || {
                echo "    SEAM: '#define $ext' (0044/0047) missing from src/internal/_pouch_mman.h" >&2
                fail=1
            }
        done
        # B-1d (0048): the loader's RELRO call. Parked, __NR_mprotect answers
        # ENOSYS, which upstream's check accepts -- RELRO would be skipped
        # without a word.
        if grep -q '__syscall(SYS_mprotect' "$musl_src/ldso/dynlink.c" || \
           ! grep -q 'SYS_thyla_burrow_protect' "$musl_src/ldso/dynlink.c"; then
            echo "    SEAM: ldso/dynlink.c's RELRO is not SYS_thyla_burrow_protect (0048)" >&2
            fail=1
        fi
    else
        echo "    MISSING: include/bits/syscall.h" >&2; fail=1
    fi
    grep -q 'POUCH_SYSCALL_UNIMPL' "$musl_src/src/thread/__syscall_cp.c" || {
        echo "    SEAM: cancellable-path sentinel guard missing in __syscall_cp.c" >&2
        fail=1
    }
    if [[ "$fail" -ne 0 ]]; then
        echo "==> pouch sysroot FAILED verification" >&2
        exit 1
    fi

    # 6. build the compiler runtime — the compiler-rt builtins. A complete C
    #    cross-toolchain is compiler + libc + CRT + compiler runtime; this
    #    installs libclang_rt.builtins.a alongside libc.a and the CRT objects.
    build_compiler_rt

    # 6b. B-1d: libc.so, musl's loader, from the same patched tree. It links
    #     the PIC builtins step 6 installs, so it follows it.
    build_libc_shared "$musl_cflags"

    # 7. build libsodium (sub-chunk 14) — the first cross-compiled C library
    #    against pouch. Installs libsodium.a + headers alongside libc.a. The
    #    libsodium build needs the libc + CRT + runtime that steps 1-6 install,
    #    so it always runs after them.
    build_libsodium

    # 8. the GL headers (#146, durable). A sysroot rebuild starts from pristine
    #    musl, which wipes include/GL + include/KHR — but the SDL-GL compiles
    #    need them and the GL staging gate only ever verified libOSMesa.a, so
    #    the loss surfaced three steps later as a missing-header build break
    #    (or, via the #148 blind-overlay workaround, as a silently REVERTED
    #    libc.a). Install them HERE, at the same chokepoint that wipes them:
    #    headers only, never lib/ — that directionality is the whole #148
    #    lesson. Absent gl/ archives = a non-GL tree; skipping is legitimate.
    #    Source of truth is the VENDORED copy (third_party/mesa-gl-headers),
    #    present in every checkout — a clean worktree with no pulled clade
    #    artifacts must still compile the SDL GL TU (#153); only the LINK
    #    degrades without the pulled libOSMesa.a archives.
    local glvendor="$REPO_ROOT/third_party/mesa-gl-headers"
    if [[ ! -f "$glvendor/GL/osmesa.h" || ! -f "$glvendor/KHR/khrplatform.h" ]]; then
        echo "==> sysroot: $glvendor is missing or incomplete -- broken" >&2
        echo "    checkout; the SDL-GL compile will fail (#146/#153)." >&2
        exit 1
    fi
    cp -R "$glvendor/GL" "$glvendor/KHR" "$sysroot/include/"
    echo "    GL        include/GL + include/KHR installed from third_party (#146/#153)"
    # Warp-3: the thyla syscall headers ride the same chokepoint, for the
    # same reason. The Mesa warp winsys compiles <thyla/syscall.h> from
    # INSIDE the pouch sysroot's -isystem (the exelist path meson cannot
    # filter); the cross file's c_args -I is the belt, this is the braces --
    # meson re-reads cross files only at setup, so a reconfigured builder
    # tree would quietly keep the OLD c_args while the sysroot copy is
    # refreshed by every sysroot rebuild. Source of truth is the in-repo
    # libt include; headers only, never lib/ (#148).
    cp -R "$REPO_ROOT/usr/lib/libt/include/thyla" "$sysroot/include/"
    echo "    thyla     include/thyla installed from usr/lib/libt (Warp-3)"
    # Drift check: if a pulled clade gl/ tree exists and its headers differ,
    # the vendored copy needs a refresh commit (the builder cycle bumped
    # Mesa). Warn — never silently prefer either copy.
    if [[ -d "$BUILD_DIR/clade/gl/include/GL" ]] && \
       ! diff -rq "$glvendor/GL" "$BUILD_DIR/clade/gl/include/GL" >/dev/null 2>&1; then
        echo "==> sysroot: WARNING: third_party/mesa-gl-headers/GL differs from" >&2
        echo "    the pulled build/clade/gl/include/GL -- refresh the vendored" >&2
        echo "    copy in a commit when the builder's Mesa moves (#153)." >&2
    fi

    echo "==> pouch sysroot ready:"
    echo "    libc.a    $(wc -c < "$sysroot/lib/libc.a" | tr -d ' ') bytes"
    echo "    runtime   libclang_rt.builtins.a $(wc -c < "$sysroot/lib/libclang_rt.builtins.a" | tr -d ' ') bytes, _pic.a $(wc -c < "$sysroot/lib/libclang_rt.builtins_pic.a" | tr -d ' ') bytes"
    if [[ -f "$sysroot/lib/libc.so" ]]; then
        echo "    libc.so   $(wc -c < "$sysroot/lib/libc.so" | tr -d ' ') bytes (the loader)"
    else
        echo "    libc.so   ABSENT (no LLVM fork clang): static programs only"
    fi
    echo "    libsodium $(wc -c < "$sysroot/lib/libsodium.a" | tr -d ' ') bytes"
    echo "    CRT       crt1.o crti.o crtn.o"
    echo "    headers   $(find "$sysroot/include" -name '*.h' | wc -l | tr -d ' ') files"
    echo "    seam      syscall table retargeted to the Thylacine ABI"
    printf '%s\n' "${SOURCE_NAMES[*]##*=}" > "$sysroot/.source-names"
    printf '%s\n' "$made" > "$sysroot/.made-of"
    local headers; headers="$(sysroot_headers_sum)" || { echo "==> pouch sysroot: its headers could not be read" >&2; exit 1; }
    printf '%s\n' "$headers" > "$sysroot/.headers"
    # Completion sentinel, LAST: the rm -rf at step 1 removed it, so its
    # presence certifies every install step above ran to the end.
    touch "$sysroot/.complete"
    ledger "sysroot: REBUILT (pristine musl + pouch patch series + libc.a + libc.so + compiler-rt + libsodium)"
}

build_libc_shared() {
    # B-1d (ARCH 6.5 "Dynamic loading"): lib/libc.so, which is musl's loader
    # and the interpreter every dynamic Pouch program names (/lib/libc.so).
    # A second configure of the patched tree, in its own object directory, so
    # libc.a and the CRT objects stay the static build's and a static program
    # is unchanged byte for byte. This one is compiled and linked by the LLVM
    # fork's clang, the one compiler here whose driver links for
    # aarch64-thylacine: musl's link probes pass, so LDFLAGS_AUTO carries
    # --no-undefined, --exclude-libs=ALL and --dynamic-list, without which
    # libc.so is unsound. (Homebrew clang fails every link probe, silently,
    # which is why the static build's LDFLAGS_AUTO is empty.) The compiler
    # runtime is the PIC builtins. Only lib/libc.so is installed.
    local musl_cflags="$1"
    local sysroot="$BUILD_DIR/sysroot"
    local musl_src="$BUILD_DIR/pouch/musl-src"
    local musl_obj="$BUILD_DIR/pouch/musl-obj-shared"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local cc="${POUCH_CC:-$fork/build/bin/clang}"
    local readelf="$LLVM_PREFIX/bin/llvm-readelf"
    local so="$sysroot/lib/libc.so"
    local jobs
    jobs="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"

    if [[ ! -x "$cc" ]]; then
        echo "==> libc.so: the LLVM fork's clang is not built ($cc) -- skipped;"
        echo "    this sysroot links static programs only (set LLVMFORK or POUCH_CC)"
        return 0
    fi
    echo "==> building libc.so (musl's loader) with $cc"
    rm -rf "$musl_obj"
    mkdir -p "$musl_obj"
    ( cd "$musl_obj" && sh "$musl_src/configure" \
        --target=aarch64-thylacine \
        --prefix="$sysroot" \
        --enable-shared --disable-static \
        CC="$cc --target=aarch64-thylacine" \
        CFLAGS="$musl_cflags" \
        LIBCC="$sysroot/lib/libclang_rt.builtins_pic.a" \
        AR="$LLVM_PREFIX/bin/llvm-ar" \
        RANLIB="$LLVM_PREFIX/bin/llvm-ranlib" )
    # A driver that cannot link -shared fails these probes without a word,
    # and the link below would still write a file.
    local cfg flag
    cfg="$(grep '^LDFLAGS_AUTO' "$musl_obj/config.mak" || true)"
    for flag in -Wl,--no-undefined -Wl,--exclude-libs=ALL -Wl,--dynamic-list=; do
        case "$cfg" in
            *"$flag"*) ;;
            *) echo "==> libc.so: configure did not take $flag -- is the fork's" >&2
               echo "    driver one that links -shared? (rebuild it: ninja clang)" >&2
               exit 1 ;;
        esac
    done
    ( cd "$musl_obj" && make -j"$jobs" lib/libc.so )
    install -m 0755 "$musl_obj/lib/libc.so" "$so"

    # Its shape: a shared object that is its own loader. ET_DYN, no
    # interpreter, nothing it needs and nothing undefined, no text
    # relocation, entered at _dlstart; the C API exported and the compiler
    # runtime not.
    local hdr phdrs dyn dsyms entry dlstart undef
    hdr="$("$readelf" -h "$so")"
    phdrs="$("$readelf" -lW "$so")"
    dyn="$("$readelf" -dW "$so")"
    dsyms="$("$readelf" -W --dyn-syms "$so")"
    local bad=""
    case "$hdr" in *"Type:"*DYN*) ;; *) bad+=" not-ET_DYN" ;; esac
    case "$phdrs" in *INTERP*) bad+=" has-PT_INTERP" ;; esac
    case "$dyn" in *"(NEEDED)"*) bad+=" has-DT_NEEDED" ;; esac
    case "$dyn" in *TEXTREL*) bad+=" has-TEXTREL" ;; esac
    entry="$(awk '/Entry point address:/ {print $4}' <<<"$hdr")"
    local syms
    syms="$("$readelf" -sW "$so")"
    dlstart="$(awk '$8 == "_dlstart" {print $2; exit}' <<<"$syms")"
    if [[ -z "$dlstart" || $((entry)) -ne $((16#$dlstart)) ]]; then
        bad+=" entry-not-_dlstart($entry/${dlstart:-none})"
    fi
    # The first UND row is the null symbol every table starts with.
    undef="$(awk '$7 == "UND" && $8 != ""' <<<"$dsyms" | wc -l | tr -d ' ')"
    [[ "$undef" -eq 0 ]] || bad+=" ${undef}-undefined-dynamic-symbols"
    for flag in dlopen dlsym dlerror malloc printf; do
        awk -v s="$flag" '$8 == s && $7 != "UND" {f=1} END {exit !f}' <<<"$dsyms" \
            || bad+=" $flag-not-exported"
    done
    for flag in __addtf3 __aarch64_cas8_acq_rel; do
        awk -v s="$flag" '$8 == s {f=1} END {exit !f}' <<<"$dsyms" \
            && bad+=" $flag-exported"
    done
    if [[ -n "$bad" ]]; then
        echo "==> libc.so FAILED verification:$bad" >&2
        exit 1
    fi
}

build_compiler_rt() {
    # Phase 6 (Pouch) — build the compiler runtime: the compiler-rt builtins,
    # installed as build/sysroot/lib/libclang_rt.builtins.a.
    #
    # A complete C cross-toolchain is four parts — compiler + libc + CRT +
    # *compiler runtime*. The runtime supplies the low-level support routines
    # clang emits calls to when the target ISA lacks an operation: aarch64 has
    # no hardware binary128 float, and `long double` on aarch64 IS binary128,
    # so printf's vfprintf path references soft-float builtins (__addtf3,
    # __eqtf2, __extenddftf2, ...). Homebrew LLVM ships compiler-rt for the
    # Darwin host only, so pouch builds its own for aarch64-thylacine.
    #
    # The builtins source is vendored pristine at third_party/compiler-rt/ —
    # no patch series (compiler-rt is pure computation; nothing to retarget).
    # The aarch64 source set is the GENERIC_SOURCES + GENERIC_TF_SOURCES +
    # BF16_SOURCES blocks of the vendored CMakeLists (extracted, not
    # transcribed — re-vendor-safe; every file in them is compiled for aarch64
    # by compiler-rt's own build, so it is upstream-guaranteed to compile
    # cleanly), plus the conditional generic additions and the two
    # aarch64-specific files. Deliberately excluded:
    #   - generic fp_mode.c — superseded by aarch64/fp_mode.c, the FPCR-reading
    #     arch override (compiler-rt's filter_builtin_sources drops it likewise).
    #   - aarch64/emupac.cpp + the SME files — PAC emulation / SME ABI support,
    #     referenced only by code built with -mbranch-protection or +sme, which
    #     pouch's -march baseline does not enable.
    #
    # aarch64/lse.S IS built (W1u, #71) — it was excluded while pouch-clang
    # compiled every TU with -march=...+lse and inlined the atomics. That is
    # exactly what W1u reverses: the baseline is now the v8.0 floor with
    # -moutline-atomics, so clang emits calls to these helpers and a missing
    # lse.S is an undefined-symbol link failure, not dead weight.
    local sysroot="$BUILD_DIR/sysroot"
    local crt_src="$REPO_ROOT/third_party/compiler-rt/builtins"
    local crt_obj="$BUILD_DIR/pouch/compiler-rt-obj"
    local clang="$LLVM_PREFIX/bin/clang"
    local archive="$sysroot/lib/libclang_rt.builtins.a"

    if [[ ! -f "$crt_src/CMakeLists.txt" ]]; then
        echo "==> compiler-rt: vendored source missing at $crt_src" >&2
        exit 1
    fi

    echo "==> building compiler-rt builtins (aarch64-thylacine)"

    # The aarch64 source list, derived from the vendored CMakeLists. Generic
    # fp_mode.c is dropped — aarch64/fp_mode.c supersedes it.
    local sources=()
    local f
    while IFS= read -r f; do
        if [[ "$f" == "fp_mode.c" ]]; then continue; fi
        sources+=( "$f" )
    done < <(awk '/^set\((GENERIC_SOURCES|GENERIC_TF_SOURCES|BF16_SOURCES)$/{c=1;next} c&&/^\)/{c=0;next} c&&$1~/\.c$/{print $1}' "$crt_src/CMakeLists.txt")
    # Conditional generic additions (CMakeLists: non-Fuchsia / non-baremetal),
    # then the two aarch64-specific files.
    sources+=( emutls.c enable_execute_stack.c eprintf.c gcc_personality_v0.c clear_cache.c )
    # cpu_model/aarch64.c is deliberately absent: it is compiled below through
    # usr/lib/pouch/compiler-rt/aarch64-thylacine.c, which textually includes it
    # and appends the Thylacine LSE-detection arm (W1u-b, #71).
    sources+=( aarch64/fp_mode.c )

    if [[ "${#sources[@]}" -lt 150 ]]; then
        echo "    compiler-rt: source list too short (${#sources[@]}) — CMakeLists parse failed" >&2
        exit 1
    fi

    # Compile flags. -fno-builtin: a builtin must never be lowered into a call
    # to itself. -fno-stack-protector: the builtins are leaf runtime routines.
    # The PIC flags are per archive, below. -nostdlibinc keeps clang's
    # resource headers (stdint.h / limits.h / stdarg.h / unwind.h — all
    # compiler-provided) while -isystem supplies pouch's libc headers for the
    # few OS-touching files (emutls.c, enable_execute_stack.c, ...).
    #
    # W1u (#71): the v8.0 floor, and deliberately NO -moutline-atomics here.
    # These ARE the outline helpers' home archive; compiling them to call
    # __aarch64_* would be self-referential. Any atomic inside a builtin
    # lowers to an inline LL/SC loop, which runs on every ARMv8 part.
    local cflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a
                   -std=gnu11 -O2 -fno-builtin -fomit-frame-pointer
                   -fno-stack-protector
                   -nostdlibinc -isystem "$sysroot/include" -I"$crt_src" )

    # Two archives from one source list. libclang_rt.builtins.a is -fno-pic,
    # for the static non-PIE links every program has had, so they are
    # unchanged. libclang_rt.builtins_pic.a has compiler-rt's own flags
    # (-fPIC, hidden visibility: its CMakeLists) for a .so or a PIE (B-1d):
    # a -fno-pic member can need a text relocation there, and a default-
    # visibility one would be exported from every .so it links into.
    local variant vobj varchive
    local -a picflags
    for variant in static pic; do
        case "$variant" in
            static) vobj="$crt_obj"; varchive="$archive"; picflags=( -fno-pic ) ;;
            pic)    vobj="$crt_obj-pic"
                    varchive="$sysroot/lib/libclang_rt.builtins_pic.a"
                    picflags=( -fPIC -fvisibility=hidden -DVISIBILITY_HIDDEN ) ;;
        esac
        rm -rf "$vobj"
        mkdir -p "$vobj"

        local n=0 base obj
        for f in "${sources[@]}"; do
            if [[ ! -f "$crt_src/$f" ]]; then
                echo "    compiler-rt: source $f missing from the vendored tree" >&2
                exit 1
            fi
            base="${f%.c}"
            obj="$vobj/${base//\//-}.o"
            "$clang" "${cflags[@]}" "${picflags[@]}" -c "$crt_src/$f" -o "$obj"
            n=$((n + 1))
        done

        # W1u-b (#71): the CPU-model TU, compiled from OUR wrapper rather than the
        # vendored file. The wrapper #includes cpu_model/aarch64.c and appends the
        # constructor that sets __aarch64_have_lse_atomics from AT_HWCAP -- see that
        # file's header for why textual inclusion, and not a patch or a sibling
        # object, is the only variant that both survives a re-vendor loudly AND
        # actually gets linked.
        local cpumodel_src="$REPO_ROOT/usr/lib/pouch/compiler-rt/aarch64-thylacine.c"
        local cpumodel_obj="$vobj/cpu_model-aarch64-thylacine.o"
        if [[ ! -f "$cpumodel_src" ]]; then
            echo "    compiler-rt: Thylacine cpu_model wrapper missing at $cpumodel_src" >&2
            exit 1
        fi
        "$clang" "${cflags[@]}" "${picflags[@]}" -c "$cpumodel_src" -o "$cpumodel_obj"
        n=$((n + 1))
        # The constructor is the whole point of the wrapper, and it dies quietly:
        # drop the attribute (or let a re-vendor move the flag out of that TU) and
        # everything still builds, links, and boots -- just slowly, forever. An
        # empty .init_array here means the probe never runs.
        # Capture first, then match: `readelf | grep -q` under `set -o pipefail`
        # reports the PRODUCER's status, and a -q grep can SIGPIPE it -- the check
        # would then fail on a perfectly good object (it did, on first run).
        local cpumodel_sections
        cpumodel_sections="$("$LLVM_PREFIX/bin/llvm-readelf" -S "$cpumodel_obj" 2>&1 || true)"
        case "$cpumodel_sections" in
            *init_array*) ;;
            *)
                echo "    compiler-rt: $cpumodel_obj has no .init_array -- the AT_HWCAP" >&2
                echo "                 LSE constructor was dropped (W1u-b, #71)" >&2
                exit 1
                ;;
        esac
        echo "    $variant: compiled $n objects"

        # W1u (#71): the outline-atomics helpers. One lse.S TU per
        # (pattern, size, model) triple, mirroring the vendored CMakeLists'
        # own loop (aarch64_SOURCES, "foreach(pat ...) foreach(size ...)
        # foreach(model ...)") — 16-byte forms exist only for cas, so the
        # count is 6*5*5 - 5*1*5 = 125.
        #
        # -DHAS_ASM_LSE is what COMPILER_RT_HAS_ASM_LSE would set: it selects
        # `.arch armv8-a+lse` INSIDE lse.S, so the fast path assembles as real
        # LSE even though the TU baseline is v8.0. Without it the helper still
        # builds but its "fast" path is a second LL/SC loop — correct, pointless.
        local asmflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a
                         -DHAS_ASM_LSE -I"$crt_src" )
        local pat size model lse_n=0
        for pat in cas swp ldadd ldclr ldeor ldset; do
            for size in 1 2 4 8 16; do
                for model in 1 2 3 4 5; do
                    [[ "$size" == "16" && "$pat" != "cas" ]] && continue
                    "$clang" "${asmflags[@]}" "${picflags[@]}" \
                        "-DL_${pat}" "-DSIZE=${size}" "-DMODEL=${model}" \
                        -c "$crt_src/aarch64/lse.S" \
                        -o "$vobj/lse-${pat}${size}-${model}.o"
                    lse_n=$((lse_n + 1))
                done
            done
        done
        if [[ "$lse_n" -ne 125 ]]; then
            echo "    compiler-rt: expected 125 lse.S variants, built $lse_n" >&2
            exit 1
        fi
        echo "    $variant: compiled $lse_n outline-atomics helpers (lse.S)"

        # Archive + symbol index.
        mkdir -p "$sysroot/lib"
        rm -f "$varchive"
        "$LLVM_PREFIX/bin/llvm-ar" rcs "$varchive" "$vobj"/*.o

        # Verify the binary128 soft-float builtins printf's vfprintf path needs are
        # defined in the archive — the toolchain-completeness gate. A sysroot with a
        # libc but no runtime links a static hello, but not printf.
        local defined sym fail=0
        defined="$("$LLVM_PREFIX/bin/llvm-nm" --defined-only "$varchive" 2>/dev/null)"$'\n'
        # The __aarch64_* entries are the W1u (#71) gate: with -moutline-atomics
        # on the userspace baseline, a missing helper is a link failure in every
        # pouch program that touches an atomic, so verify them here rather than
        # discovering it three build stages later.
        for sym in __addtf3 __subtf3 __multf3 __divtf3 __eqtf2 __extenddftf2 \
                   __trunctfdf2 __fixtfdi __floatditf \
                   __aarch64_cas1_acq_rel __aarch64_cas8_acq_rel \
                   __aarch64_swp4_rel __aarch64_ldadd8_acq_rel \
                   __aarch64_ldclr4_relax __aarch64_ldset2_acq; do
            case "$defined" in
                *" T $sym"$'\n'*) ;;
                *) echo "    compiler-rt: builtin $sym not defined in the archive" >&2
                   fail=1 ;;
            esac
        done
        if [[ "$fail" -ne 0 ]]; then
            echo "==> compiler-rt FAILED verification" >&2
            exit 1
        fi
    done
}

build_libsodium() {
    # Phase 6 (Pouch) sub-chunk 14 — build libsodium for aarch64-thylacine and
    # install it into the pouch sysroot as libsodium.a + headers. Per
    # POUCH-DESIGN.md §14 this proves the cross-toolchain by cross-compiling
    # a non-trivial real C library against pouch; the proving binary
    # /pouch-hello-sodium then runs a KAT round-trip in Thylacine.
    #
    # libsodium is portable C with autoconf-generated config — pouch has no
    # patch series for it (the OS-touching parts are getentropy(3) and
    # getrandom(2), already wired by sub-chunks 4 + 11). build_libsodium
    # supplies the HAVE_* macros and the version.h that ./configure would
    # normally generate, without running ./configure (autoconf cross-compile
    # on macOS for an unknown OS triple is fragile + slow). Source compiled
    # directly with pouch-clang into build/pouch/libsodium-obj/, archived
    # into build/sysroot/lib/libsodium.a, headers installed into
    # build/sysroot/include/. See docs/reference/84-pouch-libsodium.md.
    local sysroot="$BUILD_DIR/sysroot"
    local sodium_src="$REPO_ROOT/third_party/libsodium/src/libsodium"
    local sodium_obj="$BUILD_DIR/pouch/libsodium-obj"
    local clang="$LLVM_PREFIX/bin/clang"
    local archive="$sysroot/lib/libsodium.a"

    if [[ ! -f "$sodium_src/Makefile.am" ]]; then
        echo "==> libsodium: vendored source missing at $sodium_src" >&2
        exit 1
    fi

    echo "==> building libsodium 1.0.20 (aarch64-thylacine)"
    rm -rf "$sodium_obj"
    mkdir -p "$sodium_obj" "$sodium_obj/gen/sodium"

    # 1. Generate sodium/version.h from version.h.in. ./configure would
    #    AC_SUBST these four placeholders; pouch substitutes them by hand.
    #    SODIUM_LIBRARY_MINIMAL_DEF is empty for a non-MINIMAL build (we want
    #    the full API surface). The generated header is placed FIRST on the
    #    include path so it shadows the vendored .in.
    sed -e 's/@VERSION@/1.0.20/g' \
        -e 's/@SODIUM_LIBRARY_VERSION_MAJOR@/26/g' \
        -e 's/@SODIUM_LIBRARY_VERSION_MINOR@/2/g' \
        -e 's|@SODIUM_LIBRARY_MINIMAL_DEF@||g' \
        "$sodium_src/include/sodium/version.h.in" \
        > "$sodium_obj/gen/sodium/version.h"

    # 2. The compose-list. Curated from src/libsodium/Makefile.am
    #    (libsodium_la_SOURCES base + !HAVE_AMD64_ASM ref-salsa20 +
    #    !EMSCRIPTEN randombytes + !MINIMAL non-minimal arm).
    #    Excluded: x86 ASM (AESNI, SSE, AVX, sandy2x).
    #    INCLUDED since the AEAD-lever chunk: the ARMv8 crypto-extension
    #    sources (libarmcrypto_la). They need no +crypto -march — each TU
    #    self-arms via `#pragma clang attribute push(target("neon,crypto,
    #    aes"))` — and they are RUNTIME-gated: the per-primitive picker
    #    calls sodium_runtime_has_armcrypto(), which under HAVE_GETAUXVAL
    #    reads getauxval(AT_HWCAP) & (1<<3) — the Linux-compatible word
    #    the kernel publishes in the exec auxv from ID_AA64ISAR0. A CPU
    #    without the AES extensions (RPi4's A72) reports a clear bit and
    #    the soft implementation is picked, so the crypto-instruction TUs
    #    never execute there. Measured why: the on-device go-build cold
    #    window was 20.0 s of 20.7 s inside soft AEGIS-256 decrypt
    #    (~43 MB/s) while the M2's hardware AES sat idle behind the
    #    missing HWCAP gate.
    local sources=(
        crypto_aead/aegis128l/aead_aegis128l.c
        crypto_aead/aegis128l/aegis128l_soft.c
        crypto_aead/aegis128l/aegis128l_armcrypto.c
        crypto_aead/aegis256/aead_aegis256.c
        crypto_aead/aegis256/aegis256_soft.c
        crypto_aead/aegis256/aegis256_armcrypto.c
        crypto_aead/aes256gcm/aead_aes256gcm.c
        crypto_aead/aes256gcm/armcrypto/aead_aes256gcm_armcrypto.c
        crypto_aead/chacha20poly1305/aead_chacha20poly1305.c
        crypto_aead/xchacha20poly1305/aead_xchacha20poly1305.c
        crypto_auth/crypto_auth.c
        crypto_auth/hmacsha256/auth_hmacsha256.c
        crypto_auth/hmacsha512/auth_hmacsha512.c
        crypto_auth/hmacsha512256/auth_hmacsha512256.c
        crypto_box/crypto_box.c
        crypto_box/crypto_box_easy.c
        crypto_box/crypto_box_seal.c
        crypto_box/curve25519xchacha20poly1305/box_curve25519xchacha20poly1305.c
        crypto_box/curve25519xchacha20poly1305/box_seal_curve25519xchacha20poly1305.c
        crypto_box/curve25519xsalsa20poly1305/box_curve25519xsalsa20poly1305.c
        crypto_core/ed25519/core_ed25519.c
        crypto_core/ed25519/core_ristretto255.c
        crypto_core/ed25519/ref10/ed25519_ref10.c
        crypto_core/hchacha20/core_hchacha20.c
        crypto_core/hsalsa20/core_hsalsa20.c
        crypto_core/hsalsa20/ref2/core_hsalsa20_ref2.c
        crypto_core/salsa/ref/core_salsa_ref.c
        crypto_core/softaes/softaes.c
        crypto_generichash/blake2b/generichash_blake2.c
        crypto_generichash/blake2b/ref/blake2b-compress-ref.c
        crypto_generichash/blake2b/ref/blake2b-ref.c
        crypto_generichash/blake2b/ref/generichash_blake2b.c
        crypto_generichash/crypto_generichash.c
        crypto_hash/crypto_hash.c
        crypto_hash/sha256/cp/hash_sha256_cp.c
        crypto_hash/sha256/hash_sha256.c
        crypto_hash/sha512/cp/hash_sha512_cp.c
        crypto_hash/sha512/hash_sha512.c
        crypto_kdf/blake2b/kdf_blake2b.c
        crypto_kdf/crypto_kdf.c
        crypto_kdf/hkdf/kdf_hkdf_sha256.c
        crypto_kdf/hkdf/kdf_hkdf_sha512.c
        crypto_kx/crypto_kx.c
        crypto_onetimeauth/crypto_onetimeauth.c
        crypto_onetimeauth/poly1305/donna/poly1305_donna.c
        crypto_onetimeauth/poly1305/onetimeauth_poly1305.c
        crypto_pwhash/argon2/argon2-core.c
        crypto_pwhash/argon2/argon2-encoding.c
        crypto_pwhash/argon2/argon2-fill-block-ref.c
        crypto_pwhash/argon2/argon2.c
        crypto_pwhash/argon2/blake2b-long.c
        crypto_pwhash/argon2/pwhash_argon2i.c
        crypto_pwhash/argon2/pwhash_argon2id.c
        crypto_pwhash/crypto_pwhash.c
        crypto_pwhash/scryptsalsa208sha256/crypto_scrypt-common.c
        crypto_pwhash/scryptsalsa208sha256/nosse/pwhash_scryptsalsa208sha256_nosse.c
        crypto_pwhash/scryptsalsa208sha256/pbkdf2-sha256.c
        crypto_pwhash/scryptsalsa208sha256/pwhash_scryptsalsa208sha256.c
        crypto_pwhash/scryptsalsa208sha256/scrypt_platform.c
        crypto_scalarmult/crypto_scalarmult.c
        crypto_scalarmult/curve25519/ref10/x25519_ref10.c
        crypto_scalarmult/curve25519/scalarmult_curve25519.c
        crypto_scalarmult/ed25519/ref10/scalarmult_ed25519_ref10.c
        crypto_scalarmult/ristretto255/ref10/scalarmult_ristretto255_ref10.c
        crypto_secretbox/crypto_secretbox.c
        crypto_secretbox/crypto_secretbox_easy.c
        crypto_secretbox/xchacha20poly1305/secretbox_xchacha20poly1305.c
        crypto_secretbox/xsalsa20poly1305/secretbox_xsalsa20poly1305.c
        crypto_secretstream/xchacha20poly1305/secretstream_xchacha20poly1305.c
        crypto_shorthash/crypto_shorthash.c
        crypto_shorthash/siphash24/ref/shorthash_siphash24_ref.c
        crypto_shorthash/siphash24/ref/shorthash_siphashx24_ref.c
        crypto_shorthash/siphash24/shorthash_siphash24.c
        crypto_shorthash/siphash24/shorthash_siphashx24.c
        crypto_sign/crypto_sign.c
        crypto_sign/ed25519/ref10/keypair.c
        crypto_sign/ed25519/ref10/obsolete.c
        crypto_sign/ed25519/ref10/open.c
        crypto_sign/ed25519/ref10/sign.c
        crypto_sign/ed25519/sign_ed25519.c
        crypto_stream/chacha20/ref/chacha20_ref.c
        crypto_stream/chacha20/stream_chacha20.c
        crypto_stream/crypto_stream.c
        crypto_stream/salsa20/ref/salsa20_ref.c
        crypto_stream/salsa20/stream_salsa20.c
        crypto_stream/salsa2012/ref/stream_salsa2012_ref.c
        crypto_stream/salsa2012/stream_salsa2012.c
        crypto_stream/salsa208/ref/stream_salsa208_ref.c
        crypto_stream/salsa208/stream_salsa208.c
        crypto_stream/xchacha20/stream_xchacha20.c
        crypto_stream/xsalsa20/stream_xsalsa20.c
        crypto_verify/verify.c
        randombytes/internal/randombytes_internal_random.c
        randombytes/randombytes.c
        randombytes/sysrandom/randombytes_sysrandom.c
        sodium/codecs.c
        sodium/core.c
        sodium/runtime.c
        sodium/utils.c
        sodium/version.c
    )

    if [[ "${#sources[@]}" -lt 90 ]]; then
        echo "    libsodium: source list too short (${#sources[@]}) — list out of sync?" >&2
        exit 1
    fi

    # 3. Compile flags. The HAVE_* set mirrors what ./configure would AC_DEFINE
    #    for aarch64-thylacine: musl-style libc (1.2.5), clang 22.1, no x86
    #    ASM, ARMv8 crypto extension RUNTIME-gated (HAVE_ARMCRYPTO + the
    #    self-arming TUs above; picked only when AT_HWCAP reports AES),
    #    pthreads available. Notes on the POUCH-specific choices:
    #      - HAVE_MPROTECT / HAVE_MLOCK / HAVE_MADVISE NOT defined — pouch's
    #        sentinel returns ENOSYS for these; libsodium's sodium_mlock would
    #        try to call them and silently return -1, which is benign but
    #        defining them would mislead libsodium consumers about what it
    #        actually does.
    #      - HAVE_NANOSLEEP NOT defined — pouch's sentinel returns ENOSYS;
    #        libsodium uses it only on retry paths and busy-waits adequately.
    #        HAVE_CLOCK_GETTIME also NOT defined, but for a different reason
    #        since the clock seam was wired (0xFFFF -> SYS_CLOCK_GETTIME=75):
    #        it is now DEFINABLE — a separate small lift, deliberately not
    #        taken with the AEAD chunk (libsodium only uses it on non-default
    #        entropy paths).
    #      - HAVE_GETPID defined — getpid() in pouch returns -1 (sentinel
    #        ENOSYS); libsodium uses it only for fork-detection in the
    #        internal_random path (not the default sysrandom path), where the
    #        -1 value harmlessly never matches a "new" pid.
    #      - HAVE_GETRANDOM + HAVE_GETENTROPY defined — sub-chunks 4 + 11
    #        wired both. The randombytes_sysrandom path picks the getentropy
    #        branch first; both reach the kernel through SYS_GETRANDOM.
    #      - HAVE_CATCHABLE_ABRT / HAVE_CATCHABLE_SEGV NOT defined — pouch's
    #        sigaction surface doesn't support SIGABRT / SIGSEGV (v1.0); the
    #        macros are unused by libsodium 1.0.20 source anyway.
    #      - CONFIGURED=1 — kills the "compiled by an undocumented method"
    #        warning in private/common.h that fires when ./configure didn't
    #        emit a config.h.
    #      - SODIUM_STATIC — expands SODIUM_EXPORT to nothing (no
    #        visibility attribute needed for a static-archive build).
    local cflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a -moutline-atomics
                   -std=gnu11 -O2 -fno-pic -fomit-frame-pointer
                   -fno-stack-protector
                   # -nostdlibinc (NOT -nostdinc): the armcrypto TUs include
                   # the COMPILER-provided <arm_neon.h>; musl's headers still
                   # take priority via the -isystem (the compiler-rt idiom).
                   -nostdlibinc -isystem "$sysroot/include"
                   -I"$sodium_obj/gen/sodium"
                   -I"$sodium_src/include"
                   -I"$sodium_src/include/sodium"
                   -D_GNU_SOURCE=1
                   -DCONFIGURED=1
                   -DSODIUM_STATIC=1
                   -DNATIVE_LITTLE_ENDIAN=1
                   -DHAVE_TI_MODE=1
                   -DHAVE_C_VARARRAYS=1
                   -DHAVE_INTTYPES_H=1
                   -DHAVE_STDINT_H=1
                   -DHAVE_SYS_MMAN_H=1
                   -DHAVE_SYS_PARAM_H=1
                   -DHAVE_SYS_RANDOM_H=1
                   -DHAVE_SYS_AUXV_H=1
                   -DHAVE_ARMCRYPTO=1
                   -DHAVE_PTHREAD=1
                   -DHAVE_WEAK_SYMBOLS=1
                   -DHAVE_C11_MEMORY_FENCES=1
                   -DHAVE_GCC_MEMORY_FENCES=1
                   -DHAVE_ATOMIC_OPS=1
                   -DHAVE_INLINE_ASM=1
                   -DHAVE_MMAP=1
                   -DHAVE_RAISE=1
                   -DHAVE_SYSCONF=1
                   -DHAVE_GETRANDOM=1
                   -DHAVE_GETENTROPY=1
                   -DHAVE_LINUX_COMPATIBLE_GETRANDOM=1
                   -DHAVE_GETPID=1
                   -DHAVE_GETAUXVAL=1
                   -DHAVE_POSIX_MEMALIGN=1
                   -DHAVE_EXPLICIT_BZERO=1
                   -Wno-unknown-pragmas -Wno-unused-function )

    local n=0 base obj
    for f in "${sources[@]}"; do
        if [[ ! -f "$sodium_src/$f" ]]; then
            echo "    libsodium: source $f missing from the vendored tree" >&2
            exit 1
        fi
        base="${f%.c}"
        obj="$sodium_obj/${base//\//-}.o"
        "$clang" "${cflags[@]}" -c "$sodium_src/$f" -o "$obj"
        n=$((n + 1))
    done
    echo "    compiled $n objects"

    # 4. Archive + symbol index.
    rm -f "$archive"
    "$LLVM_PREFIX/bin/llvm-ar" rcs "$archive" "$sodium_obj"/*.o

    # 5. Install the public headers into the sysroot. sodium.h is the umbrella
    #    header; sodium/*.h is the per-primitive subset; the generated
    #    sodium/version.h is installed from $sodium_obj/gen.
    mkdir -p "$sysroot/include/sodium"
    cp "$sodium_src/include/sodium.h" "$sysroot/include/sodium.h"
    local h
    for h in "$sodium_src/include/sodium/"*.h; do
        cp "$h" "$sysroot/include/sodium/$(basename "$h")"
    done
    cp "$sodium_obj/gen/sodium/version.h" "$sysroot/include/sodium/version.h"

    # 6. Verify the archive contains the symbols pouch-hello-sodium will use.
    #    These pin the cross-build's correctness: a missing primary symbol
    #    would surface a vendor / source-list drift before /pouch-hello-sodium
    #    even links.
    local defined sym fail=0
    defined="$("$LLVM_PREFIX/bin/llvm-nm" --defined-only "$archive" 2>/dev/null)"$'\n'
    for sym in sodium_init randombytes_buf \
               crypto_aead_xchacha20poly1305_ietf_encrypt \
               crypto_aead_xchacha20poly1305_ietf_decrypt \
               crypto_hash_sha256 \
               crypto_generichash \
               crypto_sign_keypair crypto_sign_detached crypto_sign_verify_detached \
               sodium_version_string; do
        case "$defined" in
            *" T $sym"$'\n'*) ;;
            *) echo "    libsodium: symbol $sym not defined in the archive" >&2
               fail=1 ;;
        esac
    done
    if [[ "$fail" -ne 0 ]]; then
        echo "==> libsodium FAILED verification" >&2
        exit 1
    fi
}

build_stratumd() {
    # Phase 6 (Pouch) sub-chunk 15 — cross-compile stratumd against the
    # pouch sysroot. The first real non-trivial daemon ported via pouch;
    # exercises stratumd's POSIX + GNU surface (threads, sockets, file I/O,
    # signals) on Thylacine's musl-based libc. Per POUCH-DESIGN.md section 14
    # row 15 + section 10 (the per-OS arms pattern): stratumd stays ~99%
    # portable POSIX with a thin Thylacine arm in peer_creds.c (the new
    # `__thylacine__` branch landed on the Stratum side).
    #
    # Source: $STRATUM_SRC, else the checkout at ~/projects/stratum
    # (tools/stratum-src.sh). Build dir:
    # $BUILD_DIR/pouch/stratumd-cmake. Output binary: $BUILD_DIR/pouch/
    # stratumd-cmake/src/cmd/stratumd/stratumd, copied alongside the pouch
    # hello binaries under $BUILD_DIR/pouch/progs/ for the ramfs step.
    #
    # Configure flags:
    #   -DCMAKE_TOOLCHAIN_FILE     pouch cross-toolchain (defines
    #                              __thylacine__, _GNU_SOURCE, drives pouch-ld).
    #   -DSTM_ENABLE_PQ=OFF        liboqs not cross-compiled for pouch at v1.0.
    #   -DSTM_ENABLE_IOURING=OFF   io_uring is Linux-only; explicit-off
    #                              avoids the pkg_check_modules probe.
    #   -DSTM_ENABLE_LIBAIO=OFF    libaio likewise Linux-only.
    #   -DSTM_BUILD_TESTS=OFF      tests need a host harness that doesn't exist
    #                              on Thylacine; the cross build only ships the
    #                              stratumd binary.
    #   -DSTM_BUILD_FUZZERS=OFF    libFuzzer not cross-compiled.
    #   -DSTM_WERROR=OFF           pouch's clang flags + musl headers surface
    #                              warnings the upstream Stratum tree hasn't
    #                              hit; cross-compile is best-effort on
    #                              warning hygiene at v1.0.
    #
    # The Stratum source is consumed READ-ONLY from $STRATUM_SRC; no in-tree
    # changes are written. The Stratum-side `__thylacine__` arm in
    # peer_creds.c + the STM_PLATFORM_THYLACINE detection in CMakeLists.txt
    # live on the Stratum repo's `main` (a coordination artifact records the
    # integration; see Stratum's
    # docs/session-handoff-2026-05-24-thylacine-pouch-arm.md).
    local sysroot="$BUILD_DIR/sysroot"
    local stratum_src; stratum_src="$(stratum_src_dir)"
    local stratumd_build="$BUILD_DIR/pouch/stratumd-cmake"
    local progs_out="$BUILD_DIR/pouch/progs"
    local toolchain="$REPO_ROOT/cmake/Toolchain-aarch64-pouch.cmake"
    local readelf="$LLVM_PREFIX/bin/llvm-readelf"

    stratum_src_ok "$stratum_src" stratumd || exit 1
    if [[ ! -f "$stratum_src/CMakeLists.txt" ]]; then
        echo "==> stratumd: $stratum_src/CMakeLists.txt missing" >&2
        exit 1
    fi
    if [[ ! -f "$sysroot/lib/libc.a" || ! -f "$sysroot/lib/libsodium.a" ]]; then
        echo "==> stratumd: sysroot incomplete (libc.a or libsodium.a missing)" >&2
        echo "    run 'tools/build.sh sysroot' first" >&2
        exit 1
    fi

    echo "==> building stratumd (aarch64-thylacine) from $stratum_src"
    # Incremental: keep $stratumd_build across runs so CMake's cache +
    # ninja/make's dep tracking skip unchanged objects. The first build
    # is ~2-3 minutes; incremental on a no-source-change rebuild is <5s.
    stratum_build_dir_fits "$stratumd_build" "$stratum_src"
    mkdir -p "$stratumd_build" "$progs_out"

    # Configure with the pouch toolchain. CMake's tool-probes (compiler,
    # threads) are short-circuited by the toolchain file's
    # CMAKE_C_COMPILER_WORKS + the synthesized Threads::/PkgConfig::LIBSODIUM
    # IMPORTED targets in Stratum's CMakeLists.txt's STM_PLATFORM_THYLACINE
    # branch.
    cmake -S "$stratum_src" -B "$stratumd_build" \
        -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
        -DLLVM_PREFIX="$LLVM_PREFIX" -DLLD_PREFIX="$LLD_PREFIX" \
        -DCMAKE_BUILD_TYPE=Release \
        -DSTM_ENABLE_PQ=OFF \
        -DSTM_ENABLE_IOURING=OFF \
        -DSTM_ENABLE_LIBAIO=OFF \
        -DSTM_BUILD_TESTS=OFF \
        -DSTM_BUILD_FUZZERS=OFF \
        -DSTM_WERROR=OFF \
        -DSTRATUM_BUILD_TESTING_HOOKS=OFF

    cmake --build "$stratumd_build" --target stratumd -j"$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"

    local binary="$stratumd_build/src/cmd/stratumd/stratumd"
    if [[ ! -f "$binary" ]]; then
        echo "==> stratumd: build did not produce $binary" >&2
        exit 1
    fi

    # Verify the layout the kernel ELF loader requires: ET_EXEC, no
    # PT_DYNAMIC. Matches build_pouch_progs's verification.
    local elf_hdr elf_phdrs
    elf_hdr="$("$readelf" -h "$binary")"
    elf_phdrs="$("$readelf" -l "$binary")"
    case "$elf_hdr" in
        *"Type:"*EXEC*) ;;
        *) echo "    stratumd: not ET_EXEC — kernel/elf.c would reject it" >&2
           exit 1 ;;
    esac
    case "$elf_phdrs" in
        *DYNAMIC*) echo "    stratumd: has PT_DYNAMIC — kernel/elf.c would reject it" >&2
                   exit 1 ;;
    esac

    cp "$binary" "$progs_out/stratumd"
    echo "==> stratumd built: $progs_out/stratumd ($(wc -c < "$progs_out/stratumd" | tr -d ' ') bytes, ET_EXEC, static)"
    ledger "stratumd: BUILT (links the pouch libc -- a stale sysroot would ship a stale ABI here)"
    # The external Stratum source is the one build input no artifact hash
    # enumerates, so two images can ship different stratumd while every
    # recorded hash matches. Observed 2026-10-06: two trees with an IDENTICAL
    # .config (4fcc788d6be38b80) and the same base commit, where one image's
    # stratumd lacked the session-DEK leases -- which failed joey's D7
    # overlapping-login probe with `install-dek ... result=err:eaccess` and was
    # found only by reading both CMakeCache.txt files by hand. Recording only:
    # the pin travels with the build instead of needing archaeology. Artifact
    # hashes identify OUTPUTS; they do not enumerate external INPUTS.
    local stratum_head stratum_dirty
    if stratum_head="$(git -C "$stratum_src" rev-parse --short HEAD 2>/dev/null)"; then
        if [[ -n "$(git -C "$stratum_src" status --porcelain 2>/dev/null)" ]]; then
            stratum_dirty=YES
        else
            stratum_dirty=no
        fi
        ledger "stratumd: built from $stratum_src @$stratum_head (dirty: $stratum_dirty)"
    else
        # An ABSENT line would read as "no external input", which is the wrong
        # reading -- say the commit could not be identified instead.
        ledger "stratumd: built from $stratum_src (NOT A GIT REPO -- commit unidentifiable)"
    fi
}

build_stratum_host_tools() {
    # Phase 6 (Pouch) sub-chunk 16b-beta + 16c. Native host build of the
    # three Stratum CLI tools we drive at build time:
    #   stratum-mkfs   — formats a fresh pool (16b-beta)
    #   stratumd       — runs as a transient 9P server during populate (16c)
    #   stratum-fs     — 9P CLI client used to copy boot corpus into pool (16c)
    # These are NOT the pouch cross-builds (those ship in the ramfs); this
    # builds the host-native binaries that tools/build.sh orchestrates to
    # produce a pre-populated pool.img before QEMU boots.
    #
    # Build dir: $BUILD_DIR/host-stratum. Configured for the host's native
    # platform (Darwin on the dev box; Linux for CI). Disables PQ + io_uring
    # + libaio + tests + fuzzers to keep configuration fast (~10s) and
    # the build small (~30s cold for all three targets).
    local stratum_src; stratum_src="$(stratum_src_dir)"
    local host_build="$BUILD_DIR/host-stratum"
    local mkfs_bin="$host_build/src/cmd/stratum-mkfs/stratum-mkfs"
    local stratumd_bin="$host_build/src/cmd/stratumd/stratumd"
    local stratum_fs_bin="$host_build/src/cmd/stratum-fs/stratum-fs"

    stratum_src_ok "$stratum_src" "stratum host tools" || exit 1

    echo "==> building stratum host tools (mkfs + stratumd + stratum-fs) from $stratum_src"
    stratum_build_dir_fits "$host_build" "$stratum_src"
    mkdir -p "$host_build"
    # No --toolchain — use the host's default compiler. The host tools
    # run on Darwin/Linux x86_64/arm64, not on Thylacine.
    rm -f "$host_build/.complete"
    cmake -S "$stratum_src" -B "$host_build" \
        -DCMAKE_BUILD_TYPE=Release \
        -DSTM_ENABLE_PQ=OFF \
        -DSTM_ENABLE_IOURING=OFF \
        -DSTM_ENABLE_LIBAIO=OFF \
        -DSTM_BUILD_TESTS=OFF \
        -DSTM_BUILD_FUZZERS=OFF \
        -DSTM_WERROR=OFF \
        -DSTRATUM_BUILD_TESTING_HOOKS=OFF \
        > /dev/null

    cmake --build "$host_build" \
        --target stratum-mkfs stratumd stratum-fs \
        -j"$(sysctl -n hw.ncpu 2>/dev/null || echo 4)" > /dev/null

    local missing=""
    [[ -f "$mkfs_bin" ]]       || missing="$missing stratum-mkfs"
    [[ -f "$stratumd_bin" ]]   || missing="$missing stratumd"
    [[ -f "$stratum_fs_bin" ]] || missing="$missing stratum-fs"
    if [[ -n "$missing" ]]; then
        echo "==> stratum host tools: build did not produce:$missing" >&2
        exit 1
    fi
    touch "$host_build/.complete"
    echo "==> stratum host tools built: $mkfs_bin, $stratumd_bin, $stratum_fs_bin"
}

# Backward-compat alias: any caller using the old name still works.
build_stratum_mkfs_host() { build_stratum_host_tools "$@"; }

# pool_size_mb <n>M|<n>G: in MiB. 1 TiB is more than anybody has tried.
pool_size_mb() {
    local mb=0
    if [[ "$1" =~ ^[1-9][0-9]{0,6}[MG]$ ]]; then
        mb="${1%[MG]}"
        [[ "$1" != *G ]] || mb=$(( mb * 1024 ))
    fi
    if (( mb < 1 || mb > 1048576 )); then
        echo "==> THYLACINE_POOL_SIZE is a number with M or G behind it, up to 1024G, and not '$1'" >&2
        return 1
    fi
    echo "$mb"
}
# The stage directory populate_stratum_pool bakes for data chunk NAME, printed
# only when it will be baked. The pool's size and the populate blocks both ask
# it, so the size counts every data stage the populate puts.
pool_data_stage() {
    local d
    case "$1" in
        quake)      d="$BUILD_DIR/quake/stage"
                    [[ "${THYLACINE_BAKE_QUAKE:-1}" == "1" && -f "$d/id1/pak0.pak" ]] ;;
        duke3d)     d="$BUILD_DIR/duke3d/stage"
                    [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" && "${THYLACINE_BAKE_DUKE3D:-1}" == "1" && -f "$d/DUKE3D.GRP" ]] ;;
        tombraider) d="$BUILD_DIR/tombraider/stage"
                    [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" && "${THYLACINE_BAKE_TOMBRAIDER:-1}" == "1" && -f "$d/TOMB.EXE" ]] ;;
        webkit)     d="$BUILD_DIR/webkit/stage"
                    [[ "${THYLACINE_BAKE_WEBKIT:-0}" == "1" && -f "$d/jsc" ]] ;;
        fonts)      d="$BUILD_DIR/pouch/fonts/stage"    # fontconfig's runtime and faces, for its two users
                    [[ "${THYLACINE_BAKE_LIBS:-0}" == "1" || ( "${THYLACINE_BAKE_WEBKIT:-0}" == "1" && -f "$BUILD_DIR/webkit/stage/boosty" ) ]] \
                        && [[ -x "$d/usr/bin/fc-match" ]] ;;
        vivarium)   d="$BUILD_DIR/vivarium"    # test containers, for the boot probes and the gates
                    [[ "$first_start" != ON && -d "$d/probe/rootfs" ]] ;;
        *)          echo "pool_data_stage: unknown chunk $1" >&2; return 2 ;;
    esac && echo "$d"
}
POOL_DATA_CHUNKS="quake duke3d tombraider webkit fonts vivarium"

# disk_of <path in the guest's tree>: which of the two disks a bake writes it to: the system's, which nobody
# writes to again, or the pool, which is the person's (docs/SYSTEM-DISK-DESIGN.md 2). Both have the directories
# that are above something of each. A path that is not known here ends the build: a system file that lands in the
# pool stays there when the system is brought up to date, and hides the newer one.
disk_of() {
    case "$1/" in
        /lib/|/etc/|/thylacine-version/)                        echo "system pool" ;;  # the pool's says what made it
        /lib/aurora/*)                                          echo pool ;;           # aurora writes its config
        /lib/pouch-links/*)                                     echo pool ;;           # a boot probe sets a link's times
        /goroot/*|/lib/*|/manual/*|/deck/*|/etc/ssl/*)          echo system ;;
        /tmp/|/var/*|/etc/fonts/*|/usr/*|/clade/*|/storm/*|/go-cache/*|/go4c/*|/chase-w2/) echo pool ;;
        /quake/*|/duke3d/*|/tombraider/*|/webkit/*|/vivarium/*|/test.png/|/test-large.png/|/test.jpg/) echo pool ;;
        *) echo "==> tools/build.sh: no disk is named for $1 (disk_of)" >&2; return 1 ;;
    esac
}

build_stratum_pool_fixture() {
    # Phase 6 (Pouch) sub-chunk 16b-beta. Generates the boot system pool
    # fixture that QEMU mounts as a second virtio-blk-device at boot. The
    # fixture lives at $BUILD_DIR/fixtures/{pool.img,system.key}; the
    # pool.img is fed to QEMU verbatim via -drive (file=...,format=raw),
    # the keyfile is copied into the ramfs at bin/system.key
    # (per the K1 initramfs-literal-key boot decision; sub-chunk 16b-design
    # commit e82e945).
    #
    # We regenerate the fixture each time tools/build.sh kernel runs IF
    # it's missing OR if stratum-mkfs has been rebuilt newer than the
    # fixture. Stable across reruns when nothing's changed (the pool's
    # contents are deterministic modulo the UUID seed which stratum-mkfs
    # derives from time + pid — but the boot-side mount doesn't depend
    # on the UUID, so regenerating across builds is harmless).
    #
    # Size: 64 MiB. Matches stratum-mkfs's DEFAULT_DEVICE_BYTES, large
    # enough for the bootstrap pool + a single root inode with comfortable
    # headroom for tiny FS test writes.
    local stratum_src; stratum_src="$(stratum_src_dir)"
    local host_build="$BUILD_DIR/host-stratum"
    local mkfs_bin="$host_build/src/cmd/stratum-mkfs/stratum-mkfs"
    local fixtures="$BUILD_DIR/fixtures"
    local pool_img="$fixtures/pool.img" system_img="$fixtures/system.img"
    local keyfile="$fixtures/system.key" system_key="$fixtures/system-disk.key"

    # 16c: also need stratumd + stratum-fs for the populate step at the
    # bottom. Rebuild all three host tools if any is missing OR if a Stratum
    # source file is newer than the built stratumd (stratum_host_tools_stale).
    local host_stratumd="$host_build/src/cmd/stratumd/stratumd"
    local host_stratum_fs="$host_build/src/cmd/stratum-fs/stratum-fs"

    # PRESERVE mode: if THYLACINE_MKFS_PRESERVE=1 AND the five files
    # already exist, skip regeneration entirely. The bytes from the
    # prior build are reused verbatim. This is the only way to get
    # FULL byte-identical pool content across builds (--seed alone
    # pins UUIDs but not the libsodium-randomized keyfile + per-run
    # nonces). Use case: after a build that triggers a content-
    # sensitive bug, save the two images, the two keys and the version text, and re-run with
    # PRESERVE=1 to get byte-perfect reproduction. It runs no host
    # tool, so it is decided before they are checked and needs no
    # Stratum source. With only some of them there, one was asked to be
    # kept that a bake would delete: that is refused.
    local kept=0 kept_file
    for kept_file in "$pool_img" "$keyfile" "$system_img" "$system_key" "$fixtures/system-disk.version"; do
        [[ ! -f "$kept_file" ]] || kept=$((kept + 1))
    done
    if [[ "${THYLACINE_MKFS_PRESERVE:-0}" == "1" && "$kept" != 0 && "$kept" != 5 ]]; then
        echo "==> stratum pool fixture: THYLACINE_MKFS_PRESERVE=1, and $fixtures has $kept of the 5 files of one bake" >&2
        echo "    (pool.img, system.key, system.img, system-disk.key, system-disk.version). Nothing was touched: a bake" >&2
        echo "    makes all five anew, so move away what you want to keep, or go without THYLACINE_MKFS_PRESERVE." >&2
        return 1
    fi
    if [[ "${THYLACINE_MKFS_PRESERVE:-0}" == "1" && "$kept" == 5 ]]; then
        echo "==> stratum pool fixture: PRESERVED (THYLACINE_MKFS_PRESERVE=1; $(wc -c < "$pool_img" | tr -d ' ') bytes pool.img, $(wc -c < "$keyfile" | tr -d ' ') bytes system.key from prior build)"
        ledger "pool.img + system.key: PRESERVED (THYLACINE_MKFS_PRESERVE=1; the existing key is kept -- rebuild the ramfs to re-bake it)"
        return 0
    fi

    if stratum_host_tools_stale; then
        build_stratum_host_tools
    fi

    mkdir -p "$fixtures"

    # SEED mode: if THYLACINE_MKFS_SEED is set, pass it through to
    # stratum-mkfs's --seed flag. Pins UUID derivation across runs
    # (but does NOT pin the full pool bytes -- see PRESERVE above
    # for that). Auto-generate a fresh seed if not set, so EVERY
    # build records its seed in the log -- if any build triggers a
    # bug, the log captures the seed for forensic re-runs.
    local mkfs_seed="${THYLACINE_MKFS_SEED:-}"
    if [[ -z "$mkfs_seed" ]]; then
        # Auto-generate: 16 random hex chars from /dev/urandom. Stays
        # within stratum-mkfs's parse_hex64 bound.
        mkfs_seed="0x$(od -An -N8 -tx8 /dev/urandom | tr -d ' \n')"
    fi
    # A seed gives a pool its identity, so the system's disk has another one.
    local seed_digits="${mkfs_seed#0[xX]}" system_seed
    [[ "$seed_digits" =~ ^[0-9a-fA-F]{1,16}$ ]] || { echo "==> THYLACINE_MKFS_SEED=$mkfs_seed is no number of up to 16 hexadecimal digits" >&2; exit 2; }
    system_seed="$(printf '0x%016x' $(( 16#$seed_digits ^ 1 )))"
    # The image's own choice, never the build machine's: mkfs's default asks the
    # processor it runs on, and the pool is read on another one.
    local mkfs_cipher="${THYLACINE_MKFS_CIPHER:-aegis256}"
    # A person's own has the one that the Mac app gives it (docs/SYSTEM-DISK-DESIGN.md 7.2).
    local own_cipher="$mkfs_cipher"
    [[ "$first_start" != ON ]] || own_cipher=xchacha20-siv
    echo "==> stratum pool fixture: cipher=$own_cipher, seed=$mkfs_seed, the system disk's $system_seed (set THYLACINE_MKFS_SEED=<hex64> to pin, THYLACINE_MKFS_PRESERVE=1 to reuse existing files)"

    # Reproducible regenerate: blow away existing files so stratum-mkfs
    # doesn't reuse the previous keyfile (which would otherwise mismatch
    # if the pool size or schema changed across builds).
    rm -f "$pool_img" "$keyfile" "$system_img" "$system_key" "$fixtures/system-disk.version"
    # There from here to the bake's last act: with it, nothing here is whole (whole_bake).
    : > "$fixtures/system-disk.version.new"

    # A-3: PRINCIPAL_SYSTEM == GID_SYSTEM == 4294967294 == (u32)-2. The root
    # inode (mkfs --root-uid/-gid) AND every baked file (stratumd
    # --bake-owner-uid below) are stamped SYSTEM-owned, so the boot chain
    # (PRINCIPAL_SYSTEM) owns the whole baked tree once the OS enforces dev9p
    # rwx (A-3b) -- otherwise joey-as-other cannot create in the root -> brick.
    local bake_owner=4294967294
    # Stage 4b/4c: a baked Go GOROOT (~109 MB tree) + an on-device `go build`
    # needs a real dev pool. The default bootstrap pool stays 64 MiB; the GOROOT
    # bake grows to 1 GiB so a from-cold build (which compiles all of stdlib into
    # $WORK and writes a native /go-cache) does not ENOSPC -- the 256 MiB pool
    # filled mid-build, truncating the last _pkg_.a -> the linker's `not package
    # main`. Keyed on the staged GOROOT existing (build_go_goroot -- default-on
    # since Stage 6; THYLACINE_BAKE_GOROOT=0 opts out and removes the stage).
    # The data stages ride every flavour: 64M of bootstrap headroom plus each
    # staged chunk at four times its size (the measured ~3.3x bake amplification,
    # rounded up). Before this the 64M base counted none of them and only the
    # GOROOT bake's 2560M covered them, so a THYLACINE_BAKE_GOROOT=0 bake with
    # the viv bundles staged failed `put /vivarium` with ENOSPC.
    local data_kb=0 chunk stage
    for chunk in $POOL_DATA_CHUNKS; do
        stage="$(pool_data_stage "$chunk")" || continue
        data_kb=$(( data_kb + $(du -sk "$stage" | cut -f1) ))
    done
    local pool_size="$(( 64 + data_kb * 4 / 1024 ))M"
    # CL-4b: the device toolchain (/clade) is ~375M staged (CL-5 made it THREE
    # multicall copies -- clang++/ld.lld/clang -- plus resource headers and the
    # sysroot); at ~3.3x bake amplification that is ~1.25 GiB before a single
    # on-device compile. Add the CL-5 build storm's own churn (35 objects + a
    # linked make, written into /storm/out) and a clade gate needs ~3 GiB.
    # Stacks with GOROOT if both on.
    local bake_clade=0
    if [[ "${THYLACINE_BAKE_CLADE:-0}" == "1" && -d "$BUILD_DIR/clade/stage/bin" ]]; then
        bake_clade=1
    fi
    # #101's sibling (detect-and-instruct, BUILD-CONFIG-DESIGN.md 5.3): the flag
    # is SET but no toolchain is staged, so this pool is being minted WITHOUT
    # /clade -- exactly the silent gap that costs a weekend. Name the remedy.
    if [[ "${THYLACINE_BAKE_CLADE:-0}" == "1" && "$bake_clade" != "1" ]]; then
        echo "==> WARNING: THYLACINE_BAKE_CLADE=1 but no toolchain is staged --"
        echo "    minting this pool WITHOUT /clade (the on-device C/C++ toolchain)."
        forage_hint clade "the Clade toolchain" "$BUILD_DIR/clade/stage/bin"
    fi
    local bake_goroot=0
    if [[ "${THYLACINE_BAKE_GOROOT:-1}" == "1" && -d "$BUILD_DIR/go/goroot" ]]; then
        bake_goroot=1
    fi
    if [[ "$bake_goroot" == "1" ]]; then
        # Sized against MEASURED consumption (2026-07-03, task #39): the bake
        # itself uses ~575M for ~170M logical (~3.3x FS amplification) and the
        # boot's go4c build + suite burned the ~960M that remained free in a
        # 1536M pool (~6x on fsync-less small-write churn -- CoW garbage only a
        # commit sweeps). 2560M = bake + boot-at-6x + margin. The REAL fix is
        # commit-on-allocation-pressure (task #39, the P1.2 write-amp lever);
        # this is capacity so the gate boot isn't hostage to it.
        (( ${pool_size%M} >= 2560 )) || pool_size="2560M"
    fi
    if [[ "$bake_clade" == "1" ]]; then
        # clade-only -> 3072M; stacked with GOROOT (2560M) -> 5120M.
        local clade_mb=3072
        [[ "$bake_goroot" == "1" ]] && clade_mb=5120
        (( ${pool_size%M} >= clade_mb )) || pool_size="${clade_mb}M"
    fi
    # B-3: the library tests stage ~200 MiB (~660 MiB at the 3.3x bake
    # amplification above) and write their own scratch files when they run.
    if [[ "${THYLACINE_BAKE_LIBS:-0}" == "1" && -d "$BUILD_DIR/pouch/lib-tests/stage" ]]; then
        pool_size="$(( ${pool_size%M} + 1024 ))M"
    fi
    # A pool cannot grow, so one that is somebody's for good is made large at once: what nobody has written
    # takes no room on the host. The size asked for has to hold the bake.
    if [[ -n "${THYLACINE_POOL_SIZE:-}" ]]; then
        local asked_mb
        asked_mb="$(pool_size_mb "$THYLACINE_POOL_SIZE")" || exit 1
        if (( asked_mb < ${pool_size%M} )); then
            echo "==> THYLACINE_POOL_SIZE=$THYLACINE_POOL_SIZE is too small: this bake takes a pool of $pool_size" >&2
            exit 1
        fi
        pool_size="${asked_mb}M"
    fi
    # #101: the SILENT-DESTRUCTION warning. This function is reached by every
    # `build.sh kernel` (build_kernel calls it) as well as `build.sh pool`, so
    # any harness that builds before testing re-mints pool.img from the AMBIENT
    # environment. A staged clade with the flag unset therefore does not merely
    # skip the bake -- it DESTROYS an existing clade pool, and the next clade
    # run then boots a pool whose toolchain is silently gone. That is one half
    # of #101 (the other, "requested but did not land", is verified after the
    # populate); it cannot be an error, because a deliberate small-pool rebuild
    # is legitimate, but it must never again be silent.
    if [[ "$bake_clade" != "1" && -d "$BUILD_DIR/clade/stage/bin" ]]; then
        echo "==> WARNING: a clade toolchain is staged at $BUILD_DIR/clade/stage but"
        echo "    THYLACINE_BAKE_CLADE is not 1, so this pool is being minted WITHOUT"
        echo "    /clade -- replacing any clade-baked pool.img. Re-bake with"
        echo "    THYLACINE_BAKE_CLADE=1 before any clade/GL gate. (#101)"
    fi
    # #139: the STALE-STAGE warning -- the #101 check's blind spot. #101 verifies
    # that /clade LANDED in the pool; it cannot see whether what landed is
    # CURRENT. `stage_clade` is reachable only as the explicit `stage-clade`
    # subcommand, never from `build.sh all`, so a rebuilt binary in build/clade/gl
    # does not reach build/clade/stage on its own -- the pool then re-mints
    # faithfully around the PREVIOUS binary and every ledger line is green.
    #
    # That is not hypothetical: the #139 GL gate failed 3/3 on a gl-sdl-prove
    # 27 minutes older than the fix under test, and the failure looked exactly
    # like a real defect in the change. Both halves of the trap have now been
    # paid for once (#120 for /clade broadly, #139 for gl-sdl-prove), which is
    # twice too many for something a timestamp comparison can say out loud.
    # Checked for EVERY staged GL binary, not just the one that caught it: the
    # trap is a property of the staging step, so a name-by-name check would go
    # quiet again the moment a binary is added -- which tyr-glquake then was.
    if [[ "$bake_clade" == "1" ]]; then
        local staleb
        for staleb in gl-sdl-prove osmesa-prove virgl-prove tyr-glquake; do
            [[ -f "$BUILD_DIR/clade/gl/$staleb" ]] || continue
            if [[ "$BUILD_DIR/clade/gl/$staleb" -nt \
                  "$BUILD_DIR/clade/stage/bin/$staleb" ]]; then
                echo "==> WARNING: build/clade/gl/$staleb is NEWER than the staged"
                echo "    copy, so this pool will bake the PREVIOUS binary and the GL"
                echo "    gate will test code you did not build. Run:"
                echo "        tools/build.sh stage-clade"
                echo "    then re-bake. (#139; build.sh all never re-stages /clade)"
                echo "    (This compares MTIME, deliberately: a content check would"
                echo "     mean stripping a ~145 MB binary on every pool bake. So a"
                echo "     rebuild from unchanged sources trips it too -- conservative"
                echo "     and loud is the right posture for a warning, but confirm"
                echo "     with a strip+shasum before assuming the bytes moved.)"
            fi
        done
    fi
    # The system's disk is written once, here, and holds the staged trees at the same four times their size.
    local system_kb=0
    for stage in "$REPO_ROOT/docs/manual" "$REPO_ROOT/usr/lantern/deck" "$BUILD_DIR/shcompat" "$BUILD_DIR/pouch/lib-tests/stage/lib"; do
        [[ ! -d "$stage" ]] || system_kb=$(( system_kb + $(du -sk "$stage" | cut -f1) ))
    done
    [[ "$bake_goroot" != 1 ]] || system_kb=$(( system_kb + $(du -sk "$BUILD_DIR/go/goroot" | cut -f1) ))
    local system_size="$(( 64 + system_kb * 4 / 1024 ))M"
    disk_floor_check "the pool generate ($pool_img, size=$pool_size)"
    echo "==> generating stratum pool fixture ($pool_img, system.key, size=$pool_size)"
    # Two pools with a key each: the system's is the same for everybody, the other one is to become its owner's.
    make_pool() {
        "$mkfs_bin" "$1" --size "$2" --keyfile "$3" --cipher "$4" --seed "$5" \
            --root-uid "$bake_owner" --root-gid "$bake_owner" > "$fixtures/mkfs.log" 2>&1 && [[ -f "$1" && -f "$3" ]] \
            || { echo "==> stratum-mkfs made no ${1##*/} with its key:" >&2; cat "$fixtures/mkfs.log" >&2; return 1; }
    }
    make_pool "$pool_img" "$pool_size" "$keyfile" "$own_cipher" "$mkfs_seed" || exit 2
    make_pool "$system_img" "$system_size" "$system_key" "$mkfs_cipher" "$system_seed" || exit 2
    echo "==> stratum pool fixture: $(wc -c < "$system_img" | tr -d ' ') bytes ($system_img, size=$system_size)"
    echo "==> stratum pool fixture: $(wc -c < "$pool_img" | tr -d ' ') bytes ($pool_img), $(wc -c < "$keyfile" | tr -d ' ') bytes ($keyfile)"
    ledger "pool.img + system.key: REGENERATED (fresh random key, seed=$mkfs_seed, cipher=$own_cipher, the system disk's $mkfs_cipher) -- the ramfs MUST be re-baked so /bin/system.key matches"

    # WHAT ACTUALLY WENT INTO THIS POOL, written where a HOST-side gate can read
    # it. The #101/#139 family keeps recurring because the optional payloads have
    # a TWO-part bake condition (the lever AND the staged tree) and every cheap
    # host-side check so far has tested ONE of them. `ls-gfx-gl.exp` tested only
    # `build/clade/stage/bin/gl-sdl-prove`, over a comment asserting "its
    # presence here is the same condition" -- it is not, and on this machine
    # (tree staged since Sep 1, lever unset) the guard passed, the scenario ran
    # against a pool with no /clade, and it FAILED at 180s reporting a
    # regression that did not exist. That is the #245 class inverted: a gate that
    # cannot tell "not built" from "broken" reports the wrong one, loudly.
    #
    # A guard must ask what the MINT decided, not re-derive it from an input.
    printf 'cipher=%s\nclade=%s\ngoroot=%s\nowner=%s\nnot-for-people=%s\n' "$own_cipher" "$bake_clade" "$bake_goroot" \
        "$([[ "$first_start" == ON ]] && echo none || echo baked)" "$(bc_not_for_people | sed 's/=[a-z]*//g')" > "$BUILD_DIR/pool-contents"

    # P6-pouch-stratumd-boot 16c: populate the freshly-formatted pool with
    # the boot binary corpus + a sentinel for joey's post-pivot probe. The
    # "installer" of the live-medium -> installer -> boot-from-installed
    # pattern (docs/reference/86-pouch-stratumd-boot.md "### The 16c
    # live-medium + host-bake + pivot design"), implemented as host-side
    # orchestration of already-shipping Stratum v2 binaries:
    #   1. start stratumd in the background on a unique temp Unix socket
    #   2. poll for the socket to appear (stratumd has to bind first)
    #   3. stratum-fs write each corpus file under its target path
    #   4. stratum-fs sync (whole-pool commit)
    #   5. SIGTERM stratumd; wait for clean exit
    # No new Stratum-side code; pure shell glue. bake_owner passed explicitly
    # (A-3 audit F4: not via bash dynamic scope) so the data flow is legible.
    populate_stratum_pool "$bake_owner"
}

populate_stratum_pool() {
    # See the trailing block of build_stratum_pool_fixture for the design.
    local bake_owner="${1:?populate_stratum_pool requires the bake-owner uid/gid}"
    local host_build="$BUILD_DIR/host-stratum"
    local stratumd_bin="$host_build/src/cmd/stratumd/stratumd"
    local stratum_fs_bin="$host_build/src/cmd/stratum-fs/stratum-fs"
    local fixtures="$BUILD_DIR/fixtures"
    local pool_img="$fixtures/pool.img" system_img="$fixtures/system.img"
    local keyfile="$fixtures/system.key" system_key="$fixtures/system-disk.key"
    # Unique-per-build socket path. The basename includes $$ so two
    # concurrent build runs (unlikely but possible on a CI matrix)
    # don't collide. Path stays under build/fixtures so cleanup is
    # bounded.
    local sock_path="$fixtures/mkfs-populate.$$.sock" system_sock="$fixtures/mkfs-populate-system.$$.sock"
    local stratumd_log="$fixtures/mkfs-populate.stratumd.log"

    if [[ ! -x "$stratumd_bin" || ! -x "$stratum_fs_bin" ]]; then
        # Should be impossible -- build_stratum_pool_fixture's call to
        # build_stratum_host_tools at the top guarantees both. Defensive.
        echo "==> populate_stratum_pool: stratumd or stratum-fs missing from $host_build" >&2
        exit 1
    fi

    # Defensive: rm a stale socket from a prior interrupted run.
    rm -f "$sock_path" "$system_sock"

    # A-5c-b: build the host corvus-mint tool BEFORE starting stratumd (its build
    # is independent + can be slow on a cold cargo cache; don't hold the pool open
    # for it). cargo's incremental build handles staleness. corvus-mint reuses
    # corvus's crypto via corvus-crypto, so the wraps it mints are byte-identical
    # to what the on-device corvus reads at boot.
    # An image without an owner gets no identity from here.
    local cm_manifest="$REPO_ROOT/tools/corvus-mint/Cargo.toml"
    local cm_bin="$REPO_ROOT/tools/corvus-mint/target/release/corvus-mint"
    [[ "$first_start" == ON ]] || echo "==> populate pool: building corvus-mint (host system-identity minter)"
    # From the REPO ROOT, whatever the caller's cwd: cargo discovers its config
    # from the cwd, and usr/.cargo/config.toml replaces crates-io with the
    # vendored tree (aegis 0.9.8) while this host tool's lock wants the
    # registry's 0.9.12 -- a bake launched from usr/ failed exactly here
    # (H-4d, 2026-09-05) while the same bake from the root passed.
    [[ "$first_start" == ON ]] \
        || (cd "$REPO_ROOT" && cargo build --manifest-path "$cm_manifest" --release) \
        || { echo "==> populate pool: corvus-mint BUILD FAILED" >&2; exit 1; }

    # MANUAL-DESIGN 6: check docs/manual with the reader's own checker, built for
    # this host, BEFORE the pool opens. It fails on any misnamed file or any
    # section that fails the check, and prints the sections that passed: the
    # install below writes exactly that list, so a section that was never
    # checked cannot reach /manual. Built from the repo root for the same
    # config-discovery reason as corvus-mint above.
    local mc_manifest="$REPO_ROOT/tools/manual-check/Cargo.toml"
    local mc_bin="$REPO_ROOT/tools/manual-check/target/release/manual-check"
    echo "==> populate pool: building manual-check (the manual's section checker)"
    (cd "$REPO_ROOT" && cargo build --manifest-path "$mc_manifest" --release) \
        || { echo "==> populate pool: manual-check BUILD FAILED" >&2; exit 1; }
    local manual_sections
    manual_sections="$("$mc_bin" "$REPO_ROOT/docs/manual")" \
        || { echo "==> populate pool: docs/manual FAILS the section check (manual-check above)" >&2; exit 1; }

    echo "==> populate pool: starting stratumd on $system_sock$([[ "$first_start" == ON ]] || echo " and $sock_path")"
    # Bind to a deterministic dataset (1, the default). Backlog 4 is
    # plenty for the single sequential stratum-fs caller. Logs go to
    # the fixtures dir so a failed populate is forensically inspectable
    # without rerunning the whole build.
    # pool_write's copies of the single files. Made before stratumd runs: a script that ends
    # between the start and the trap below leaves it running, with the pool open.
    local pool_files="$BUILD_DIR/pool-files"
    : > "$BUILD_DIR/people-met"    # what of the list has gone in
    rm -rf "$pool_files"; mkdir -p "$pool_files"
    # --listen takes a raw filesystem path (NOT a unix:PATH URL prefix --
    # stratumd's listen_unix calls bind(2) on the path verbatim).
    # A-3: stamp every baked file PRINCIPAL_SYSTEM-owned via --bake-owner-uid
    # (bake_owner is the arg passed by build_stratum_pool_fixture -- the same
    # value it gave mkfs --root-uid; so the root inode AND the baked files are
    # SYSTEM-owned and the boot chain owns the whole tree).
    : > "$stratumd_log"
    "$stratumd_bin" "$system_img" --listen "$system_sock" --keyfile "$system_key" --root-dataset 1 --backlog 4 \
        --bake-owner-uid "$bake_owner" --bake-owner-gid "$bake_owner" > "$stratumd_log.system" 2>&1 &
    local system_pid=$!
    local stratumd_pid=$system_pid
    # People start with a pool that has nothing in it, which joey fills (docs/SYSTEM-DISK-DESIGN.md 7.2). An image for
    # them has one as stratum-mkfs leaves it, so nobody serves it here.
    [[ "$first_start" == ON ]] || { "$stratumd_bin" "$pool_img" \
        --listen "$sock_path" \
        --keyfile "$keyfile" \
        --root-dataset 1 \
        --backlog 4 \
        --bake-owner-uid "$bake_owner" \
        --bake-owner-gid "$bake_owner" \
        > "$stratumd_log" 2>&1 & stratumd_pid=$!; }

    # Cleanup trap: SIGTERM stratumd on any path out (including script
    # interrupt). Defensive against build script bailing mid-populate
    # and leaving a zombie stratumd holding the pool open. The trap is
    # cleared after the explicit kill at the end of the happy path so
    # subsequent populate runs in the same shell don't fire it twice.
    # The single files' copies go too: the system identity's wraps are among them.
    trap "kill -TERM $stratumd_pid $system_pid 2>/dev/null; rm -f \"$sock_path\" \"$system_sock\"; rm -rf \"$pool_files\"" EXIT INT TERM

    # Poll for the socket to appear. stratumd's listen_unix is
    # synchronous (bind -> chmod -> listen -> fcntl) so the socket file
    # exists once the listen() returns. ~5 second window covers cold
    # mount + listen on a slow CI; failure logs the stratumd output.
    local waited=0
    while [[ ! -S "$system_sock" || ( "$first_start" != ON && ! -S "$sock_path" ) ]]; do
        if [[ $waited -ge 50 ]]; then
            echo "==> populate pool: a stratumd did not bind $sock_path and $system_sock within 5s" >&2
            echo "==> populate pool: the logs of both follow:" >&2
            cat "$stratumd_log" "$stratumd_log.system" >&2 || true
            kill -TERM "$stratumd_pid" 2>/dev/null || true
            exit 1
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    echo "==> populate pool: stratumd bound; running stratum-fs population"

    # The populate set. v1.0 16c minimum: one sentinel file at
    # /thylacine-version (ROOT-level, single component). joey's
    # pre/post-pivot probes walk + read this and count its bytes, so a
    # regression in SYS_PIVOT_ROOT or SYS_ATTACH_9P_SRV surfaces
    # immediately. devramfs has no file of this name.
    #
    # Path constraint: SYS_WALK_OPEN is single-component-only at v1.0,
    # so the sentinel MUST be at the root (no /etc/ prefix). Multi-
    # component path resolution lands with the production open()
    # syscall in a later chunk.
    #
    # Forward-compat populate of the boot binary corpus (joey, corvus,
    # stratumd, pouch hellos, thread-probe) is a deliberate v1.x lift:
    # at v1.0, post-pivot joey does NOT respawn anything from disk
    # (joey is loaded in RAM via cpio and stays running), so no current
    # consumer needs the binaries on the pool. Phase 7's interactive
    # shell (Utopia) is the first consumer that would; this is where
    # the corpus populate lands.
    # on_disk <stratum-fs command> <its arguments>: on the disk that the path belongs to (disk_of). A directory that is
    # on both is made on both, and what is asked for is synced on both. Of a `put` and a `chmod` the path is the second
    # argument. What is written is read anew for each disk, from where pool_write keeps it. The pool's /thylacine-version
    # has a line more, the one that joey writes into a person's (pool_says), so that the pool is not taken for the system's disk.
    on_disk() {
        local path="${2:-}" disks d more
        case "$1" in put|chmod) path="$3" ;; esac
        if [[ "$1" == sync ]]; then disks="system pool"; else disks="$(disk_of "$path")" || return 1; fi
        if [[ "$first_start" == ON ]]; then
            [[ "$disks" != pool ]] || { echo "==> $path: nothing goes into the pool of an image for people, which joey fills" >&2; return 1; }
            disks=system
        fi
        for d in $disks; do
            more=""
            if [[ "$1 $path $d" == "write /thylacine-version pool" ]]; then
                more="$(sed -n 's/^static const char pool_says\[\] = "\(.*\)\\n";$/\1/p' "$REPO_ROOT/usr/joey/joey.c")"
                [[ -n "$more" ]] || { echo "==> usr/joey/joey.c does not say what a pool says of itself (pool_says)" >&2; return 1; }
                more+=$'\n'
            fi
            if [[ "$d" == system ]]; then d="$system_sock"; else d="$sock_path"; fi
            if [[ "$1" == write ]]; then { cat "$pool_files$path" && printf %s "$more"; } | "$stratum_fs_bin" -s "$d" "$@"
            else "$stratum_fs_bin" -s "$d" "$@"; fi || return 1
        done
    }

    # What goes into the pool goes through one of these two, and is looked at on its way.
    # pool_put <tree> <path in the pool>: the tree is looked at where it is staged.
    pool_put() {
        people_image pool "$2" "$1" || return 1
        no_builder_paths "$2" "$1" || return 1
        on_disk put "$1" "$2"
    }
    # pool_write <path in the pool>, with the bytes on stdin: many of them are made for this and
    # gone a few lines on, so each is kept under the name that it has in the pool, written from
    # there, and all of them are looked at together at the end. Behind that look none is written.
    pool_write() {
        [[ -d "$pool_files" ]] || { echo "==> populate pool: $1 comes behind the look at the single files" >&2; return 1; }
        people_image pool "$1" || return 1
        mkdir -p "$pool_files$(dirname "$1")" && cat > "$pool_files$1" \
            && on_disk write "$1"
    }

    local sentinel_content="Thylacine 1.0-dev (16c boot-from-disk; populated at host build time)"

    # Which build the disk is of. joey holds it against the copy in the ramfs, which is made after this. The file gets its
    # name when both servers have ended: a bake that was cut has none, and PRESERVE takes it for no whole one.
    sentinel_content="$sentinel_content
build $(git -C "$REPO_ROOT" rev-parse --short=12 HEAD 2>/dev/null || echo unknown) $(od -An -N8 -tx8 /dev/urandom | tr -d ' \n')"
    echo "$sentinel_content" > "$fixtures/system-disk.version.new"
    echo "$sentinel_content" | pool_write /thylacine-version \
        || { echo "==> populate pool: write /thylacine-version FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    on_disk sync \
        || { echo "==> populate pool: sync FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    echo "==> populate pool: /thylacine-version written ($(echo "$sentinel_content" | wc -c | tr -d ' ') bytes)"

    # CHASE W2 marker (docs/CHASE.md section 3): gates joey's heavy
    # cmd/compile bench steps. Baked only on request, so SMP gates and
    # normal boots never pay a full on-device compiler build.
    if [[ "${THYLACINE_CHASE_W2:-0}" == "1" ]]; then
        echo "w2" | pool_write /chase-w2 \
            || { echo "==> populate pool: write /chase-w2 FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: CHASE W2 marker baked (/chase-w2)"
    fi

    # GOOS=thylacine Stage 4b: bake the trimmed Go GOROOT (if staged) at /goroot
    # via the single-session recursive `put` (a per-file CLI loop over ~3600
    # files is infeasible). Default-on since Stage 6; no-op when
    # THYLACINE_BAKE_GOROOT=0 opted out (which removes the stage) or the fork
    # is absent (never staged).
    local goroot_stage="$BUILD_DIR/go/goroot"
    if [[ "${THYLACINE_BAKE_GOROOT:-1}" == "1" && -d "$goroot_stage" ]]; then
        echo "==> populate pool: baking Go GOROOT ($goroot_stage -> /goroot, $(du -sh "$goroot_stage" | cut -f1))"
        pool_put "$goroot_stage" /goroot \
            || { echo "==> populate pool: put GOROOT FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync after GOROOT FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: Go GOROOT baked at /goroot"
        # Stage 4c: the seed-warmed GOCACHE (-> /go-cache, read+write by the
        # on-device build) + the probe source (-> /go4c). Top-level paths so the
        # `put`-created parents do not collide with the /var corvus bake below.
        local gocache_stage="$BUILD_DIR/go/gocache"
        local go4c_stage="$BUILD_DIR/go/go4c"
        if [[ -d "$gocache_stage" && -d "$go4c_stage" ]]; then
            echo "==> populate pool: baking Go warm cache ($(du -sh "$gocache_stage" | cut -f1)) -> /go-cache + probe source -> /go4c"
            pool_put "$gocache_stage" /go-cache \
                || { echo "==> populate pool: put /go-cache FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            pool_put "$go4c_stage" /go4c \
                || { echo "==> populate pool: put /go4c FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            on_disk sync \
                || { echo "==> populate pool: sync after Go cache FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            echo "==> populate pool: Go warm cache + probe source baked"
        fi
    fi

    # --- CL-4b: bake the device toolchain at /clade (gated). The CL-4 clang++
    # gate boot sets THYLACINE_BAKE_CLADE=1; stage_clade must have assembled the
    # tree. /clade/bin/{clang++,ld.lld} + /clade/lib/clang/N/include + /clade/sysroot.
    # A single recursive `put` (a per-file loop is infeasible). ---
    local clade_stage="$BUILD_DIR/clade/stage"
    if [[ "${THYLACINE_BAKE_CLADE:-0}" == "1" && -d "$clade_stage/bin" ]]; then
        echo "==> populate pool: baking device toolchain ($clade_stage -> /clade, $(du -sh "$clade_stage" | cut -f1))"
        pool_put "$clade_stage" /clade \
            || { echo "==> populate pool: put /clade FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync after /clade FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: device toolchain baked at /clade"
    fi

    # --- CL-5: bake the build-storm payload at /storm (rides the same gate --
    # a storm without /clade has no compiler to drive). Small (~2 MiB of real
    # project sources + a generated Makefile) next to /clade's ~280 MiB. ---
    local storm_stage="$BUILD_DIR/storm/stage"
    if [[ "${THYLACINE_BAKE_CLADE:-0}" == "1" && -f "$storm_stage/Makefile" ]]; then
        echo "==> populate pool: baking build-storm payload ($storm_stage -> /storm, $(du -sh "$storm_stage" | cut -f1))"
        pool_put "$storm_stage" /storm \
            || { echo "==> populate pool: put /storm FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync after /storm FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: build-storm payload baked at /storm"
    fi

    # --- G-7b: the Quake shareware data (-> /quake; QBASEDIR=/quake is
    # compiled into tyr-quake). Staged by build_tyrquake; skipped
    # gracefully when the stage is absent (a THYLACINE-minimal build). ---
    local quake_stage="$BUILD_DIR/quake/stage"
    if pool_data_stage quake > /dev/null; then
        # The game dirs are SYSTEM's read-only masters, like the pak files.
        # With HOME set, as login sets it, Quake writes its config and demos
        # under $HOME/.tyrquake/id1 (common.c's last COM_AddGameDirectory),
        # and a create through the pool's session is admitted only to system
        # (IDENTITY-DESIGN 9.7 M7). The put carries host directory modes and
        # an earlier bake left this stage 0777, so the mode is set, not kept.
        chmod 0755 "$quake_stage" "$quake_stage/id1"
        echo "==> populate pool: baking Quake shareware data ($quake_stage -> /quake, $(du -sh "$quake_stage" | cut -f1))"
        pool_put "$quake_stage" /quake \
            || { echo "==> populate pool: put /quake FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync after /quake FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: Quake shareware baked at /quake"
    fi

    # --- DX-5: the Duke Nukem 3D shareware data (-> /duke3d). Staged by
    # build_duke3d_fixture; skipped when the stage is absent OR the game/the
    # emulator is opted out (a stale stage from an earlier build must not bake
    # past an opt-out). READ-ONLY MASTER (SYSTEM-owned): DOSBox-X opens the
    # group file READ-WRITE and a non-owner cannot open a SYSTEM-owned file
    # read-write even at 0666, so Duke3D is not run in place -- a user (and the
    # ls-gfx-dosbox-duke3d gate) copies /duke3d into a writable home and runs
    # from there (the quake per-user game-dir shape). ---
    local duke3d_stage="$BUILD_DIR/duke3d/stage"
    if pool_data_stage duke3d > /dev/null; then
        echo "==> populate pool: baking Duke3D shareware data ($duke3d_stage -> /duke3d, $(du -sh "$duke3d_stage" | cut -f1))"
        pool_put "$duke3d_stage" /duke3d \
            || { echo "==> populate pool: put /duke3d FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync after /duke3d FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: Duke3D shareware baked at /duke3d"
    fi

    # --- DX-7/DX-8 (Cryptid): the Tomb Raider 3dfx DOS demo (-> /tombraider).
    # Staged by build_tombraider_fixture; baked iff TOMB.EXE is staged AND
    # neither the game nor the emulator is opted out. The 3dfx build drives
    # Glide -> DOSBox-X's built-in GLIDE2X.OVL -> the software-emulated Voodoo
    # (voodoo_card=software; C_OPENGL off). Read-only SYSTEM master; the gate
    # copies it to a writable home (the quake shape). ---
    local tombraider_stage="$BUILD_DIR/tombraider/stage"
    if pool_data_stage tombraider > /dev/null; then
        echo "==> populate pool: baking Tomb Raider 3dfx demo ($tombraider_stage -> /tombraider, $(du -sh "$tombraider_stage" | cut -f1))"
        pool_put "$tombraider_stage" /tombraider \
            || { echo "==> populate pool: put /tombraider FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync after /tombraider FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: Tomb Raider 3dfx demo baked at /tombraider"
    fi

    # --- Boosty B-0: JavaScriptCore (-> /webkit/jsc). Staged by build_jsc; keyed
    # on the flag AND the staged binary, so a stale stage never bakes past an
    # opt-out. Read-only SYSTEM master, run in place (it writes nothing). ---
    local webkit_stage="$BUILD_DIR/webkit/stage"
    if pool_data_stage webkit > /dev/null; then
        echo "==> populate pool: baking JavaScriptCore ($webkit_stage -> /webkit, $(du -sh "$webkit_stage" | cut -f1))"
        pool_put "$webkit_stage" /webkit \
            || { echo "==> populate pool: put /webkit FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync after /webkit FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: JavaScriptCore baked at /webkit/jsc"
    fi

    # --- VIVARIUM V-7: the container bundles (-> /vivarium; staged by
    # stage_viv_bundles per docs/VIVARIUM.md section 7.2). The probe bundle is
    # the V-7 boot gate's fixture -- joey spawns `viv run /vivarium/probe`
    # boot-fatally -- so a preserved pool missing it is STALE: re-run once
    # with THYLACINE_MKFS_PRESERVE=0. ---
    local viv_stage="$BUILD_DIR/vivarium"
    if pool_data_stage vivarium > /dev/null; then
        echo "==> populate pool: baking viv bundles ($viv_stage -> /vivarium, $(du -sh "$viv_stage" | cut -f1))"
        pool_put "$viv_stage" /vivarium \
            || { echo "==> populate pool: put /vivarium FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        # A bundle's rootfs/tmp stays SYSTEM's: it is the anchor `viv run`
        # binds the invoker's own /tmp/.viv/<rootfs>/tmp over, because a
        # create through the pool's session is admitted only to system
        # (IDENTITY-DESIGN 9.7 M7). Files bake 0644 or 0755 whatever their
        # host mode, so the git-net push token is restamped 0600 here.
        local gn_token=/vivarium/git-net/rootfs/etc/gitnet/push-token
        if [[ -f "$viv_stage${gn_token#/vivarium}" ]]; then
            on_disk chmod 0600 "$gn_token" \
                || { echo "==> populate pool: chmod $gn_token FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        fi
        on_disk sync \
            || { echo "==> populate pool: sync after /vivarium FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: viv bundles baked at /vivarium"
    fi

    # --- A-5c-b: host-bake the system identity into /var/lib/corvus ---
    # corvus-mint mints the admin keypair + system-wrap (keypair under the
    # build-time system passphrase) + system-recovery-wrap (the same keypair under
    # a fresh BIP-39 recovery phrase) and self-verifies both unwrap. The files are
    # INERT until the A-5c-b corvus runtime (system_identity_load + the real
    # ADMIN_ELEVATE) lands -- baking them now changes no boot behavior.
    # With FIRST_START=y none of it is made: joey puts the mark that says so into the empty
    # pool, and the system's first start makes the identity (docs/FIRST-START.md).
    local cm_out="$fixtures/corvus-identity.$$"
    rm -rf "$cm_out"; mkdir -p "$cm_out"
    # corvus-mint prints the system recovery phrase to stdout -- log it (forensic,
    # like the mkfs seed). CORVUS_SYSTEM_PASSPHRASE overrides the "thylacine"
    # default (kept the known constant at v1.0 so joey's ADMIN_ELEVATE E2E stays
    # green + the build reproducible; the WRAP is real Argon2id+AEGIS regardless).
    local sys_recovery_phrase identity_files="system-wrap system-recovery-wrap" f
    if [[ "$first_start" == ON ]]; then
        identity_files=""
    else
        if ! sys_recovery_phrase="$("$cm_bin" "$cm_out")"; then
            echo "==> populate pool: corvus-mint RUN FAILED" >&2
            kill -TERM "$stratumd_pid"; exit 1
        fi
        echo "==> populate pool: system recovery phrase (hostowner-c): $sys_recovery_phrase"
    fi
    # Skeleton dirs (stratum-fs mkdir is single-level, no -p; joey's runtime
    # mkdir_or_open of the same chain then no-ops, idempotent):
    #   /tmp            -- ut MREPL-binds each user's private <home>/tmp over it
    #                      at session start (bind_user_tmp, usr/utopia/shell); the
    #                      MREPL needs the target to pre-exist, else the bind fails
    #                      and a hardcoded-/tmp consumer (clang's mktemp) gets
    #                      ENOENT. A 0755 SYSTEM stub suffices -- the bind replaces
    #                      it, so the base mode never shows through on success.
    #   /var/lib/corvus -- the system-identity wraps live here (baked just below).
    local d
    for d in /tmp /var /var/lib /var/lib/corvus; do
        [[ "$first_start" != ON ]] || break    # joey makes them (pool_fill)
        on_disk mkdir "$d" \
            || { echo "==> populate pool: mkdir $d FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    done
    for f in $identity_files; do
        pool_write "/var/lib/corvus/$f" < "$cm_out/$f" \
            || { echo "==> populate pool: write $f FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    done
    on_disk sync \
        || { echo "==> populate pool: sync (system identity) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    # Byte-verify the round-trip through the pool (catches any binary mangling on
    # the stratum-fs write path NOW, not at the boot that reads them).
    for f in $identity_files; do
        on_disk read "/var/lib/corvus/$f" | cmp -s - "$cm_out/$f" \
            || { echo "==> populate pool: $f readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    done
    rm -rf "$cm_out"
    echo "==> populate pool: written + readback-verified at /var/lib/corvus, SYSTEM-owned: ${identity_files:-nothing}"

    # --- Boosty B-3: the browser libraries' compiled upstream tests (staged by
    # build_lib_tests). ICU's test programs carry their data root compiled in
    # (/var/icu_tests, upstream's QNX_TARGET layout), and intltest reads its
    # shared MessageFormat 2 data at that root's ../testdata. Keyed on the flag
    # AND the stage, like /webkit. Read-only SYSTEM masters; the tests run with
    # a writable cwd. ---
    local libt_stage="$BUILD_DIR/pouch/lib-tests/stage"
    if [[ "${THYLACINE_BAKE_LIBS:-0}" == "1" && -x "$libt_stage/var/icu_tests/bin/intltest" ]]; then
        echo "==> populate pool: baking the library tests ($libt_stage/var -> /var, $(du -sh "$libt_stage" | cut -f1))"
        for d in icu_tests testdata; do
            pool_put "$libt_stage/var/$d" "/var/$d" \
                || { echo "==> populate pool: put /var/$d FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        done
        # ICU's tests write a scratch file beside their data package (cintltst's
        # TestFileStream: testdata.tmp next to testdata.dat), as they would in
        # upstream's own writable build tree. The tree stays SYSTEM's: a create
        # through the pool's session is admitted only to system (IDENTITY-DESIGN
        # 9.7 M7), so the user who runs the tests binds a directory of their own
        # over testdata/out first (`bind -bc`, tools/interactive/ls-libs.exp).
        on_disk sync \
            || { echo "==> populate pool: sync after the library tests FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: library tests baked at /var/icu_tests"
    fi
    # B-3d/B-3e: the muster libraries' test programs, inputs and manifests
    # under /var/lib_tests. The tests write into the directories the staging
    # listed (each build tree, as upstream's run in their own), and the user
    # who runs them layers a directory of their own over each one, as above;
    # ls-libs.exp reads the list.
    if [[ "${THYLACINE_BAKE_LIBS:-0}" == "1" && -x "$libt_stage/var/lib_tests/bin/muster" ]]; then
        local lt_writable="$BUILD_DIR/pouch/lib-tests/writable"
        [[ -s "$lt_writable" ]] \
            || { echo "==> populate pool: $lt_writable lists nothing (restage: tools/build.sh lib-tests)" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        pool_put "$libt_stage/var/lib_tests" /var/lib_tests \
            || { echo "==> populate pool: put /var/lib_tests FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync after the muster tests FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: muster tests baked at /var/lib_tests ($(wc -l < "$lt_writable" | tr -d ' ') dirs the tests write into)"
    fi

    # --- net-4a: bake the network database at /lib/ndb/local ---
    # netd (a confined warden-bound leaf driver, I-34) compiles in a
    # byte-identical copy and serves /net/cs from it (NET-DESIGN s5: it cannot
    # read /lib, so the live read is the v1.x cs/dns daemon split). This
    # user-readable SYSTEM-owned copy is the canonical ndb(6) file + that v1.x
    # split's live source. mkdir is single-level (no -p); /lib then /lib/ndb.
    local ndb_src="$REPO_ROOT/usr/netd/ndb/local"
    for d in /lib /lib/ndb; do
        on_disk mkdir "$d" \
            || { echo "==> populate pool: mkdir $d FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    done
    pool_write /lib/ndb/local < "$ndb_src" \
        || { echo "==> populate pool: write /lib/ndb/local FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    on_disk sync \
        || { echo "==> populate pool: sync (ndb) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    on_disk read /lib/ndb/local | cmp -s - "$ndb_src" \
        || { echo "==> populate pool: /lib/ndb/local readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    echo "==> populate pool: /lib/ndb/local baked + readback-verified (NET-DESIGN s5 ndb)"

    # --- aurora-config cfg-2a: bake the system-tier renderer config ---
    # /lib/aurora/config is the DEVICE's memory (AURORA-CONFIG.md section 3.2
    # "the writer defines the tier"): aurora reads it at startup (the
    # pre-login theme) and the F10 OSD writes through. /lib exists from the
    # ndb bake above; mkdir is single-level (no -p).
    # cfg-4 (env-gated, the ls-gfx-chords E2E): APPEND the compositor-tier
    # test lines (a remapped chord + gaps) to the baked config so aurora
    # pushes them at startup. Deliberately OPT-IN (THYLACINE_AURORA_CFG4=1)
    # -- the shipped default uses the compiled chord defaults + gaps 1, and
    # baking a gaps/chord change unconditionally would shift ls-gfx-panes'
    # exact pixel + chord asserts. The env-gated scenario is the seed-pinning
    # pattern (a real regression, run on demand).
    local aurcfg_src="$REPO_ROOT/usr/aurora/config.default"
    local aurcfg_baked="$aurcfg_src"
    if [[ "${THYLACINE_AURORA_CFG4:-0}" != "0" ]]; then
        aurcfg_baked=/tmp/thyla-aurora-cfg4.$$
        cat "$aurcfg_src" > "$aurcfg_baked"
        printf 'gaps 8\nchord super+g zoom\nchord super+f none\n' >> "$aurcfg_baked"
        echo "==> populate pool: cfg-4 test config ENABLED (gaps 8 + super+g=zoom + super+f=none)"
    fi
    if [[ "$first_start" != ON ]]; then    # without the file aurora takes its defaults, and makes it at the first change
        on_disk mkdir /lib/aurora \
            || { echo "==> populate pool: mkdir /lib/aurora FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        pool_write /lib/aurora/config < "$aurcfg_baked" \
            || { echo "==> populate pool: write /lib/aurora/config FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync (aurora config) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk read /lib/aurora/config | cmp -s - "$aurcfg_baked" \
            || { echo "==> populate pool: /lib/aurora/config readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: /lib/aurora/config baked + readback-verified (aurora-config cfg-2a)"
    fi

    # DX-8 (Cryptid): the DOSBox-X system default config -> /lib/dosbox-x/
    # dosbox-x.conf, the base layer the 0008 patch parses under every launch
    # (rendered by stage_dosbox_sysconf from DOSBOX_CPU_PRESET). /lib exists by
    # now (the ndb bake above); mkdir is single-level. Rides the emulator's
    # opt-in AND the rendered file, so a stale render never bakes past an
    # opted-out emulator.
    local dbxconf_stage="$BUILD_DIR/dosbox-x-sysconf/dosbox-x.conf"
    if [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" && -f "$dbxconf_stage" ]]; then
        on_disk mkdir /lib/dosbox-x \
            || { echo "==> populate pool: mkdir /lib/dosbox-x FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        pool_write /lib/dosbox-x/dosbox-x.conf < "$dbxconf_stage" \
            || { echo "==> populate pool: write /lib/dosbox-x/dosbox-x.conf FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync (dosbox-x sysconf) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk read /lib/dosbox-x/dosbox-x.conf | cmp -s - "$dbxconf_stage" \
            || { echo "==> populate pool: /lib/dosbox-x/dosbox-x.conf readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: /lib/dosbox-x/dosbox-x.conf baked + readback-verified (DX-8 system defaults, preset ${THYLACINE_DOSBOX_CPU_PRESET:-pentium})"
    fi

    # UM-6 (X-11): the /bin/sh compat shim -> /lib/shcompat. Placed HERE, after
    # the ndb + aurora bakes, because /lib already exists by now (the ndb block
    # created it) -- stratum-fs put does NOT create intermediate parents, and a
    # pre-emptive `mkdir /lib` earlier collides EEXIST with ndb's own. joey
    # grafts /lib/shcompat MAFTER onto the devramfs /bin (a union), so
    # execve("/bin/sh") misses devramfs and hits `sh -> /viv/abin/sh`, which
    # Design D re-anchors LINUX at /viv/abin's MPHENO_LINUX busybox. Guarded on
    # -L (not -e): the shim is a DANGLING symlink at host-stage time (target
    # /viv/abin/sh is a runtime mount path), and -e is false for a dangling link;
    # -L tests symlink-ness. Staged only when the busybox tree is (the target
    # exists at runtime only then), so a busybox-less pool bakes unchanged.
    if [[ "$first_start" != ON && -L "$BUILD_DIR/shcompat/sh" ]]; then
        pool_put "$BUILD_DIR/shcompat" /lib/shcompat \
            || { echo "==> populate pool: put /lib/shcompat FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync (shcompat) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: /bin/sh compat shim baked (/lib/shcompat/sh -> /viv/abin/sh; joey grafts MAFTER at /bin -- UM-6/X-11)"
    fi

    # B-3f': the symlink prover's fixture -> /lib/pouch-links, real links of
    # every shape pouch-hello-links reads (live, dangling, absolute, to a
    # directory, a self-loop, a chain of two), the dangling `long`, whose
    # 64-byte target is exactly the first buffer go-fs's os.Readlink reads
    # (Stratum keeps a target of at most 100 bytes), and `up` (-> ..), a
    # directory outside the fixture, which go-fs's os.Root must refuse in
    # every spelling, a trailing slash included. Staged from nothing here,
    # so it cannot be stale; stratum-fs put copies a link AS a link (lstat +
    # readlink). /lib exists by now (the ndb bake). Only the times test writes it after.
    if [[ "$first_start" != ON ]]; then    # a test reads it
        local plinks="$BUILD_DIR/pouch-links"
        rm -rf "$plinks"; mkdir -p "$plinks/sub"
        printf 'pouch-links target\n' > "$plinks/target"
        printf 'pouch-links leaf\n' > "$plinks/sub/leaf"
        ln -s target "$plinks/live"
        ln -s nosuch "$plinks/dead"
        ln -s sub "$plinks/dir"
        ln -s /lib/pouch-links/target "$plinks/abs"
        ln -s loop "$plinks/loop"
        ln -s live "$plinks/chain"
        ln -s "$(printf '%064d' 0 | tr 0 x)" "$plinks/long"
        ln -s .. "$plinks/up"
        pool_put "$plinks" /lib/pouch-links \
            || { echo "==> populate pool: put /lib/pouch-links FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync (pouch-links) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        [[ "$(on_disk readlink /lib/pouch-links/abs)" == "/lib/pouch-links/target" ]] \
            || { echo "==> populate pool: /lib/pouch-links/abs readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        local plink
        for plink in long up; do
            [[ "$(on_disk readlink "/lib/pouch-links/$plink")" == "$(readlink "$plinks/$plink")" ]] \
                || { echo "==> populate pool: /lib/pouch-links/$plink readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        done
        echo "==> populate pool: /lib/pouch-links baked + readback-verified (B-3f' symlink fixture)"
    fi
    [[ "$aurcfg_baked" != "$aurcfg_src" ]] && rm -f "$aurcfg_baked"

    # H-3c: bake the presentation verb table at /lib/beacon/verbs (BEACON.md
    # 7; the system tier of the plumber-style rules halcyond's obj menu
    # offers). /lib exists from the ndb bake above. Under the HALCYON lever
    # the baked file also carries the test rule `path wedge-test #wedge 6000`
    # -- an INTERNAL action only a test-mode halcyond interprets (it freezes
    # the renderer for 6 s with the menu up: THE GATE's wedged-owner proof;
    # a production halcyond drops `#` rules at parse, the #880 strip class).
    local verbs_src="$REPO_ROOT/usr/lib/beacon/verbs.default"
    local verbs_baked="$verbs_src"
    if [[ "${THYLACINE_HALCYON:-0}" != "0" ]]; then
        verbs_baked=/tmp/thyla-beacon-verbs.$$
        # FIRST in the file (= first in the menu), so the lever's proof
        # reaches it with one Enter.
        printf 'path   wedge-test   #wedge 6000\n' > "$verbs_baked"
        cat "$verbs_src" >> "$verbs_baked"
    fi
    on_disk mkdir /lib/beacon \
        || { echo "==> populate pool: mkdir /lib/beacon FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    pool_write /lib/beacon/verbs < "$verbs_baked" \
        || { echo "==> populate pool: write /lib/beacon/verbs FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    on_disk sync \
        || { echo "==> populate pool: sync (beacon verbs) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    on_disk read /lib/beacon/verbs | cmp -s - "$verbs_baked" \
        || { echo "==> populate pool: /lib/beacon/verbs readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    if [[ "$verbs_baked" != "$verbs_src" ]]; then
        rm -f "$verbs_baked"
        echo "==> populate pool: /lib/beacon/verbs baked + readback-verified (BEACON 7; + the HALCYON lever's wedge-test rule)"
    else
        echo "==> populate pool: /lib/beacon/verbs baked + readback-verified (BEACON 7 system tier)"
    fi

    # H-2: the renderer-choice lever (the cfg-4 gated-bake precedent). Under
    # THYLACINE_HALCYON=1 the device boots halcyond (joey reads the one-token
    # /lib/halcyon/renderer file post-pivot; absent = aurora, fail-safe).
    # NOT baked by default: every other scenario + the suite assume the
    # aurora fbcon; the ls-halcyon scenario probes the boot line and SKIPs
    # cleanly on a default image.
    if [[ "${THYLACINE_HALCYON:-0}" != "0" ]]; then
        local halrend=/tmp/thyla-halcyon-renderer.$$
        printf 'halcyond\n' > "$halrend"
        on_disk mkdir /lib/halcyon \
            || { echo "==> populate pool: mkdir /lib/halcyon FAILED" >&2; rm -f "$halrend"; kill -TERM "$stratumd_pid"; exit 1; }
        pool_write /lib/halcyon/renderer < "$halrend" \
            || { echo "==> populate pool: write /lib/halcyon/renderer FAILED" >&2; rm -f "$halrend"; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync (halcyon renderer) FAILED" >&2; rm -f "$halrend"; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk read /lib/halcyon/renderer | cmp -s - "$halrend" \
            || { echo "==> populate pool: /lib/halcyon/renderer readback MISMATCH" >&2; rm -f "$halrend"; kill -TERM "$stratumd_pid"; exit 1; }
        rm -f "$halrend"
        echo "==> populate pool: HALCYON renderer lever ENABLED (/lib/halcyon/renderer = halcyond)"
    fi

    # I-47 (HALCYON.md 14.7 + 14.7.2): the inline-media E2E fixtures, baked under
    # EITHER the system-renderer lever (the console spike) OR the session lever
    # (the per-user session-path channel, 14.7.2) -- both drive `view`/`gallery`,
    # so a session build needs /test.png too. So does a build that names a profile: its
    # scenarios start a session from the shell. Default aurora images stay byte-stable.
    if [[ "$first_start" != ON ]] && [[ "${THYLACINE_HALCYON:-0}" != "0" || "${THYLACINE_HALCYON_SESSION:-0}" != "0" || -n "${THYLACINE_HALCYON_PROFILE:-}" ]]; then
        # I-47 (HALCYON.md 14.7): the inline-media E2E fixture. A committed
        # 640x400 RGB witness card (usr/view/testdata/make-test-png.py) baked at
        # /test.png so `view /test.png` displays it inline. Gated with the
        # renderer lever (only halcyond serves the place channel), keeping the
        # default aurora image byte-stable. Binary payload -> readback-verified.
        local testpng="$REPO_ROOT/usr/view/testdata/test.png"
        if [[ -f "$testpng" ]]; then
            pool_write /test.png < "$testpng" \
                || { echo "==> populate pool: write /test.png FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            on_disk sync \
                || { echo "==> populate pool: sync (test.png) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            on_disk read /test.png | cmp -s - "$testpng" \
                || { echo "==> populate pool: /test.png readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            echo "==> populate pool: /test.png baked + readback-verified (I-47 inline-media fixture, $(wc -c < "$testpng" | tr -d ' ') B)"
        else
            echo "==> populate pool: no usr/view/testdata/test.png -- inline-media E2E fixture skipped"
        fi

        # HALCYON.md 14.7, the 2026-09-29 refinement: the same card at 2048x1536
        # (committed usr/view/testdata/test-large.png, `make-test-png.py large`),
        # baked at /test-large.png. 3 Mi pixels is view's own decode budget and
        # three times the largest per-image limit a pane admits, so the card
        # shows only if view read the pane's limit and reduced the raster to it.
        # Same halcyon gate + readback verify.
        local testlarge="$REPO_ROOT/usr/view/testdata/test-large.png"
        if [[ -f "$testlarge" ]]; then
            pool_write /test-large.png < "$testlarge" \
                || { echo "==> populate pool: write /test-large.png FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            on_disk sync \
                || { echo "==> populate pool: sync (test-large.png) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            on_disk read /test-large.png | cmp -s - "$testlarge" \
                || { echo "==> populate pool: /test-large.png readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            echo "==> populate pool: /test-large.png baked + readback-verified (the fit-to-limit fixture, $(wc -c < "$testlarge" | tr -d ' ') B)"
        else
            echo "==> populate pool: no usr/view/testdata/test-large.png -- the fit-to-limit fixture skipped"
        fi

        # I-47 JPEG slice: the same 640x400 witness card as a JPEG (committed
        # usr/view/testdata/test.jpg, made by make-test-jpg.sh), baked at
        # /test.jpg so `view /test.jpg` / `gallery /test.jpg` exercise the
        # zune-jpeg decode path end to end. Same halcyon gate + readback verify.
        local testjpg="$REPO_ROOT/usr/view/testdata/test.jpg"
        if [[ -f "$testjpg" ]]; then
            pool_write /test.jpg < "$testjpg" \
                || { echo "==> populate pool: write /test.jpg FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            on_disk sync \
                || { echo "==> populate pool: sync (test.jpg) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            on_disk read /test.jpg | cmp -s - "$testjpg" \
                || { echo "==> populate pool: /test.jpg readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            echo "==> populate pool: /test.jpg baked + readback-verified (I-47 JPEG fixture, $(wc -c < "$testjpg" | tr -d ' ') B)"
        else
            echo "==> populate pool: no usr/view/testdata/test.jpg -- JPEG E2E fixture skipped"
        fi
    fi

    # HALCYON-THEME TH-5: ship the second theme. `/lib/halcyon/themes/` is
    # the gallery; `/lib/halcyon/theme.toml` is the one in force, and there
    # is none by default (the built-in Daylight IS the default installation,
    # HALCYON-THEME 4.1). An operator switches by copying a gallery file over
    # theme.toml. Baked UNCONDITIONALLY: it is content, not a lever, and a
    # theme nobody can reach has not been shipped.
    # EVERY *.toml in the gallery, not a hand-listed one: a theme added to the
    # source tree and not to this line would simply not ship, silently, and
    # "a theme nobody can reach has not been shipped" applies to the annotated
    # TEMPLATE.toml exactly as much as to nightjar.
    local themes_dir="$REPO_ROOT/usr/lib/halcyon/themes"
    if compgen -G "$themes_dir/*.toml" >/dev/null; then
        # /lib/halcyon may or may not exist yet (the renderer lever above
        # makes it only under THYLACINE_HALCYON): tolerate EEXIST.
        on_disk mkdir /lib/halcyon >/dev/null 2>&1 || true
        on_disk mkdir /lib/halcyon/themes >/dev/null 2>&1 || true
        local theme_src theme_base baked=0
        for theme_src in "$themes_dir"/*.toml; do
            theme_base="$(basename "$theme_src")"
            pool_write "/lib/halcyon/themes/$theme_base" < "$theme_src" \
                || { echo "==> populate pool: write $theme_base FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            baked=$((baked + 1))
        done
        on_disk sync \
            || { echo "==> populate pool: sync (themes) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        # Readback-verified like the verb table: a theme that arrived
        # TRUNCATED would still be valid TOML, and the loader would refuse it
        # for its size rather than tell anyone the bake was short.
        for theme_src in "$themes_dir"/*.toml; do
            theme_base="$(basename "$theme_src")"
            on_disk read "/lib/halcyon/themes/$theme_base" | cmp -s - "$theme_src" \
                || { echo "==> populate pool: $theme_base readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        done
        echo "==> populate pool: $baked theme(s) baked + readback-verified into /lib/halcyon/themes (HALCYON-THEME TH-5)"
    fi

    # MANUAL-DESIGN 6: install the Operator's Manual at /manual: the sections
    # manual-check passed before the pool opened (above), which is every file in
    # docs/manual except .gitkeep, so a section added to the tree ships by
    # existing and cannot ship unchecked. Unconditional: the manual is content,
    # not a lever. With no sections the directory is still created, and `manual`
    # reports that none are installed -- so the directory's existence is
    # verified here, since an empty listing cannot tell "no sections" from
    # "no /manual".
    local manual_src="$REPO_ROOT/docs/manual"
    on_disk mkdir /manual >/dev/null 2>&1 || true
    on_disk stat /manual >/dev/null 2>&1 \
        || { echo "==> populate pool: mkdir /manual FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    local section_base sections=0
    while IFS= read -r section_base; do
        [[ -n "$section_base" ]] || continue
        pool_write "/manual/$section_base" < "$manual_src/$section_base" \
            || { echo "==> populate pool: write /manual/$section_base FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        sections=$((sections + 1))
    done <<< "$manual_sections"
    on_disk sync \
        || { echo "==> populate pool: sync (manual) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    while IFS= read -r section_base; do
        [[ -n "$section_base" ]] || continue
        on_disk read "/manual/$section_base" | cmp -s - "$manual_src/$section_base" \
            || { echo "==> populate pool: /manual/$section_base readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    done <<< "$manual_sections"
    echo "==> populate pool: $sections manual section(s) baked + readback-verified into /manual (MANUAL-DESIGN 6)"

    # LANTERN: install the demo deck at /deck, so `lantern /deck` has something
    # to show on a fresh boot. It goes in the POOL, beside /manual and
    # /test.png -- NOT the ramfs, whose root is not the running system's `/`
    # (the pool is, after the pivot), so a deck baked there would simply not be
    # found. Unconditional: a deck is content, not a lever.
    #
    # The slides are CHECKED first, with the manual's own checker, and a failure
    # is fatal -- so a deck that stopped being a valid section set cannot ship.
    # They are checked in a temp directory holding only the .md files because
    # manual-check reads a whole directory and requires every entry to be named
    # NN-<name>.md, which `slides.toml` is not: that rule is the manual BOOK's
    # ordering, and a deck's order comes from its manifest instead.
    local deck_src="$REPO_ROOT/usr/lantern/deck"
    if [[ -d "$deck_src" ]]; then
        local deck_check
        deck_check="$(mktemp -d)" || { echo "==> populate pool: mktemp for the deck check FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        cp "$deck_src"/*.md "$deck_check/" \
            || { echo "==> populate pool: no deck slides to check in $deck_src" >&2; rm -rf "$deck_check"; kill -TERM "$stratumd_pid"; exit 1; }
        if ! "$mc_bin" "$deck_check" >/dev/null; then
            echo "==> populate pool: the lantern demo deck FAILS the section check (manual-check above)" >&2
            "$mc_bin" "$deck_check" >&2 || true
            rm -rf "$deck_check"
            kill -TERM "$stratumd_pid"
            exit 1
        fi
        rm -rf "$deck_check"
        on_disk mkdir /deck >/dev/null 2>&1 || true
        on_disk stat /deck >/dev/null 2>&1 \
            || { echo "==> populate pool: mkdir /deck FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        local deck_file deck_files=0
        for deck_file in "$deck_src"/*; do
            local deck_base
            deck_base="$(basename "$deck_file")"
            pool_write "/deck/$deck_base" < "$deck_file" \
                || { echo "==> populate pool: write /deck/$deck_base FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            deck_files=$((deck_files + 1))
        done
        on_disk sync \
            || { echo "==> populate pool: sync (deck) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        for deck_file in "$deck_src"/*; do
            local deck_base
            deck_base="$(basename "$deck_file")"
            on_disk read "/deck/$deck_base" | cmp -s - "$deck_file" \
                || { echo "==> populate pool: /deck/$deck_base readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        done
        echo "==> populate pool: $deck_files lantern deck file(s) baked + readback-verified into /deck (LANTERN-DESIGN 1)"
    fi

    # TH-5b: put a gallery theme IN FORCE. `THYLACINE_HALCYON_THEME=<name>`
    # copies `/lib/halcyon/themes/<name>.toml` to `/lib/halcyon/theme.toml`,
    # which is what both renderers and tapestryd actually read. A lever rather
    # than a default because the default installation has NO theme file (4.1)
    # -- and without it nothing in a guest has ever loaded a theme from disk,
    # so the whole load path would ship unwitnessed.
    #
    # DELIBERATELY OUTSIDE the nightjar `-f` guard above (TH-6 F9). It used to
    # be nested inside it, which meant that if that ONE file went missing the
    # lever became a silent no-op for EVERY theme name -- its own hard-fail on
    # a missing theme unreachable, nothing written, nothing said. A lever that
    # can be disabled by the absence of an unrelated file is not a lever.
    if [[ -n "${THYLACINE_HALCYON_THEME:-}" ]]; then
        # Constrain the name to a single gallery component before it is pasted
        # into a path: every use is quoted, so this was not injectable, but
        # `../../etc/foo` resolved outside the gallery and "contained by the
        # forced .toml suffix" is a coincidence, not a bound.
        [[ "${THYLACINE_HALCYON_THEME}" =~ ^[A-Za-z0-9_-]+$ ]] \
            || { echo "==> populate pool: THYLACINE_HALCYON_THEME must be [A-Za-z0-9_-]+ (got '${THYLACINE_HALCYON_THEME}')" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        local want_theme="$REPO_ROOT/usr/lib/halcyon/themes/${THYLACINE_HALCYON_THEME}.toml"
        [[ -f "$want_theme" ]] \
            || { echo "==> populate pool: no such theme ${THYLACINE_HALCYON_THEME}" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk mkdir /lib/halcyon >/dev/null 2>&1 || true
        pool_write /lib/halcyon/theme.toml < "$want_theme" \
            || { echo "==> populate pool: write theme.toml FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync (theme.toml) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk read /lib/halcyon/theme.toml | cmp -s - "$want_theme" \
            || { echo "==> populate pool: theme.toml readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: HALCYON theme lever ENABLED (/lib/halcyon/theme.toml = ${THYLACINE_HALCYON_THEME})"
    fi

    # HALCYON-INSTRUMENT 4.1 (I-2): the system PROFILE word.
    # `THYLACINE_HALCYON_PROFILE=<legacy|instrument>` writes
    # `/lib/halcyon/profile` -- the one word tapestryd and both halcyond
    # resolvers read to pick the painters' state machine, geometry and type
    # map (a user's `$HOME/lib/halcyon/profile` outranks it). The config
    # schema's HALCYON_PROFILE supplies it and defaults to `instrument`
    # (operator-directed 2026-09-21), so a configured build always bakes the
    # word; configs/ci.config pins `legacy` for the pre-Instrument gates.
    # Absent (build.sh driven with no config at all) = no file = the loader's
    # built-in floor, which stays `legacy` until the I-9 rollout flips it.
    # The word is constrained to the two the loader admits BEFORE it is
    # written: a misspelt lever must fail the bake, not bake a file the
    # loader refuses one tier down at every boot.
    if [[ -n "${THYLACINE_HALCYON_PROFILE:-}" ]]; then
        case "${THYLACINE_HALCYON_PROFILE}" in
            legacy|instrument) ;;
            *) echo "==> populate pool: THYLACINE_HALCYON_PROFILE must be legacy or instrument (got '${THYLACINE_HALCYON_PROFILE}')" >&2; kill -TERM "$stratumd_pid"; exit 1 ;;
        esac
        on_disk mkdir /lib/halcyon >/dev/null 2>&1 || true
        printf '%s\n' "${THYLACINE_HALCYON_PROFILE}" | pool_write /lib/halcyon/profile \
            || { echo "==> populate pool: write /lib/halcyon/profile FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync (profile) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        [[ "$(on_disk read /lib/halcyon/profile)" == "${THYLACINE_HALCYON_PROFILE}" ]] \
            || { echo "==> populate pool: /lib/halcyon/profile readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: HALCYON profile lever ENABLED (/lib/halcyon/profile = ${THYLACINE_HALCYON_PROFILE})"
    fi

    # KT-1.5d-1a (HALCYON 14.12): the per-user session lever. Under
    # THYLACINE_HALCYON_SESSION=1 the device boots the per-user Halcyon
    # SESSION -- login reads the one-token /lib/halcyon/session file and, when
    # it is "on", spawns /bin/halcyond --session AS the user instead of ut on
    # /dev/cons (aurora stays the pre-login console renderer). Distinct from
    # THYLACINE_HALCYON (joey's system-renderer lever, being retired 14.12):
    # absent = the proven ut path, fail-safe. NOT baked by default; the
    # ls-gfx-session scenario probes the post-login markers + SKIPs on a
    # default image (login spawns ut -> "Thylacine textual shell").
    # The mkdir is EEXIST-tolerant (the renderer block above may have made the
    # dir); the write's readback is the real bake-verify (verify by CONTENT).
    if [[ "${THYLACINE_HALCYON_SESSION:-0}" != "0" ]]; then
        local halsess=/tmp/thyla-halcyon-session.$$
        printf 'on\n' > "$halsess"
        on_disk mkdir /lib/halcyon 2>/dev/null || true
        pool_write /lib/halcyon/session < "$halsess" \
            || { echo "==> populate pool: write /lib/halcyon/session FAILED" >&2; rm -f "$halsess"; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync (halcyon session) FAILED" >&2; rm -f "$halsess"; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk read /lib/halcyon/session | cmp -s - "$halsess" \
            || { echo "==> populate pool: /lib/halcyon/session readback MISMATCH" >&2; rm -f "$halsess"; kill -TERM "$stratumd_pid"; exit 1; }
        rm -f "$halsess"
        echo "==> populate pool: HALCYON session lever ENABLED (/lib/halcyon/session = on)"

        # H-4d: the first-launch WELCOME -- the device-tier `default` layout
        # the per-user compositor restores for a user with no halcyon.rc
        # (HALCYON.md 13.7): the tour (`halcyon welcome`, hosted by the
        # compositor in a terminal tile) on the LEFT, the session's own shell
        # (the `env` leaf: the tile already there) on the RIGHT and focused
        # (active=1). Rides the session lever: the welcome is a session
        # feature, and ls-gfx-session's first login is its witness.
        local hallay=/tmp/thyla-halcyon-default-layout.$$
        printf 'halcyon-layout v1\nsplith n=2 active=1\n  leaf tag="halcyon welcome"\n  leaf env\n' > "$hallay"
        on_disk mkdir /lib/halcyon/layouts 2>/dev/null || true
        pool_write /lib/halcyon/layouts/default < "$hallay" \
            || { echo "==> populate pool: write /lib/halcyon/layouts/default FAILED" >&2; rm -f "$hallay"; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync (halcyon default layout) FAILED" >&2; rm -f "$hallay"; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk read /lib/halcyon/layouts/default | cmp -s - "$hallay" \
            || { echo "==> populate pool: /lib/halcyon/layouts/default readback MISMATCH" >&2; rm -f "$hallay"; kill -TERM "$stratumd_pid"; exit 1; }
        rm -f "$hallay"
        echo "==> populate pool: HALCYON welcome layout baked + readback-verified (/lib/halcyon/layouts/default)"
    fi

    # cfg-3 F1 (the OSC-laundering regression): a file of RAW bytes carrying
    # a crafted settings-channel OSC whose value embeds a NEWLINE
    # (`theme;spinifex\nmode 640 480`). `cat`-ing it feeds the exact bytes to
    # aurora's /dev/consdrain -> osc_end. Pre-fix, config::parse re-split the
    # value on .lines() and applied BOTH `theme spinifex` (a visible retint)
    # AND `mode 640 480` past the single-token allowlist; post-fix, the
    # control byte in the value rejects the whole OSC (no retint, no mode).
    # ls-gfx-mode's F1 leg cats this and asserts NO spinifex retint. printf
    # emits the raw ESC/newline/BEL the shell's echo cannot.
    if [[ "$first_start" != ON ]]; then    # a test reads it
        local osc_attack=/tmp/thyla-osc-newline-attack.$$
        printf '\033]7770;aurora;theme;spinifex\nmode 640 480\007' > "$osc_attack"
        pool_write /lib/aurora/osc-newline-attack < "$osc_attack" \
            || { echo "==> populate pool: write osc-newline-attack FAILED" >&2; rm -f "$osc_attack"; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk sync \
            || { echo "==> populate pool: sync (osc attack) FAILED" >&2; rm -f "$osc_attack"; kill -TERM "$stratumd_pid"; exit 1; }
        on_disk read /lib/aurora/osc-newline-attack | cmp -s - "$osc_attack" \
            || { echo "==> populate pool: osc-newline-attack readback MISMATCH" >&2; rm -f "$osc_attack"; kill -TERM "$stratumd_pid"; exit 1; }
        rm -f "$osc_attack"
        echo "==> populate pool: /lib/aurora/osc-newline-attack baked (cfg-3 F1 regression fixture)"
    fi

    # ls-power-cut writes to files of the system's own mount, the one whose held writes the kernel
    # sends by the clock. Only the system creates a file there, so the scenario needs some that stand
    # already and that no start reads or writes. They hold a line, so that an empty one was opened.
    if [[ "$first_start" != ON ]]; then    # a test writes them
        on_disk mkdir /var/lib/power-cut \
            || { echo "==> populate pool: mkdir /var/lib/power-cut FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        local cut
        for cut in early synced late; do
            echo "nobody has written to $cut" | pool_write "/var/lib/power-cut/$cut" \
                || { echo "==> populate pool: write /var/lib/power-cut/$cut FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        done
        on_disk sync \
            || { echo "==> populate pool: sync (power-cut) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: /var/lib/power-cut baked (three files for ls-power-cut)"
    fi

    # --- net-7c-2: bake the system root-cert bundle at the canonical path ---
    # /etc/ssl/certs/ca-certificates.crt (NET-DESIGN s9; the host-bake idiom,
    # like /lib/ndb/local). The native https tool + the tls crate read it at
    # runtime via load_roots_pem; pouch/curl read the same path. The committed
    # source is a real Mozilla CA root set (provenance: Homebrew ca-certificates;
    # v1.x adds a refresh/update mechanism). mkdir is single-level (no -p).
    local cabundle_src="$REPO_ROOT/usr/https/ca-certificates.crt"
    for d in /etc /etc/ssl /etc/ssl/certs; do
        on_disk mkdir "$d" \
            || { echo "==> populate pool: mkdir $d FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    done
    pool_write /etc/ssl/certs/ca-certificates.crt < "$cabundle_src" \
        || { echo "==> populate pool: write ca-certificates.crt FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    on_disk sync \
        || { echo "==> populate pool: sync (ca bundle) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    on_disk read /etc/ssl/certs/ca-certificates.crt | cmp -s - "$cabundle_src" \
        || { echo "==> populate pool: ca-certificates.crt readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
    echo "==> populate pool: /etc/ssl/certs/ca-certificates.crt baked + readback-verified ($(grep -c 'BEGIN CERTIFICATE' "$cabundle_src" | tr -d ' ') roots, NET-DESIGN s9)"

    # --- B-3g: fontconfig's runtime, for the library tests and the engine
    # (stage_font_runtime): /etc/fonts, /usr/share/fontconfig,
    # /usr/share/xml/fontconfig, its tools in /usr/bin, and /lib/font. Here,
    # after the blocks that make /etc and /lib with single-level mkdirs that
    # fail on an existing directory; the pool has no /usr before it. No
    # /var/cache/fontconfig: there is no system font cache
    # (dec-2026-10-21-no-system-font-cache), so a user's lookups cache in
    # their own home. Read-only SYSTEM masters, like /var/lib_tests. ---
    if pool_data_stage fonts > /dev/null; then
        local font_stage="$BUILD_DIR/pouch/fonts/stage"
        for d in /usr /usr/share /usr/share/xml; do
            on_disk mkdir "$d" \
                || { echo "==> populate pool: mkdir $d FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        done
        for d in etc/fonts usr/share/fontconfig usr/share/xml/fontconfig usr/bin lib/font; do
            pool_put "$font_stage/$d" "/$d" \
                || { echo "==> populate pool: put /$d FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        done
        on_disk sync \
            || { echo "==> populate pool: sync (fontconfig) FAILED" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        # Every conf.d link reads back as the link that was staged: one put as
        # a file, or with another target, would load nothing from conf.avail.
        local fcl fcn=0
        for fcl in "$font_stage/etc/fonts/conf.d"/*.conf; do
            [[ -L "$fcl" ]] || continue
            [[ "$(on_disk readlink "/etc/fonts/conf.d/${fcl##*/}")" == "$(readlink "$fcl")" ]] \
                || { echo "==> populate pool: /etc/fonts/conf.d/${fcl##*/} readback MISMATCH" >&2; kill -TERM "$stratumd_pid"; exit 1; }
            fcn=$((fcn + 1))
        done
        (( fcn > 0 )) \
            || { echo "==> populate pool: $font_stage/etc/fonts/conf.d holds no links to read back" >&2; kill -TERM "$stratumd_pid"; exit 1; }
        echo "==> populate pool: fontconfig baked (/etc/fonts, $fcn conf.d links readback-verified; /usr/share/fontconfig; /usr/bin/fc-*; /lib/font, $(find "$font_stage/lib/font" -name '*.ttf' | wc -l | tr -d ' ') faces)"
    fi

    # --- #101: VERIFY THE ARTIFACT, NOT THE INTENT --------------------------
    # Every large payload above is `put` behind a flag, and a flag that is set
    # proves nothing about what reached the pool. The CL-6 close shipped a
    # 40-boot SMP gate whose pool contained no /clade at all and reported
    # "40/40 PASS": the harness re-baked without the flag, so the feature under
    # test was ABSENT and the run was byte-indistinguishable from one that had
    # actually verified it (the #72/#74 fail-open class).
    #
    # This lives HERE, at the bake, rather than in each harness. ci-smp-gate.sh
    # grew a private copy of the pool-SIZE table -- but size is a proxy for the
    # SIZING decision, which a FAILED `put` would still satisfy, and five other
    # harnesses had no check at all. A `stat` of a path that exists only if the
    # payload landed is the artifact itself, and putting it at the single
    # chokepoint means every caller of build.sh inherits it, including harnesses
    # nobody has written yet.
    #
    # Paths are recomputed rather than reusing the locals above: several are
    # declared inside the branch that puts them, so reading them here would
    # silently evaluate to empty on exactly the path that skipped the put.
    local vp_goroot="$BUILD_DIR/go/goroot"
    local vp_gocache="$BUILD_DIR/go/gocache"
    local vp_go4c="$BUILD_DIR/go/go4c"
    local vp_clade="$BUILD_DIR/clade/stage"
    local vp_storm="$BUILD_DIR/storm/stage"
    local vp_quake="$BUILD_DIR/quake/stage"
    local vp_duke3d="$BUILD_DIR/duke3d/stage"
    local vp_tombraider="$BUILD_DIR/tombraider/stage"
    local vp_dbxconf="$BUILD_DIR/dosbox-x-sysconf/dosbox-x.conf"
    local vp_webkit="$BUILD_DIR/webkit/stage"
    local vp_libtests="$BUILD_DIR/pouch/lib-tests/stage"

    # /thylacine-version is written unconditionally near the top of this
    # function, so it is the POSITIVE CONTROL: it proves `stat` can see a file
    # that is definitely there. Without it, an all-missing result would be
    # ambiguous between "the payloads are absent" and "this check is broken",
    # and a check that cannot tell those apart is not a check.
    if ! on_disk stat /thylacine-version >/dev/null 2>&1; then
        echo "==> populate pool: BAKE VERIFY IS BROKEN -- the /thylacine-version sentinel" >&2
        echo "    is absent, so a 'payload missing' verdict here would prove nothing." >&2
        kill -TERM "$stratumd_pid"; exit 1
    fi

    local bake_want=""
    if [[ "${THYLACINE_BAKE_GOROOT:-1}" == "1" && -d "$vp_goroot" ]]; then
        bake_want="$bake_want
GOROOT /goroot/bin/go"
        if [[ -f "$vp_goroot/bin/gopls" ]]; then
            bake_want="$bake_want
GOPLS /goroot/bin/gopls"
        fi
        if [[ -d "$vp_gocache" && -d "$vp_go4c" ]]; then
            bake_want="$bake_want
GOCACHE /go-cache
GO4C /go4c"
        fi
    fi
    if [[ "${THYLACINE_BAKE_CLADE:-0}" == "1" && -d "$vp_clade/bin" ]]; then
        bake_want="$bake_want
CLADE /clade/bin/clang++"
    fi
    # stage_clade stages each GL binary only when build/clade/gl holds it, so a
    # clade pool need not carry them: a scenario that runs one asks for it.
    if [[ "${THYLACINE_BAKE_CLADE:-0}" == "1" && -f "$vp_clade/bin/tyr-glquake" ]]; then
        bake_want="$bake_want
GLQUAKE /clade/bin/tyr-glquake"
    fi
    if [[ "${THYLACINE_BAKE_CLADE:-0}" == "1" && -f "$vp_clade/bin/virgl-prove" ]]; then
        bake_want="$bake_want
VIRGLPROVE /clade/bin/virgl-prove"
    fi
    if [[ "${THYLACINE_BAKE_CLADE:-0}" == "1" && -f "$vp_storm/Makefile" ]]; then
        bake_want="$bake_want
STORM /storm/Makefile"
    fi
    # Not optional content but a mode, recorded here so a host-side gate can
    # refuse a session pool before booting it (lc_require_image): login spawns
    # halcyond, and no shell ever reaches the serial console.
    if [[ "${THYLACINE_HALCYON_SESSION:-0}" != "0" ]]; then
        bake_want="$bake_want
SESSION /lib/halcyon/session"
    fi
    if [[ "${THYLACINE_BAKE_QUAKE:-1}" == "1" && -f "$vp_quake/id1/pak0.pak" ]]; then
        bake_want="$bake_want
QUAKE /quake/id1/pak0.pak"
    fi
    # The DOSBox chunks key on the SAME predicates their populate arms use
    # (flags AND stage), so an opted-out game is neither baked nor expected.
    if [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" && "${THYLACINE_BAKE_DUKE3D:-1}" == "1" && -f "$vp_duke3d/DUKE3D.GRP" ]]; then
        bake_want="$bake_want
DUKE3D /duke3d/DUKE3D.GRP"
    fi
    if [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" && "${THYLACINE_BAKE_TOMBRAIDER:-1}" == "1" && -f "$vp_tombraider/TOMB.EXE" ]]; then
        bake_want="$bake_want
TOMBRAIDER /tombraider/TOMB.EXE"
    fi
    if [[ "${THYLACINE_BAKE_DOSBOX:-1}" == "1" && -f "$vp_dbxconf" ]]; then
        bake_want="$bake_want
DBXCONF /lib/dosbox-x/dosbox-x.conf"
    fi
    if [[ "${THYLACINE_BAKE_WEBKIT:-0}" == "1" && -f "$vp_webkit/jsc" ]]; then
        bake_want="$bake_want
WEBKIT /webkit/jsc
SUNSPIDER /webkit/sunspider/run.js"
    fi
    if [[ "${THYLACINE_BAKE_WEBKIT:-0}" == "1" && -f "$vp_webkit/boosty" ]]; then
        bake_want="$bake_want
BOOSTY /webkit/boosty
BOOSTYNAME /webkit/bin/boosty
PAGEPAINT /webkit/pagepaint
PAGETEST /webkit/tests/page.html
PAGELOOP /webkit/tests/loop.html
PAGEREACH /webkit/tests/reach.html
PAGEKEEP /webkit/tests/keep.html
PAGEWORK /webkit/tests/keepworker.js
PAGEHOLD /webkit/tests/hold.html
WINDOWPAGE /webkit/tests/window.html"
    fi
    if [[ "${THYLACINE_BAKE_LIBS:-0}" == "1" && -x "$vp_libtests/var/icu_tests/bin/intltest" ]]; then
        bake_want="$bake_want
ICUTEST /var/icu_tests/bin/intltest
ICUDATA /var/icu_tests/test/testdata/out/testdata.dat
MF2DATA /var/testdata/message2/valid-tests.json"
    fi
    if [[ "${THYLACINE_BAKE_LIBS:-0}" == "1" && -x "$vp_libtests/var/lib_tests/bin/muster" ]]; then
        bake_want="$bake_want
MUSTER /var/lib_tests/bin/muster
PNGTESTS /var/lib_tests/libpng.manifest
JPEGTESTS /var/lib_tests/libjpeg-turbo.manifest
WEBPTESTS /var/lib_tests/libwebp.manifest
XMLTESTS /var/lib_tests/libxml2.manifest
XMLCONF /var/lib_tests/libxml2/src/libxml2-$XML_VER/xmlconf/xmlconf.xml
FTTESTS /var/lib_tests/freetype.manifest
FTFONT /var/lib_tests/freetype/src/freetype-$FT_VER/tests/data/As.I.Lay.Dying.ttf
HBTESTS /var/lib_tests/harfbuzz.manifest
HBFONTS /var/lib_tests/harfbuzz/src/harfbuzz-$HB_VER/perf/fonts/Roboto-Regular.ttf
FCTESTS /var/lib_tests/fontconfig.manifest
FCDATA /var/lib_tests/fontconfig/src/fontconfig-$FC_VER/test/4x6.pcf
SQLTESTS /var/lib_tests/sqlite.manifest
SQLDATA /var/lib_tests/sqlite/src/sqlite-src-$SQLITE_VNUM/test/fuzzdata8.db
SQLSUBS /var/lib_tests/sqlite/src/sqlite-src-$SQLITE_VNUM/mptest/crash02.subtest
SSLTESTS /var/lib_tests/openssl.manifest
SSLPROGS /var/lib_tests/openssl/build/test/openssl-tests
SSLDATA /var/lib_tests/openssl/src/openssl-$OPENSSL_VER/test/recipes/30-test_evp_data/evpciph_aes_common.txt
PSLTESTS /var/lib_tests/libpsl.manifest
PSLDATA /var/lib_tests/libpsl/src/libpsl-$PSL_VER/list/public_suffix_list.dat
CURLTESTS /var/lib_tests/curl.manifest
CURLTOOL /var/lib_tests/bin/curl
CURLEMBED /var/lib_tests/bin/curl-embed"
    fi
    if pool_data_stage fonts > /dev/null; then
        bake_want="$bake_want
FCCONF /etc/fonts/fonts.conf
FCAVAIL /usr/share/fontconfig/conf.avail/60-latin.conf
FCDTD /usr/share/xml/fontconfig/fonts.dtd
FCMATCH /usr/bin/fc-match
FONTSANS /lib/font/DejaVuSans.ttf
FONTSERIF /lib/font/DejaVuSerif.ttf
FONTMONO /lib/font/DejaVuSansMono.ttf
FONTPLEX /lib/font/IBMPlexSans-Regular.ttf"
    fi

    local bake_missing=""
    local bake_present=""
    while read -r bl bp; do
        [[ -n "$bl" ]] || continue
        if on_disk stat "$bp" >/dev/null 2>&1; then
            bake_present="$bake_present $bl"
        else
            bake_missing="$bake_missing $bl($bp)"
        fi
    done <<< "$bake_want"

    if [[ -n "$bake_missing" ]]; then
        echo "==> populate pool: BAKE VERIFY FAILED -- staged and requested, but NOT in the pool:$bake_missing" >&2
        echo "    A harness that boots this image would exercise the payload's ABSENCE and" >&2
        echo "    report PASS identically to a run that had verified it (#101)." >&2
        kill -TERM "$stratumd_pid"; exit 1
    fi
    echo "==> populate pool: bake config CLADE=${THYLACINE_BAKE_CLADE:-0} GOROOT=${THYLACINE_BAKE_GOROOT:-1}; payloads verified PRESENT in the pool:${bake_present:- (none gated on)}"
    # The same verdict, for the host-side gates (lc_pool_has): appended to the
    # mint's pool-contents, which the mint rewrote fresh for this bake, so a
    # populate that dies before here leaves no payloads line and every gate
    # skips. A gate that asked a STAGE instead ran ls-jsc against a pool baked
    # without WebKit, because an earlier bake had left build/webkit/stage behind.
    printf 'payloads=%s\n' "${bake_present# }" >> "$BUILD_DIR/pool-contents"
    no_builder_paths "the pool's single files" "$pool_files" || { kill -TERM "$stratumd_pid"; exit 1; }
    people_image met || { kill -TERM "$stratumd_pid"; exit 1; }
    rm -rf "$pool_files"
    # Each tree was looked at above, and with one of the two in it, a file that people do not get, or without one that
    # they do, an image for people ended there. A line for each look, for a pool of before one of them has only the others.
    [[ "$first_start" != ON ]] || printf 'builder-paths=none\ntest-secrets=none\npeople-list=kept\n' >> "$BUILD_DIR/pool-contents"
    bc_sources | tr ' ' '=' >> "$BUILD_DIR/pool-contents"
    # Which disk all of this is about, by the text that no other has (macrunner/pack-guest.py asks).
    printf 'system-disk=%s\n' "$(shasum -a 256 < "$fixtures/system-disk.version.new" | cut -d' ' -f1)" >> "$BUILD_DIR/pool-contents"

    # Clean stratumd shutdown: SIGTERM then wait. stratumd unmounts the
    # pool + flushes on its way out, so the pool.img bytes after this
    # wait are the steady state joey will see when it mounts via 9P.
    kill -TERM "$stratumd_pid" "$system_pid"
    local ended=0
    [[ "$stratumd_pid" == "$system_pid" ]] || wait "$stratumd_pid" 2>/dev/null || ended=$?
    wait "$system_pid" 2>/dev/null || ended=$?
    [[ "$ended" == 0 ]] || { echo "==> populate pool: a file server ended with $ended, and what it held may not be on its disk" >&2; exit 1; }
    mv "$fixtures/system-disk.version.new" "$fixtures/system-disk.version" || exit 1
    rm -f "$sock_path" "$system_sock"
    # Clear the trap; happy path is done.
    trap - EXIT INT TERM
    echo "==> populate pool: stratumd shut down cleanly; pool.img populated"

    # Refresh the pool/key snapshot twins from the just-populated COHERENT
    # pair. The twins are the per-boot restore source (the gate's
    # pool_restore + manual roll recovery); before this they were a manual
    # convention, so a re-bake regenerating pool + key left STALE twins --
    # and a subsequent restore then pairs an old-key pool with the
    # fresh-key ramfs, which stratumd greets with STM_EBADTAG (-201, AEAD
    # verification failure) on its first read. cp -c = APFS clonefile.
    cp -c "$pool_img" "$pool_img.baked-snapshot" 2>/dev/null \
        || cp "$pool_img" "$pool_img.baked-snapshot"
    cp -c "$keyfile" "$keyfile.baked-snapshot" 2>/dev/null \
        || cp "$keyfile" "$keyfile.baked-snapshot"
    echo "==> populate pool: snapshot twins refreshed (pool.img/system.key .baked-snapshot)"
}

# rust_fork_holds <fork dir> <patch> <libc dir>: every hunk of the patch is in the
# fork. A fork with half of it builds, and what is missing shows only when a program
# runs (std's Command answered ENOSYS on such an image). The patch names one machine's
# path for std's libc, so <libc dir> stands in for it. Prints what the fork lacks.
rust_fork_holds() {
    local out
    if out="$(sed "s|^+libc = { path = .*|+libc = { path = \"$3\" }|" "$2" \
              | patch -p1 -R --dry-run -f -d "$1" 2>&1)"; then
        return 0
    fi
    echo "    $1 does not hold ${2#"$REPO_ROOT"/}:" >&2
    awk '/^patching file/ { f = $0; next }
         /hunks? (failed|FAILED)/ { print "      " f ": " $0; said = 1; next }
         { rest = rest "      " $0 "\n" }
         END { if (!said) printf "%s", rest }' <<< "$out" >&2
    return 1
}

build_rust_progs() {
    # Track R (Rust std port), R-1 witness. Cross-build the first cargo-built
    # Rust `std` program (usr/ports/rust/r1-hello) for aarch64-unknown-thylacine
    # via `-Z build-std` over the forked libc + the patched rust-src, link it
    # with pouch-clang (a static ET_EXEC -- the pouch-hello shape kernel/elf.c
    # accepts), strip it, and stage it at $progs_out/r1hello so build_ramfs bakes
    # /r1hello. Witnessed by tools/interactive/rust-std-hello.exp.
    # See usr/ports/rust/README.md "R-1" + usr/ports/rust/patches/README.md.
    #
    # GATED on the full track-R toolset (the pinned nightly + a rust-src carrying
    # the thylacine patch + the ../libc-thylacine fork + pouch-clang). This is an
    # out-of-tree fork build only the track-R dev box carries; absent any piece
    # it SKIPS cleanly (announced) so a normal image build never requires the
    # Rust std toolchain. A fork that is there and holds only a part of this tree's
    # patches stops the build.
    local rust_dir="$REPO_ROOT/usr/ports/rust"
    local crate_dir="$rust_dir/r1-hello"
    local target_json="$rust_dir/aarch64-unknown-thylacine.json"
    local triple="aarch64-unknown-thylacine"
    local nightly="nightly-2026-09-20"
    local libc_fork="${LIBC_THYLACINE:-$HOME/projects/libc-thylacine}"
    local progs_out="$BUILD_DIR/pouch/progs"
    local target_dir="$BUILD_DIR/rust/r1-hello"
    local staged="$progs_out/r1hello"
    local pouch_clang="$REPO_ROOT/tools/pouch-clang"
    local llvm_strip="$LLVM_PREFIX/bin/llvm-strip"
    local readelf="$LLVM_PREFIX/bin/llvm-readelf"

    # --- gates: skip cleanly (announced) unless the whole track-R toolset is present ---
    command -v cargo >/dev/null 2>&1 \
        || { ledger "rust progs: SKIP (no cargo -- track-R toolchain absent)"; return 0; }
    rustc "+$nightly" --version >/dev/null 2>&1 \
        || { ledger "rust progs: SKIP (pinned $nightly not installed)"; return 0; }
    local rust_src_root
    rust_src_root="$(rustc "+$nightly" --print sysroot 2>/dev/null)/lib/rustlib/src/rust"
    local std_build="$rust_src_root/library/std/build.rs"
    local errno_arm="$rust_src_root/library/std/src/sys/io/error/unix.rs"
    if [[ ! -f "$std_build" ]] || ! grep -q 'thylacine' "$std_build"; then
        ledger "rust progs: SKIP (rust-src absent or missing the thylacine patch -- see usr/ports/rust/patches/README.md)"
        return 0
    fi
    [[ -d "$libc_fork" ]] || { ledger "rust progs: SKIP ($libc_fork fork absent)"; return 0; }
    [[ -x "$pouch_clang" ]] || { ledger "rust progs: SKIP (tools/pouch-clang absent)"; return 0; }

    # std takes its libc from the path in its own Cargo.toml, whatever this script
    # was told, so both have to name one directory.
    local std_libc
    std_libc="$(sed -n 's|^libc = { path = "\(.*\)" }$|\1|p' "$rust_src_root/library/Cargo.toml")"
    if [[ ! "$std_libc" -ef "$libc_fork" ]]; then
        echo "    rust progs: std takes libc from '$std_libc' ($rust_src_root/library/Cargo.toml), not from $libc_fork" >&2
        exit 1
    fi
    local held=1
    rust_fork_holds "$rust_src_root" "$rust_dir/patches/rust-src-thylacine.patch" "$std_libc" || held=0
    rust_fork_holds "$libc_fork" "$rust_dir/patches/libc-0.2.189-thylacine.patch" "$std_libc" || held=0
    if [[ "$held" == "0" ]]; then
        echo "    rust progs: bring the forks up to the patches first (usr/ports/rust/patches/README.md)" >&2
        exit 1
    fi

    # The link pulls libc.a + the static-PIE CRT from the pouch sysroot; ensure
    # it (build_pouch_progs already did when we run in the chain, but
    # `tools/build.sh rust-progs` may be invoked standalone).
    local sysroot="$BUILD_DIR/sysroot"
    if sysroot_is_stale; then
        echo "==> rust progs: pouch sysroot missing/stale -- building it first"
        build_sysroot
    fi
    # libunwind.a is NOT one of those: build_sysroot makes musl + compiler-rt +
    # libsodium, while libunwind comes from build_libcxx (the LLVM-fork C++
    # runtime). `panic = "unwind"` links -lunwind, so this is a REAL dependency
    # and it is ENSURED here rather than assumed from call order. It has to be:
    # R-1 linked only because an earlier build had left libunwind.a in the
    # sysroot, and the first pouch-patch change to rebuild the sysroot from
    # pristine broke the link -- i.e. this never built from a clean tree.
    if [[ ! -f "$sysroot/lib/libunwind.a" ]]; then
        echo "==> rust progs: libunwind.a absent -- building the C++ runtime first"
        build_libcxx
    fi
    [[ -f "$sysroot/lib/libunwind.a" ]] \
        || { ledger "rust progs: SKIP (no libunwind.a -- the LLVM fork is absent, so panic=unwind cannot link)"; return 0; }
    mkdir -p "$progs_out"

    # Staleness: reuse the staged /r1hello when it is newer than every input.
    # This ALSO defeats the build-std fingerprint trap -- `-Z build-std` silently
    # reuses a stale libc/std rlib on a libc/rust-src SOURCE edit and reports a
    # false result, so a source change must force the from-scratch rebuild
    # (rm -rf target_dir) that build-std needs in order to see it.
    #
    # The rust-src half is DERIVED, not a name list: `grep -rl thylacine` finds
    # EVERY patched std file (stock rust-src has zero thylacine mentions), so a
    # newly-patched file (e.g. sys/fd/unix.rs) can never be silently missed the
    # way a hand-kept `$std_build $errno_arm` list would be -- a guard pinned to
    # a derived value cannot go stale.
    # Dates alone do not tell another pair of forks (RUSTUP_HOME, LIBC_THYLACINE)
    # with older files, so the staged program keeps beside it what it was made of.
    local forks_id
    forks_id="$( { grep -rl 'thylacine' "$rust_src_root/library" "$libc_fork/src" "$libc_fork/build.rs" \
                   | LC_ALL=C sort | tr '\n' '\0' | xargs -0 shasum -a 256; } | shasum -a 256 | cut -d' ' -f1)"
    local fresh=1  # 1 = must rebuild
    if [[ -f "$staged" && "$(cat "$staged.forks" 2>/dev/null || true)" == "$forks_id" ]]; then
        fresh=0
        local input
        # The program is static: a libc.a or libunwind.a made since is not the one it has.
        for input in "$crate_dir" "$libc_fork/src" "$target_json" "$sysroot/lib/libc.a" "$sysroot/lib/libunwind.a"; do
            if [[ -n "$(find "$input" -type f -newer "$staged" 2>/dev/null)" ]]; then
                fresh=1; break
            fi
        done
        if [[ "$fresh" == "0" ]]; then
            # EVERY branch below must end with status 0. This runs under
            # `set -euo pipefail`, where a trailing `[[ ... ]] &&` that tests
            # FALSE returns 1 and errexit kills the whole build with NO message.
            # That is exactly how this block died: the old form piped grep into a
            # `while ... [[ -nt ]] && { echo; break; }`, so when nothing was newer
            # -- the steady-state REUSE case, i.e. the only path a second
            # consecutive build takes -- the loop returned 1, pipefail propagated
            # it to the assignment, and the build stopped silently right after
            # pouch-hello-cxx. The do-nothing path was the one path never run.
            # Process substitution (not a pipeline) keeps pipefail out of it, and
            # `|| true` covers grep's no-match exit; `fresh` is set directly so
            # there is no trailing `&&` left to return 1.
            local pf
            while IFS= read -r pf; do
                if [[ -n "$pf" && "$pf" -nt "$staged" ]]; then
                    fresh=1
                    break
                fi
            done < <(grep -rl 'thylacine' "$rust_src_root/library/std/src" 2>/dev/null || true)
        fi
    fi
    if [[ "$fresh" == "0" ]]; then
        ledger "rust progs: r1hello REUSED (cached + up-to-date; force by touching a rust source, or 'tools/build.sh clean')"
        return 0
    fi

    echo "==> rust prog: r1hello (cargo std hello for $triple)"
    # build-std STALENESS TRAP: a from-scratch target dir is the definitive fix
    # -- `-Z build-std` does not reliably rebuild a patched libc or re-run std's
    # build.rs on a source edit; it reuses a stale rlib.
    rm -rf "$target_dir"
    mkdir -p "$target_dir"

    # Invoke from a NEUTRAL cwd ($BUILD_DIR), NOT the crate dir, and reach the
    # crate via --manifest-path. r1-hello sits under usr/, whose
    # usr/.cargo/config.toml replaces crates-io with the native no_std
    # workspace's vendored third_party/rust -- which (correctly) has none of
    # std's build-std deps (hashbrown, gimli, object, ...). Cargo's config
    # discovery walks up from the INVOCATION cwd, so building from $BUILD_DIR
    # (no .cargo/config ancestor, no global config) bypasses that replacement
    # and resolves the deps from the real registry. --offline uses the ~/.cargo
    # cache (a full `build-std=std` build populates it; a fresh box primes it
    # once with network). The nightly is pinned via `+$nightly`, not the
    # rust-toolchain.toml upward-walk, so a neutral cwd is safe.
    #
    # pouch-clang is the link driver (JSON linker-flavor=gnu-cc). The env pins
    # the absolute wrapper (the JSON names it bare, which would otherwise need it
    # on PATH) and the sysroot it links against. `-Z json-target-spec` is
    # required on this nightly to accept a .json target; panic_unwind rides in
    # via build-std=std under the target's panic-strategy=unwind.
    ( cd "$BUILD_DIR" \
      && CARGO_TARGET_AARCH64_UNKNOWN_THYLACINE_LINKER="$pouch_clang" \
         POUCH_SYSROOT="$BUILD_DIR/sysroot" LLVM_PREFIX="$LLVM_PREFIX" LLD_PREFIX="$LLD_PREFIX" \
         cargo "+$nightly" build --config "$(rust_source_names "$triple")" --release \
           -Z build-std=core,alloc,std \
           -Z json-target-spec \
           --target "$target_json" \
           --manifest-path "$crate_dir/Cargo.toml" \
           --target-dir "$target_dir" \
           --offline ) \
      || { echo "    r1hello: cargo build FAILED" >&2; exit 1; }

    local built="$target_dir/$triple/release/r1hello"
    [[ -f "$built" ]] || { echo "    r1hello: expected binary missing at $built" >&2; exit 1; }

    if [[ -x "$llvm_strip" ]]; then
        "$llvm_strip" -o "$staged" "$built" \
            || { echo "    r1hello: llvm-strip FAILED" >&2; exit 1; }
    else
        cp "$built" "$staged"
    fi
    chmod 0755 "$staged"

    # Verify the loader-required shape (ET_EXEC, no PT_DYNAMIC), same as
    # build_pouch_progs -- a DYNAMIC PIE would fault at exec, not here.
    local elf_hdr elf_phdrs
    elf_hdr="$("$readelf" -h "$staged")"
    elf_phdrs="$("$readelf" -l "$staged")"
    case "$elf_hdr" in
        *"Type:"*EXEC*) ;;
        *) echo "    r1hello: not ET_EXEC -- kernel/elf.c would reject it" >&2; exit 1 ;;
    esac
    case "$elf_phdrs" in
        *DYNAMIC*) echo "    r1hello: has PT_DYNAMIC -- kernel/elf.c would reject it" >&2; exit 1 ;;
    esac
    printf '%s\n' "$forks_id" > "$staged.forks"
    ledger "rust progs: r1hello BUILT ($(wc -c < "$staged" | tr -d ' ') bytes, ET_EXEC static, staged /r1hello)"
}

build_pouch_progs() {
    # Phase 6 (Pouch) — cross-compile the pouch POSIX test programs (the
    # hello binaries) against the pouch sysroot. These are the first
    # POSIX C programs Thylacine runs: hosted (musl CRT + libc.a), not
    # freestanding. See docs/reference/78-pouch.md + docs/POUCH-DESIGN.md §14.
    #
    # Two steps, deliberately:
    #   1. compile each .c with tools/pouch-clang (clang as the compiler).
    #   2. link with tools/pouch-ld, which invokes ld.lld directly. clang as
    #      the *link driver* cannot be used: for the unknown "thylacine" OS on
    #      a macOS host clang falls into the Darwin toolchain and emits Mach-O
    #      linker arguments. The compiler path is unaffected.
    #
    # pouch-ld produces a static, non-PIE ET_EXEC with page-aligned PT_LOAD
    # file offsets (-z separate-loadable-segments) — the layout kernel/elf.c +
    # exec_map_segment accept with no kernel change — and supplies the CRT +
    # libc.a. See docs/reference/78-pouch.md.
    #
    # The sysroot must exist; it is built on demand here if absent
    # (build_sysroot, ~1-2 min). A patch-series change needs an explicit
    # `tools/build.sh sysroot` to refresh it — this step reuses what it finds.
    local sysroot="$BUILD_DIR/sysroot"
    local progs_out="$BUILD_DIR/pouch/progs"
    local src_dir="$REPO_ROOT/usr/pouch-hello"
    local pouch_clang="$REPO_ROOT/tools/pouch-clang"
    local pouch_ld="$REPO_ROOT/tools/pouch-ld"
    local readelf="$LLVM_PREFIX/bin/llvm-readelf"

    if sysroot_is_stale; then
        if [[ -f "$sysroot/lib/libc.a" ]]; then
            echo "==> pouch progs: sysroot STALE (a pouch patch is newer than libc.a) — rebuilding it first"
        else
            echo "==> pouch progs: sysroot incomplete — building it first"
        fi
        build_sysroot
    else
        ledger "sysroot: REUSED (cached + up-to-date; force with 'tools/build.sh sysroot', or 'tools/build.sh clean' for a full nuke)"
    fi

    # Preserve stratumd (and other future daemon binaries) installed by
    # build_stratumd into the same $progs_out directory. Only remove the
    # pouch-hello-* binaries we're about to rebuild, by-name.
    mkdir -p "$progs_out"
    rm -f "$progs_out"/pouch-hello*.o "$progs_out"/pouch-hello*

    local prog
    for prog in pouch-hello pouch-hello-stdio pouch-hello-printf pouch-hello-malloc pouch-hello-mallocng-torture pouch-hello-threads pouch-hello-cancel pouch-hello-exitgroup pouch-hello-poll pouch-hello-getrandom pouch-hello-sockets pouch-hello-net pouch-hello-pair pouch-hello-dgram pouch-hello-stream pouch-hello-signals pouch-hello-sodium pouch-hello-argv pouch-hello-fault pouch-hello-pty pouch-hello-fopen pouch-hello-fd pouch-hello-links pouch-hello-times pouch-hello-tz pouch-hello-locks pouch-hello-fs pouch-hello-env pouch-hello-spawn pouch-hello-susp pouch-hello-reentry pouch-hello-identity pouch-hello-mem pouch-hello-guard pouch-hello-jitthunk pouch-hello-descriptor-ops pouch-hello-dup2-self pouch-hello-handle-query pouch-hello-spawn-actions pouch-hello-fdfull; do
        echo "==> pouch prog: $prog"
        # 1. compile (clang). -nostdinc + -isystem: pouch owns the include
        #    path. -fno-pie: non-PIC codegen for a fixed-address ET_EXEC.
        #    The JIT write-thunk probe takes the encoding JavaScriptCore uses
        #    from usr/lib/thylajit, not a copy.
        local extra_cflags=()
        case "$prog" in
            pouch-hello-jitthunk) extra_cflags=( -I"$REPO_ROOT/usr/lib/thylajit" ) ;;
            # These call the kernel through libt's header-inline wrappers: the
            # native descriptor witnesses, which the ls-descriptors gate runs,
            # and the spawn probe, which makes an account for its child.
            pouch-hello-descriptor-ops|pouch-hello-dup2-self|pouch-hello-handle-query|pouch-hello-spawn)
                extra_cflags=( -I"$REPO_ROOT/usr/lib/libt/include" ) ;;
        esac
        "$pouch_clang" -std=gnu11 -O2 -Wall -Wextra \
            -nostdinc -isystem "$sysroot/include" -fno-pie \
            ${extra_cflags[@]+"${extra_cflags[@]}"} \
            -c "$src_dir/$prog.c" -o "$progs_out/$prog.o"
        # 2. link via tools/pouch-ld — it drives ld.lld directly with the
        #    pouch link line and supplies the CRT + libc.a. Per-binary
        #    libsets pull in extra archives (e.g., libsodium for the
        #    sub-chunk 14 proving binary). -L<sysroot>/lib precedes
        #    -lsodium so the linker finds libsodium.a alongside libc.a.
        local extra_libs=()
        case "$prog" in
            pouch-hello-sodium) extra_libs=( -L"$sysroot/lib" -lsodium ) ;;
        esac
        # ${arr[@]+"${arr[@]}"} expands to nothing when arr is empty (which
        # the default `${arr[@]}` cannot under `set -u`); the if-set guard
        # is the canonical bash idiom.
        POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
            "$pouch_ld" "$progs_out/$prog.o" \
            ${extra_libs[@]+"${extra_libs[@]}"} \
            -o "$progs_out/$prog"
        # verify the layout the kernel ELF loader requires: ET_EXEC, no
        # PT_DYNAMIC. A loader-incompatible binary fails here, not at boot.
        # readelf output is captured first (a `grep -q` pipeline would
        # SIGPIPE the producer and, under pipefail, read as a failure).
        local elf_hdr elf_phdrs
        elf_hdr="$("$readelf" -h "$progs_out/$prog")"
        elf_phdrs="$("$readelf" -l "$progs_out/$prog")"
        case "$elf_hdr" in
            *"Type:"*EXEC*) ;;
            *) echo "    $prog: not ET_EXEC — kernel/elf.c would reject it" >&2
               exit 1 ;;
        esac
        case "$elf_phdrs" in
            *DYNAMIC*) echo "    $prog: has PT_DYNAMIC — kernel/elf.c would reject it" >&2
                       exit 1 ;;
        esac
        echo "    $prog: $(wc -c < "$progs_out/$prog" | tr -d ' ') bytes (ET_EXEC, static)"
    done

    # B-1d: the dlopen prover and the plugin it loads. A dynamic PIE and a .so
    # need the fork's driver and the sysroot's libc.so, so a sysroot without
    # libc.so (no LLVM fork) builds neither, and joey reports the prover absent.
    rm -f "$progs_out/libdlprobe.so"
    if [[ -f "$sysroot/lib/libc.so" ]]; then
        echo "==> pouch prog: pouch-hello-dlopen + libdlprobe.so (B-1d)"
        "$pouch_clang" -std=gnu11 -O2 -Wall -Wextra \
            -nostdinc -isystem "$sysroot/include" -fPIC \
            -c "$src_dir/pouch-hello-dlopen-lib.c" -o "$progs_out/pouch-hello-dlopen-lib.o"
        POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
            "$pouch_ld" -shared "$progs_out/pouch-hello-dlopen-lib.o" \
            -o "$progs_out/libdlprobe.so"
        "$pouch_clang" -std=gnu11 -O2 -Wall -Wextra \
            -nostdinc -isystem "$sysroot/include" -fPIE \
            -c "$src_dir/pouch-hello-dlopen.c" -o "$progs_out/pouch-hello-dlopen.o"
        POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
            "$pouch_ld" -pie "$progs_out/pouch-hello-dlopen.o" \
            -o "$progs_out/pouch-hello-dlopen"
        # Each shape the prover's legs lean on, checked here so a link that
        # quietly produced something else fails the build, not the boot.
        local f hdr phdrs dyn bad loads
        for f in pouch-hello-dlopen libdlprobe.so; do
            hdr="$("$readelf" -h "$progs_out/$f")"
            phdrs="$("$readelf" -lW "$progs_out/$f")"
            dyn="$("$readelf" -dW "$progs_out/$f")"
            bad=""
            case "$hdr" in *"Type:"*DYN*) ;; *) bad+=" not-ET_DYN" ;; esac
            case "$dyn" in *"(NEEDED)"*"[libc.so]"*) ;; *) bad+=" no-DT_NEEDED-libc.so" ;; esac
            case "$dyn" in *TEXTREL*) bad+=" has-TEXTREL" ;; esac
            if [[ "$f" == pouch-hello-dlopen ]]; then
                case "$phdrs" in
                    *"[Requesting program interpreter: /lib/libc.so]"*) ;;
                    *) bad+=" interpreter-not-/lib/libc.so" ;;
                esac
            else
                case "$phdrs" in *INTERP*) bad+=" has-PT_INTERP" ;; esac
                case "$phdrs" in *GNU_RELRO*) ;; *) bad+=" no-PT_GNU_RELRO" ;; esac
                # Flg prints as "R E" for read+exec: join the fields between
                # MemSiz and Align.
                loads="$(awk '$1 == "LOAD" { f = ""; for (i = 7; i < NF; i++) f = f $i
                                             printf "%s%s", sep, f; sep = "," }' <<<"$phdrs")"
                [[ "$loads" == "R,RE,RW,RW" ]] || bad+=" loads=$loads(want-R,RE,RW,RW)"
            fi
            if [[ -n "$bad" ]]; then
                echo "    $f: FAILED shape check:$bad" >&2
                exit 1
            fi
            echo "    $f: $(wc -c < "$progs_out/$f" | tr -d ' ') bytes (ET_DYN, against libc.so)"
        done
    else
        echo "==> pouch prog: pouch-hello-dlopen SKIPPED (no libc.so in the sysroot)"
    fi
    echo "==> pouch progs built under $progs_out"
}

build_sdl2() {
    # G-7a (the SDL seam; docs/TAPESTRY.md section 9/18.9) -- cross-build
    # SDL2 for aarch64-thylacine and install libSDL2.a + headers into the
    # pouch sysroot, libsodium-style (hand config, no autotools), then
    # build the /sdl-probe proving binary.
    #
    # The vendored tree (third_party/SDL2, pruned-pristine per its
    # PRUNE-MANIFEST.md) is COPIED into build/pouch/sdl2-src, the
    # usr/ports/sdl2/patches series is applied to the copy (the pouch
    # musl idiom -- the vendor tree is never edited), the hand
    # SDL_config.h overwrites the copy's include/SDL_config.h, and OUR
    # thylacine video driver (usr/ports/sdl2/thylacine/) is copied in as
    # src/video/thylacine/. The prune IS the compile list: every .c in
    # the copied tree compiles under the config (src/main is excluded --
    # apps own main()).
    local sysroot="$BUILD_DIR/sysroot"
    local sdl_vendor="$REPO_ROOT/third_party/SDL2"
    local port_dir="$REPO_ROOT/usr/ports/sdl2"
    local sdl_src="$BUILD_DIR/pouch/sdl2-src"
    local sdl_obj="$BUILD_DIR/pouch/sdl2-obj"
    local progs_out="$BUILD_DIR/pouch/progs"
    local clang="$LLVM_PREFIX/bin/clang"
    local ar_tool="$LLVM_PREFIX/bin/llvm-ar"
    local archive="$sysroot/lib/libSDL2.a"

    if [[ ! -f "$sdl_vendor/src/SDL.c" ]]; then
        echo "==> sdl2: vendored source missing at $sdl_vendor" >&2
        exit 1
    fi
    if sysroot_is_stale; then
        echo "==> sdl2: pouch sysroot missing/stale -- building it first"
        build_sysroot
    fi

    # Staleness: reuse the archive when it is newer than every input
    # (the vendored tree + the port dir + usr/sdl-probe + usr/gl-sdl-prove +
    # usr/lib/thylajit + libc.a).
    #
    # A cache key must name every artifact the target PROMISES *and* every
    # input it CONSUMES. Both halves have now failed here, once each:
    #
    #   outputs (#138) -- libSDL2.a and sdl-probe are written before the
    #     gl-sdl-prove link runs, so a link failure left exactly the two files
    #     this guard used to check, and the next invocation reported REUSED for
    #     a build whose last step had failed.
    #   inputs (#139) -- gl-sdl-prove.c gained `#include "thyla_capjit.h"` in
    #     #138 and the guard was widened to watch usr/gl-sdl-prove but NOT the
    #     header's directory. Editing the header therefore did not invalidate
    #     the cache: the #139 GL gate ran a 27-minute-old binary that predated
    #     the fix under test and failed 3/3 for a reason that had nothing to do
    #     with the change. Adding a dependency means adding it HERE too.
    #
    # (The output half is only required when the GL archives are present;
    # without them the skip is legitimate and the binary legitimately absent.)
    local gl_prove="$BUILD_DIR/clade/gl/gl-sdl-prove"
    local gl_needed=""
    [[ -f "$BUILD_DIR/clade/gl/lib/libOSMesa.a" ]] && gl_needed=1

    # #239: which GL backend this archive gets compiled with. The Mesa headers
    # are fetched, not vendored, AND they land inside build/sysroot/include --
    # a directory build_sysroot recreates. So their absence is the normal state
    # of a fresh checkout and the eventual state of every machine that rebuilds
    # its sysroot, not an exceptional one. Absent them, the nogl backend
    # compiles in place of SDL_thylacineopengl.c (usr/ports/sdl2/thylacine-nogl)
    # and the archive is GL-less rather than unbuildable.
    #
    # It is a THIRD term of the cache key, not a build-time detail: the mode is
    # an INPUT the archive consumed, and nothing in the timestamp comparison can
    # see it change. Fetching the headers into an up-to-date tree moves no file
    # this guard stats, so without the sentinel the next build would report
    # REUSED and keep serving the GL-less archive -- and worse, a later
    # gl-sdl-prove would link the real libOSMesa.a against it. Same lesson as
    # the two above, third axis.
    local gl_hdr=""
    [[ -f "$sysroot/include/GL/osmesa.h" ]] && gl_hdr=1
    local gl_mode_file="$sysroot/lib/.libSDL2.gl-mode"
    local gl_mode="nogl"
    [[ -n "$gl_hdr" ]] && gl_mode="gl"

    if [[ -f "$archive" && -f "$progs_out/sdl-probe" && -f "$progs_out/sdl-audio-probe" ]] &&
       [[ -z "$gl_needed" || -f "$gl_prove" ]] &&
       [[ -f "$gl_mode_file" ]] &&
       [[ "$(cat "$gl_mode_file" 2>/dev/null)" == "$gl_mode" ]]; then
        local stale
        stale="$(find "$sdl_vendor" "$port_dir" "$REPO_ROOT/usr/sdl-probe" \
                      "$REPO_ROOT/usr/sdl-audio-probe" \
                      "$REPO_ROOT/usr/gl-sdl-prove" \
                      "$REPO_ROOT/usr/lib/thylajit" \
                      -type f -newer "$archive" -print -quit 2>/dev/null)"
        # The FETCHED archive is a link input too (#204; the #139 class one
        # input further out): a builder round that refreshes libOSMesa.a must
        # invalidate gl-sdl-prove, or the GL gate tests a binary that predates
        # the fetch. Rare enough that the full rebuild it forces is fine.
        local gl_stale=""
        [[ -n "$gl_needed" && "$BUILD_DIR/clade/gl/lib/libOSMesa.a" -nt "$gl_prove" ]] \
            && gl_stale=1
        if [[ -z "$stale" && -z "$gl_stale" && ! "$sysroot/lib/libc.a" -nt "$archive" ]]; then
            ledger "libSDL2.a: REUSED (cached + up-to-date, $gl_mode)"
            return 0
        fi
    fi

    echo "==> building SDL2 2.32.10 (aarch64-thylacine)"
    # Invalidate the sentinel BEFORE the first artifact write. Writing it
    # last (below) only covers the fresh-checkout case; on a REBUILD the
    # old sentinel would survive a build killed mid-ar and vouch for the
    # partial archive.
    rm -f "$gl_mode_file"
    rm -rf "$sdl_src" "$sdl_obj"
    mkdir -p "$sdl_src" "$sdl_obj"
    cp -R "$sdl_vendor/src" "$sdl_src/src"
    cp -R "$sdl_vendor/include" "$sdl_src/include"

    local p
    for p in "$port_dir"/patches/*.patch; do
        # The pouch series' rules (apply_patch_exact); every port patch meets them.
        apply_patch_exact "$sdl_src" "$p" "sdl2"
    done
    cp "$port_dir/SDL_config.h" "$sdl_src/include/SDL_config.h"
    mkdir -p "$sdl_src/src/video/thylacine" "$sdl_src/src/audio/thylacine"
    cp "$port_dir"/thylacine/*.c "$port_dir"/thylacine/*.h \
        "$sdl_src/src/video/thylacine/"
    # The audio backend belongs in the audio tree (it includes ../SDL_sysaudio.h);
    # the port keeps every thylacine backend in one source dir, so re-home it.
    mv "$sdl_src/src/video/thylacine/SDL_thylacineaudio."* \
        "$sdl_src/src/audio/thylacine/"

    # #239: swap the GL backend in the COPY, so the glob below stays the
    # compile list and exactly one of the two is ever compiled. Announced, not
    # silent: this is a real capability the archive will not have, and a build
    # that quietly drops one reads exactly like a build that has it.
    if [[ -z "$gl_hdr" ]]; then
        rm -f "$sdl_src/src/video/thylacine/SDL_thylacineopengl.c"
        cp "$port_dir"/thylacine-nogl/*.c "$sdl_src/src/video/thylacine/"
        echo "    NO GL: $sysroot/include/GL/osmesa.h is absent -- building the"
        echo "           GL-less backend (#239). SDL programs build and run;"
        echo "           SDL_GL_CreateContext reports no OSMesa. Fetch the Mesa"
        echo "           headers per usr/ports/mesa/README.md for a GL archive."
    fi

    local cflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a -moutline-atomics
                   -std=gnu11 -O2 -fno-pic -fomit-frame-pointer
                   -fno-stack-protector
                   -nostdlibinc -isystem "$sysroot/include"
                   -I"$sdl_src/include"
                   -I"$REPO_ROOT/usr/lib/libt/include"
                   -I"$REPO_ROOT/usr/lib/thylajit"
                   -D_GNU_SOURCE=1 -D__thylacine__=1 )

    # The compile list: glob the pruned tree (deterministic order).
    local srcs=()
    while IFS= read -r p; do
        srcs+=( "$p" )
    done < <(cd "$sdl_src" && find src -name '*.c' ! -path 'src/main/*' | sort)

    local n=0 f obj
    for f in "${srcs[@]}"; do
        obj="$sdl_obj/$(echo "${f#src/}" | tr '/' '_').o"
        "$clang" "${cflags[@]}" -c "$sdl_src/$f" -o "$obj"
        n=$((n + 1))
    done
    echo "    compiled $n objects"

    rm -f "$archive"
    "$ar_tool" rcs "$archive" "$sdl_obj"/*.o

    # Headers -> sysroot/include/SDL2/ (post-patch copy, so the installed
    # SDL_config.h is the thylacine one).
    rm -rf "$sysroot/include/SDL2"
    mkdir -p "$sysroot/include/SDL2"
    cp "$sdl_src/include"/*.h "$sysroot/include/SDL2/"
    echo "    libSDL2.a $(wc -c < "$archive" | tr -d ' ') bytes; headers -> include/SDL2/"

    # The proving binary: /sdl-probe (usr/sdl-probe/sdl-probe.c) -- an SDL
    # app drawing the quadrant pattern through the full SDL_thylacine ->
    # tapestry path. Installed into $progs_out so build_ramfs bakes it.
    mkdir -p "$progs_out"
    "$clang" "${cflags[@]}" -Wall -Wextra -I"$sysroot/include/SDL2" \
        -c "$REPO_ROOT/usr/sdl-probe/sdl-probe.c" -o "$progs_out/sdl-probe.o"
    POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
        "$REPO_ROOT/tools/pouch-ld" "$progs_out/sdl-probe.o" \
        -L"$sysroot/lib" -lSDL2 \
        -o "$progs_out/sdl-probe"
    rm -f "$progs_out/sdl-probe.o"
    echo "    sdl-probe: $(wc -c < "$progs_out/sdl-probe" | tr -d ' ') bytes (ET_EXEC, static)"

    # The audio witness: /sdl-audio-probe (usr/sdl-audio-probe/) -- an SDL app
    # streaming a 1 kHz + 2 kHz chord through SDL_thylacineaudio -> a Nocturne
    # voice. Baked by build_ramfs; joey runs it under thylacine.sdlaudio.
    "$clang" "${cflags[@]}" -Wall -Wextra -I"$sysroot/include/SDL2" \
        -c "$REPO_ROOT/usr/sdl-audio-probe/sdl-audio-probe.c" -o "$progs_out/sdl-audio-probe.o"
    POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
        "$REPO_ROOT/tools/pouch-ld" "$progs_out/sdl-audio-probe.o" \
        -L"$sysroot/lib" -lSDL2 \
        -o "$progs_out/sdl-audio-probe"
    rm -f "$progs_out/sdl-audio-probe.o"
    echo "    sdl-audio-probe: $(wc -c < "$progs_out/sdl-audio-probe" | tr -d ' ') bytes (ET_EXEC, static)"

    # #109: the GL API surface, asserted rather than assumed. LLVM-DESIGN
    # section 9 step 2 promises "stock SDL-GL programs recompile"; this
    # compiles and links one (usr/ports/sdl2/glapi-probe.c -- the SDL_GL_*
    # call set taken from TyrQuake's vid_sgl.c) against the archive we just
    # built. It is NOT baked: there is no GL driver behind it yet, so it
    # would have nothing to do at runtime. What it guards is the thing that
    # already went wrong once -- SDL_opengl.h + SDL_opengl_glext.h were
    # pruned as "unreachable", and a re-vendor or a re-prune could drop them
    # again while libSDL2.a itself still builds. A consumer is the only
    # thing that notices.
    local glapi_o="$sdl_obj/glapi-probe.o"
    local glapi_bin="$sdl_obj/glapi-probe"
    if ! "$clang" "${cflags[@]}" -Wall -Wextra -I"$sysroot/include/SDL2" \
            -c "$REPO_ROOT/usr/ports/sdl2/glapi-probe.c" -o "$glapi_o"; then
        echo "==> sdl2: the SDL-GL API probe failed to COMPILE -- the public" >&2
        echo "    GL headers are missing or SDL_VIDEO_OPENGL is off." >&2
        echo "    See third_party/SDL2/PRUNE-MANIFEST.md (the CL-7 section)." >&2
        exit 1
    fi
    if ! POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
            "$REPO_ROOT/tools/pouch-ld" "$glapi_o" \
            -L"$sysroot/lib" -lSDL2 -o "$glapi_bin"; then
        echo "==> sdl2: the SDL-GL API probe failed to LINK -- libSDL2.a is" >&2
        echo "    missing SDL_GL_* entry points (SDL_VIDEO_OPENGL off?)." >&2
        exit 1
    fi
    rm -f "$glapi_o" "$glapi_bin"
    echo "    SDL-GL API: a stock SDL-GL program compiles + links (#109)"
    # Note what that probe just proved on the OTHER axis: it linked WITHOUT
    # libOSMesa.a, as does sdl-probe above. That is the non-GL direction of
    # the weak-symbol arrangement in SDL_thylacineopengl.c -- if those weak
    # declarations were ever made hard, both links here would fail before
    # anything reached a GL program. The two directions are checked by two
    # links, not by one link and an argument.

    build_gl_sdl_prove "$sysroot" "$sdl_obj"

    # LAST, deliberately. The archive is written well before this point, so a
    # build that dies in between leaves no sentinel -- and the guard above then
    # declines to reuse it. That is the #138 output-half lesson applied to the
    # mode: the sentinel records a COMPLETED build in a known mode, not an
    # attempted one.
    printf '%s\n' "$gl_mode" > "$gl_mode_file"

    ledger "libSDL2.a: BUILT ($gl_mode, + sdl-probe)"
}

build_gl_sdl_prove() {
    # #138: the SDL GL context path, proven by a program that RUNS it.
    #
    # Separate from the #109 API probe above because it asserts something
    # else entirely: that probe compiles and links a GL program against a
    # libSDL2.a with no rasteriser behind it, this one links the rasteriser
    # in and draws. Neither subsumes the other -- the first would keep
    # passing if OSMesa vanished, the second would keep passing if the weak
    # fallback broke.
    local sysroot="$1" sdl_obj="$2"
    # Named here rather than inherited from build_sdl2's `local` -- bash's
    # dynamic scoping would supply it, silently, right up until someone calls
    # this function from anywhere else.
    local clang="$LLVM_PREFIX/bin/clang"
    local gl_lib="$BUILD_DIR/clade/gl/lib"
    local out="$BUILD_DIR/clade/gl/gl-sdl-prove"
    local src="$REPO_ROOT/usr/gl-sdl-prove/gl-sdl-prove.c"
    local libs_list="$BUILD_DIR/clade/gl/llvm-libs.list"

    # OPTIONAL, and announced when skipped rather than silent. The GL link
    # inputs are ~365 MB of cross-built archives that are fetched from the
    # GCP builder, not built here (usr/ports/mesa/README.md), so a fresh
    # checkout legitimately has none -- and a silent skip is exactly the
    # shape that makes a missing artifact look like a passing build.
    if [[ ! -f "$gl_lib/libOSMesa.a" || ! -f "$libs_list" ]]; then
        echo "    gl-sdl-prove: no GL archives at $gl_lib -- skipping (#138;"
        echo "                  fetch them per usr/ports/mesa/README.md)"
        return 0
    fi

    local cflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a -moutline-atomics
                   -std=gnu11 -O2 -fno-pic -fomit-frame-pointer
                   -fno-stack-protector
                   -nostdlibinc -isystem "$sysroot/include"
                   -I"$sysroot/include/SDL2"
                   -I"$REPO_ROOT/usr/lib/thylajit"
                   -D_GNU_SOURCE=1 -D__thylacine__=1 )
    local obj="$sdl_obj/gl-sdl-prove.o"
    "$clang" "${cflags[@]}" -Wall -Wextra -c "$src" -o "$obj"

    if ! gl_link_program "$out" "$obj"; then
        echo "==> gl-sdl-prove: LINK FAILED -- read the ld.lld errors above:" >&2
        echo "    unresolved GL symbols = the OSMesa archives (#138); an" >&2
        echo "    unfound -lc++abi/-lunwind = the staged c++ runtime trio (#156)." >&2
        rm -f "$obj"
        exit 1
    fi
    rm -f "$obj"
    gl_assert_resolved "$out" gl-sdl-prove
    echo "    gl-sdl-prove: $(wc -c < "$out" | tr -d ' ') bytes (ET_EXEC, static,"
    echo "                  OSMesa entry points resolved -- #138)"
}

# --- the GL link, ONE definition, shared by gl-sdl-prove and tyr-glquake.
#
# Extracted when GLQuake became the second consumer rather than transcribed a
# second time, because every clause below is load-bearing and none of it is
# guessable from reading the line: a drifted copy would not fail loudly, it
# would produce a binary whose GL path is silently inert -- which is precisely
# the failure #138 shipped once already.
#
# $1 = output path; $2.. = objects (and any per-program flags) placed before
# the libraries.
gl_link_program() {
    local out="$1"; shift
    local sysroot="$BUILD_DIR/sysroot"
    local gl_lib="$BUILD_DIR/clade/gl/lib"
    local llvm_lib="$BUILD_DIR/clade/llvm-build/lib"
    local libs_list="$BUILD_DIR/clade/gl/llvm-libs.list"

    # The archive set is READ from the file the fetch recorded, never
    # hardcoded here: it is exactly what meson computed for osmesa-prove's
    # own link, so a list typed out in this script could only ever drift
    # from the one that is known to close.
    # A PATH entry (the eight ExecutionEngine/JIT archives) is found by its file
    # name inside THIS build: the list travels with build/ when a worktree
    # clones it, so a recorded path can name the origin worktree's build, which
    # need not exist any more. An archive found in neither directory keeps its
    # path, so the link fails naming it.
    local llvm_flags=()
    local l
    while IFS= read -r l; do
        [[ -n "$l" ]] || continue
        if [[ $l == */* ]]; then
            if [[ -f "$gl_lib/${l##*/}" ]]; then
                l="$gl_lib/${l##*/}"
            elif [[ -f "$llvm_lib/${l##*/}" ]]; then
                l="$llvm_lib/${l##*/}"
            fi
        fi
        llvm_flags+=( "$l" )
    done < "$libs_list"

    # TWO Mesa archives, not the seven osmesa-prove's own link line names.
    # The other five (libllvmpipe, libmesa_util{,_simd,_c11}, libblake3) are
    # meson THIN archives -- a few KB of pathnames into the builder's object
    # tree, so they are meaningless on this machine and ld.lld says so
    # ("could not get the buffer for a child of the archive"). They are also
    # redundant: libOSMesa.a is a fat 214 MB archive of 899 members that
    # link_whole already merged them into (verified by finding llvmpipe's
    # objects in its index, not by assuming). libz.a is fat because it comes
    # from a subproject rather than meson's default.
    #
    # --start-group because Mesa's archives and LLVM's are mutually
    # recursive; libc++ explicitly because pouch-ld drives clang in C mode
    # while every one of these archives is C++ (osmesa-prove got them from
    # clang++ instead).
    # -u OSMesaCreateContextExt is LOAD-BEARING, and its absence produced a
    # perfectly successful link that shipped a dead GL path.
    #
    # SDL_thylacineopengl.c declares the OSMesa entry points WEAK so that
    # non-GL programs can link the same libSDL2.a. But a weak UNDEFINED
    # reference does not cause the linker to extract an archive member --
    # that is standard ELF, not an lld quirk. So libOSMesa.a was scanned,
    # nothing pulled the OSMesa member, every weak reference resolved to 0,
    # and the link reported success while THYLACINE_GL_Available() would
    # have returned false at runtime. -u adds a STRONG undefined symbol,
    # which forces the extraction; one is enough, because the member that
    # defines it defines the rest.
    mkdir -p "$(dirname "$out")"
    POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
        "$REPO_ROOT/tools/pouch-ld" "$@" \
        -L"$sysroot/lib" -lSDL2 \
        -Wl,-u,OSMesaCreateContextExt \
        -Wl,--start-group \
        "$gl_lib/libOSMesa.a" "$gl_lib/libz.a" \
        -L"$llvm_lib" "${llvm_flags[@]}" \
        -L"$BUILD_DIR/clade/stage/sysroot/lib" \
        -lc++ -lc++abi -lunwind -lm \
        -Wl,--end-group \
        -o "$out"
}

# ASSERT THE RESOLUTION, because the link exiting 0 does not.
# $1 = binary, $2 = program name for the diagnostic.
gl_assert_resolved() {
    local out="$1" who="$2"
    #
    # The whole GL link is arranged so that a broken one still SUCCEEDS
    # (that is what the weak declarations buy), which means "the link
    # returned 0" carries no information about whether this binary can do
    # any GL at all. It has to be read out of the artifact. Checking the
    # exact set the driver calls -- not one representative -- because the
    # extraction is per-archive-member and a Mesa refactor could split them.
    # CAPTURE FIRST, then filter -- never `llvm-nm BIG | grep -q`.
    # That pipeline is a SIGPIPE race under `set -o pipefail`: grep -q exits
    # at the first match while llvm-nm still has megabytes of a 138 MB
    # binary's symbol table to write, so llvm-nm dies on SIGPIPE, the
    # pipeline reports 141, and the check declares a symbol MISSING that is
    # in fact present. It cost a wrong diagnosis here (it accused glFinish,
    # which was demonstrably defined) and the identical shape cost a whole
    # stage in #110. It also loses the race only when stdout is not a tty,
    # so probing it by hand "disproves" it.
    local nm="$LLVM_PREFIX/bin/llvm-nm"
    local defined
    defined="$("$nm" --defined-only "$out" 2>/dev/null)"
    local want missing=""
    for want in OSMesaCreateContextExt OSMesaDestroyContext OSMesaMakeCurrent \
                OSMesaPixelStore OSMesaGetProcAddress glFinish; do
        if ! grep -qE "^[0-9a-f]+ [TtWw] $want\$" <<<"$defined"; then
            missing="$missing $want"
        fi
    done
    if [[ -n "$missing" ]]; then
        echo "==> $who: linked, but these stayed UNDEFINED:$missing" >&2
        echo "    The GL path in this binary is inert -- weak references" >&2
        echo "    resolved to 0 instead of pulling libOSMesa.a's members." >&2
        echo "    (-Wl,-u,OSMesaCreateContextExt is what forces that.)" >&2
        rm -f "$out"
        exit 1
    fi
}

build_tyrquake() {
    # G-7b (the Quake gate; docs/TAPESTRY.md section 9/17/18.9) --
    # cross-build TyrQuake (NQ, the SOFTWARE renderer, SDL video/input,
    # null sound/cd) against the pouch sysroot + libSDL2.a, and stage the
    # id shareware data for the pool bake.
    #
    # The vendored tree (third_party/tyrquake, pruned-pristine per its
    # PRUNE-MANIFEST.md) compiles via a curated object list mirroring the
    # upstream Makefile's COMMON/CL/SV/NQCL/SW groups + the sdl/null
    # driver selections (the libsodium idiom -- no cross make). VPATH:
    # a name resolves NQ/<f>.c first, then common/<f>.c.
    #
    # The shareware pak: quake106.zip (the id-official shareware
    # installer, sha256-pinned) is fetched ONCE into build/quake/ and
    # ID1/PAK0.PAK extracted via the host bsdtar (libarchive reads the
    # Deice/LHA resource natively -- no lha dependency). Staged
    # lowercase at build/quake/stage/id1/pak0.pak; populate_stratum_pool
    # puts the stage at /quake (QBASEDIR=/quake is compiled in). The
    # pak is NEVER committed -- build-time fetch only.
    local sysroot="$BUILD_DIR/sysroot"
    local tq_vendor="$REPO_ROOT/third_party/tyrquake"
    local port_dir="$REPO_ROOT/usr/ports/tyrquake"
    local tq_src="$BUILD_DIR/pouch/tyrquake-src"
    local tq_obj="$BUILD_DIR/pouch/tyrquake-obj"
    local progs_out="$BUILD_DIR/pouch/progs"
    local clang="$LLVM_PREFIX/bin/clang"
    local quake_dir="$BUILD_DIR/quake"
    local stage="$quake_dir/stage"

    if [[ ! -f "$tq_vendor/NQ/host.c" ]]; then
        echo "==> tyrquake: vendored source missing at $tq_vendor" >&2
        exit 1
    fi
    if [[ ! -f "$sysroot/lib/libSDL2.a" ]]; then
        build_sdl2
    fi

    # 1. The shareware data (cached across builds; fetch once).
    if [[ ! -f "$stage/id1/pak0.pak" ]]; then
        mkdir -p "$quake_dir" "$stage/id1"
        if [[ ! -f "$quake_dir/quake106.zip" ]]; then
            echo "==> tyrquake: fetching quake106.zip (id shareware, ~9 MB)"
            curl -sL --max-time 300 -o "$quake_dir/quake106.zip" \
                "https://ftp.gwdg.de/pub/misc/ftp.idsoftware.com/idstuff/quake/quake106.zip" \
                || { echo "==> tyrquake: shareware fetch failed" >&2; exit 1; }
        fi
        local got_sha
        got_sha="$(shasum -a 256 "$quake_dir/quake106.zip" | awk '{print $1}')"
        if [[ "$got_sha" != "ec6c9d34b1ae0252ac0066045b6611a7919c2a0d78a3a66d9387a8f597553239" ]]; then
            echo "==> tyrquake: quake106.zip sha256 mismatch ($got_sha)" >&2
            exit 1
        fi
        rm -rf "$quake_dir/unzip"
        mkdir -p "$quake_dir/unzip"
        unzip -o -q "$quake_dir/quake106.zip" -d "$quake_dir/unzip"
        /usr/bin/tar xf "$quake_dir/unzip/resource.1" -C "$quake_dir/unzip" ID1/PAK0.PAK
        cp "$quake_dir/unzip/ID1/PAK0.PAK" "$stage/id1/pak0.pak"
        rm -rf "$quake_dir/unzip"
        local pak_sha
        pak_sha="$(shasum -a 256 "$stage/id1/pak0.pak" | awk '{print $1}')"
        if [[ "$pak_sha" != "35a9c55e5e5a284a159ad2a62e0e8def23d829561fe2f54eb402dbc0a9a946af" ]]; then
            echo "==> tyrquake: pak0.pak sha256 mismatch ($pak_sha)" >&2
            exit 1
        fi
        echo "    pak0.pak staged ($(wc -c < "$stage/id1/pak0.pak" | tr -d ' ') bytes, shareware 1.06)"
    fi

    # 1b. The ramfs launcher: the bare-name face of the pool GL binary
    # (tyr-glquake-launcher.c -> $progs_out/tyr-glquake; staged into the
    # ramfs by pouch_bins). Ahead of the staleness check so a cached
    # tyr-quake still ships it; its own mtime skip keeps it near-free.
    local launcher_src="$port_dir/tyr-glquake-launcher.c"
    if [[ -f "$launcher_src" ]]; then
        if [[ ! -f "$progs_out/tyr-glquake" || "$launcher_src" -nt "$progs_out/tyr-glquake" ]]; then
            mkdir -p "$progs_out"
            "$REPO_ROOT/tools/pouch-clang" -std=gnu11 -O2 -Wall -Wextra \
                -nostdinc -isystem "$sysroot/include" -fno-pie \
                -c "$launcher_src" -o "$progs_out/tyr-glquake.o"
            POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
                "$REPO_ROOT/tools/pouch-ld" "$progs_out/tyr-glquake.o" \
                -o "$progs_out/tyr-glquake"
            echo "    tyr-glquake launcher: $(wc -c < "$progs_out/tyr-glquake" | tr -d ' ') bytes (ramfs bare-name face)"
        fi
    fi

    # 2. Staleness: reuse the binaries when newer than the tree + port +
    # libSDL2.a.
    #
    # BOTH outputs are checked, and that is the #138 lesson applied before it
    # could bite a second time: tyr-quake is written before tyr-glquake links,
    # so a glquake failure would leave exactly the one file an output half that
    # named only tyr-quake looks at -- and the next invocation would report
    # REUSED for a build whose last step had failed. The glquake half is only
    # promised when the GL archives are present, because without them the skip
    # is legitimate and the binary legitimately absent.
    local glq_out="$BUILD_DIR/clade/gl/tyr-glquake"
    local glq_needed=""
    [[ -f "$BUILD_DIR/clade/gl/lib/libOSMesa.a" ]] && glq_needed=1
    if [[ -f "$progs_out/tyr-quake" ]] &&
       [[ -z "$glq_needed" || -f "$glq_out" ]]; then
        local stale
        stale="$(find "$tq_vendor" "$port_dir" -type f -newer "$progs_out/tyr-quake" -print -quit 2>/dev/null)"
        # Staleness must hold against BOTH outputs, not one representative:
        # tyr-quake publishes before tyr-glquake links, so a build killed
        # between them leaves a fresh tyr-quake shadowing a glquake still
        # built from the previous sources.
        if [[ -z "$stale" && -n "$glq_needed" ]]; then
            stale="$(find "$tq_vendor" "$port_dir" -type f -newer "$glq_out" -print -quit 2>/dev/null)"
        fi
        # The FETCHED archive is a link input of the glquake half (#204; the
        # #139 class): a refreshed libOSMesa.a must invalidate tyr-glquake.
        local glq_stale=""
        [[ -n "$glq_needed" && "$BUILD_DIR/clade/gl/lib/libOSMesa.a" -nt "$glq_out" ]] \
            && glq_stale=1
        # libSDL2.a x tyr-glquake (round-10 F3): glquake links -lSDL2 too,
        # and the term below compares libSDL2.a against tyr-quake ONLY -- so
        # an SDL2-triggered rebuild killed after the sw link published left
        # a stale glquake the fresh tyr-quake's mtime then absorbed forever.
        [[ -n "$glq_needed" && "$sysroot/lib/libSDL2.a" -nt "$glq_out" ]] \
            && glq_stale=1
        if [[ -z "$stale" && -z "$glq_stale" && ! "$sysroot/lib/libSDL2.a" -nt "$progs_out/tyr-quake" ]]; then
            ledger "tyr-quake + tyr-glquake: REUSED (cached + up-to-date)"
            return 0
        fi
    fi

    echo "==> building tyr-quake 0.71 (NQ software renderer, aarch64-thylacine)"
    rm -rf "$tq_src" "$tq_obj"
    mkdir -p "$tq_src" "$tq_obj/gen" "$progs_out"
    # Copy the pruned-pristine tree, then apply the port patch series (the
    # SDL2/musl idiom -- the vendored tree is never edited).
    cp -R "$tq_vendor/common" "$tq_vendor/NQ" "$tq_vendor/include" \
        "$tq_vendor/external" "$tq_src/"
    local qp
    for qp in "$port_dir"/patches/*.patch; do
        # The pouch series' rules (apply_patch_exact); every port patch meets them.
        apply_patch_exact "$tq_src" "$qp" "tyrquake"
    done

    # The window-icon header is upstream-GENERATED (ImageMagick over the
    # pruned icons/); sdl_common.c includes it unconditionally but only
    # DEREFERENCES it outside DISABLE_ICON. A stub satisfies the include;
    # -DDISABLE_ICON keeps it untouched (the compositor has no window
    # icons anyway).
    printf 'static const unsigned char MagickImage[] = { 0 };\n' \
        > "$tq_obj/gen/tyrquake_icon_128.h"

    # The curated object lists (upstream Makefile groups; VID/IN=sdl,
    # SND=sdl, CD=null; UNIX common; no x86 asm on aarch64).
    #
    # Upstream's nqsw-list and nqgl-list are
    #   COMMON + CL + SV + NQCL + <renderer group> + <video driver>
    # and differ in EXACTLY those last two. Writing the shared part ONCE and
    # the two differences separately keeps that true by construction; two flat
    # lists would be free to drift apart silently, and only one of them has a
    # gate watching it.
    local objs_common=(
        # COMMON_OBJS
        buildinfo cmd common crc cvar mathlib model rb_tree shell zone
        # UNIX common
        net_udp sys_unix
        # CL_OBJS
        alias_model cd_common cl_demo cl_input cl_main cl_parse cl_tent
        console developer keys menu pcx r_lerp r_efrag r_light r_model
        r_part sbar screen snd_dma snd_mem snd_mix snd_music sprite_model
        vid_mode view wad
        # driver selections (IN=sdl, SND=sdl since N-2a-3 -- SDL's thylacine
        # audio driver, or its dummy fallback; CD=null). snd_sdl.c defines the
        # S_BlockSound/S_UnblockSound pair vid_sgl.c needs, so tyr-glquake links.
        cd_null snd_sdl in_sdl sdl_common
        # SV_OBJS
        pr_cmds pr_edict pr_exec sv_main sv_move sv_phys sv_user
        # NQCL_OBJS (+ net_bsd)
        chase host host_cmd net_common net_dgrm net_loop net_main world
        net_bsd
    )
    # SW_OBJS + VID=sdl
    local objs_sw=(
        d_edge d_fill d_init d_modech d_part d_polyse d_scan d_sky
        d_sprite d_surf d_vars draw r_aclip r_alias r_bsp r_draw r_edge
        r_main r_misc r_sky r_sprite r_surf r_vars
        vid_sdl
    )
    # GL_OBJS + VID=sdl (vid_sgl). gl_model.o joins model.o rather than
    # replacing it -- that is upstream's own list, not an oversight: model.c
    # keeps the format-independent loader and gl_model.c adds the GL-side
    # surface/texture build.
    local objs_gl=(
        drawhulls gl_draw gl_extensions gl_fog gl_mesh gl_model gl_rmain
        gl_rmisc gl_rsurf gl_sky gl_textures gl_warp qpic tga
        vid_sgl
    )

    local cflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a -moutline-atomics
                   -std=gnu11 -O2 -fno-pic -fomit-frame-pointer
                   -fno-stack-protector -fcommon
                   -nostdlibinc -isystem "$sysroot/include"
                   -isystem "$sysroot/include/SDL2"
                   -iquote "$tq_src/include" -iquote "$tq_src/external"
                   -iquote "$tq_src/NQ" -iquote "$tq_obj/gen"
                   -D_GNU_SOURCE=1 -D__thylacine__=1
                   -DNQ_HACK -DELF -DNDEBUG -DDISABLE_ICON
                   -DTYR_VERSION=0.71 -DTYR_VERSION_TIME=1662459894LL
                   -DQBASEDIR=/quake )

    # Compile one variant into its OWN object dir. Separate dirs are required,
    # not tidiness: -DGLQUAKE changes the SHARED sources too (screen.c, view.c,
    # cl_main.c and others carry #ifdef GLQUAKE), so a cl_main.o built for one
    # renderer is wrong for the other.
    tq_compile() {
        local outdir="$1" n=0 f src
        shift
        mkdir -p "$outdir"
        for f in "$@"; do
            if [[ -f "$tq_src/NQ/$f.c" ]]; then
                src="$tq_src/NQ/$f.c"
            elif [[ -f "$tq_src/common/$f.c" ]]; then
                src="$tq_src/common/$f.c"
            else
                echo "==> tyrquake: source for $f not found" >&2
                exit 1
            fi
            "$clang" "${cflags[@]}" ${TQ_EXTRA_CFLAGS:-} -c "$src" \
                -o "$outdir/$f.o"
            n=$((n + 1))
        done
        echo "    compiled $n objects"
    }

    TQ_EXTRA_CFLAGS="" tq_compile "$tq_obj/sw" "${objs_common[@]}" "${objs_sw[@]}"
    # Publish atomically: a killed link would otherwise leave a fresh-mtime
    # partial binary the reuse gate above trusts.
    POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
        "$REPO_ROOT/tools/pouch-ld" "$tq_obj/sw"/*.o \
        -L"$sysroot/lib" -lSDL2 \
        -o "$progs_out/tyr-quake.tmp"
    mv "$progs_out/tyr-quake.tmp" "$progs_out/tyr-quake"
    echo "    tyr-quake: $(wc -c < "$progs_out/tyr-quake" | tr -d ' ') bytes (ET_EXEC, static)"
    ledger "tyr-quake: BUILT (+ shareware pak staged for the pool)"

    # --- tyr-glquake: LLVM-DESIGN section 9 step 3, the GL acceptance gate.
    #
    # Lands in build/clade/gl/ rather than $progs_out because it links the
    # ~365 MB of fetched GL archives and comes out ~145 MB -- far too big for
    # the ramfs, so it rides the /clade pool bake like gl-sdl-prove and
    # osmesa-prove do. OPTIONAL and ANNOUNCED on the same terms: a checkout
    # without the archives builds fine and the GL gate skips.
    #
    # Note what is NOT here: no tyrquake patch for the capability. vid_sgl.c
    # is stock SDL-GL code, and CAP_JIT is acquired by the SDL backend on its
    # behalf (SDL_thylacineopengl.c). That is the point of section 9 step 2's
    # "stock SDL-GL programs recompile" -- if this build needed a Thylacine
    # patch to reach a GL context, the claim would be false.
    if [[ ! -f "$BUILD_DIR/clade/gl/lib/libOSMesa.a" ||
          ! -f "$BUILD_DIR/clade/gl/llvm-libs.list" ]]; then
        echo "    tyr-glquake: no GL archives -- skipping (section 9 step 3;"
        echo "                 fetch them per usr/ports/mesa/README.md)"
        return 0
    fi
    echo "==> building tyr-glquake 0.71 (NQ GL renderer over llvmpipe)"
    TQ_EXTRA_CFLAGS="-DGLQUAKE" \
        tq_compile "$tq_obj/gl" "${objs_common[@]}" "${objs_gl[@]}"
    local glq="$BUILD_DIR/clade/gl/tyr-glquake"
    # Link + verify on a temp name, publish by rename: only a binary that
    # passed the resolution assert ever appears under the gated name.
    if ! gl_link_program "$glq.tmp" "$tq_obj/gl"/*.o; then
        echo "==> tyr-glquake: LINK FAILED against libOSMesa.a" >&2
        exit 1
    fi
    gl_assert_resolved "$glq.tmp" tyr-glquake
    mv "$glq.tmp" "$glq"
    echo "    tyr-glquake: $(wc -c < "$glq" | tr -d ' ') bytes (ET_EXEC, static,"
    echo "                 OSMesa entry points resolved)"
    ledger "tyr-glquake: BUILT (GL acceptance gate, section 9 step 3)"
}

build_duke3d_fixture() {
    # DX-5 (Cryptid): the Duke Nukem 3D shareware data -> /duke3d. It is the
    # compute-heavy real DOS program that exercises + demonstrates the DX-4
    # CAP_JIT dynarec (core=dynamic); DOSBox-X mounts /duke3d as a DOS drive C:
    # and runs DUKE3D.EXE. Unlike build_tyrquake (a NATIVE SDL port), Duke3D is
    # a DOS program run UNDER DOSBox-X, so this stages DATA only -- no compile.
    #
    # The shareware distribution (3dduke13.zip, Apogee's official v1.3d
    # shareware, sha256-pinned) is fetched ONCE into build/duke3d/ and the
    # released file set extracted from its DN3DSW13.SHR payload -- a PKLITE
    # self-extractor wrapping a standard ZIP, which the host bsdtar/libarchive
    # reads natively (the same trick build_tyrquake uses for the DeIce resource
    # -- no extra dependency). populate_stratum_pool puts the stage at /duke3d.
    # The zip is NEVER committed -- build-time fetch only.
    #
    # LICENSE (3D Realms shareware, 1996): individuals are encouraged to share
    # and give copies, conditioned on all released files being included WITHOUT
    # modification and no copyright/trademark removed. We therefore stage the
    # COMPLETE released file set (every file in the .SHR), not a runnable
    # subset. Commercial/product redistribution (CD-ROM, retail) requires 3D
    # Realms' written permission -- a v1.0-packaging decision noted in
    # docs/DOSBOX.md, orthogonal to this dev/gate fixture. Mirrors the
    # /quake shareware bake.
    local duke_dir="$BUILD_DIR/duke3d"
    local stage="$duke_dir/stage"
    local zip="$duke_dir/3dduke13.zip"
    local zip_sha="c67efd179022bc6d9bde54f404c707cbcbdc15423c20be72e277bc2bdddf3d0e"
    local grp_sha="f943d0c2e2a0803a644a2107c81ea897dec87596d9dd1a6a432131ad6f5818d6"

    # Extraction is cache-guarded on the GRP sha (a truncated/wrong cached stage
    # re-fetches rather than shipping corrupt game data). The CFG copy at the
    # end always runs, so adding or altering the shipped config does not require
    # busting the expensive .SHR extraction.
    local need_extract=1
    if [[ -f "$stage/DUKE3D.GRP" ]]; then
        local have_sha
        have_sha="$(shasum -a 256 "$stage/DUKE3D.GRP" | awk '{print $1}')"
        if [[ "$have_sha" == "$grp_sha" ]]; then
            need_extract=0
        else
            echo "==> duke3d: cached GRP sha mismatch ($have_sha); re-staging" >&2
            rm -rf "$stage"
        fi
    fi

    if [[ "$need_extract" == "1" ]]; then
        mkdir -p "$duke_dir" "$stage"
        if [[ ! -f "$zip" ]]; then
            echo "==> duke3d: fetching 3dduke13.zip (Apogee v1.3d shareware, ~5.9 MB)"
            curl -sL --max-time 300 -o "$zip" \
                "https://archive.org/download/3dduke13/3dduke13.zip" \
                || { echo "==> duke3d: shareware fetch failed" >&2; exit 1; }
        fi
        local got_sha
        got_sha="$(shasum -a 256 "$zip" | awk '{print $1}')"
        if [[ "$got_sha" != "$zip_sha" ]]; then
            echo "==> duke3d: 3dduke13.zip sha256 mismatch ($got_sha)" >&2
            exit 1
        fi

        rm -rf "$duke_dir/unzip"
        mkdir -p "$duke_dir/unzip"
        unzip -o -q "$zip" -d "$duke_dir/unzip"
        # DN3DSW13.SHR = PKLITE MZ stub + embedded ZIP; libarchive reads past the
        # stub and extracts the COMPLETE released file set (license condition).
        /usr/bin/tar xf "$duke_dir/unzip/DN3DSW13.SHR" -C "$stage" \
            || { echo "==> duke3d: .SHR extract failed" >&2; exit 1; }
        rm -rf "$duke_dir/unzip"

        local pak_sha
        pak_sha="$(shasum -a 256 "$stage/DUKE3D.GRP" | awk '{print $1}')"
        if [[ "$pak_sha" != "$grp_sha" ]]; then
            echo "==> duke3d: DUKE3D.GRP sha256 mismatch ($pak_sha) -- not the v1.3d shareware GRP" >&2
            exit 1
        fi
        echo "    duke3d shareware staged ($(du -sh "$stage" | cut -f1), GRP $(wc -c < "$stage/DUKE3D.GRP" | tr -d ' ') bytes, episode 1 shareware)"
    fi

    # Ship a ready-to-play config. DUKE3D.CFG is NOT in the .SHR (SETUP.EXE
    # generates it per-user); we ship a SETUP-generated default (sound device
    # None -- Thylacine stubs audio, so no init hang; ControllerType=1 =
    # keyboard+mouse, mouse Fire/Strafe bound) so the game boots straight to its
    # title without the user running SETUP first. It is a generated config, not
    # a 3D Realms file, so it rides the repo (not the sha-pinned fetch) and is
    # orthogonal to license condition [C]. Copied unconditionally (idempotent)
    # so it lands even on the GRP cache-hit path.
    mkdir -p "$stage"
    cp "$REPO_ROOT/usr/ports/dosbox-x/duke3d/DUKE3D.CFG" "$stage/DUKE3D.CFG" \
        || { echo "==> duke3d: DUKE3D.CFG stage failed" >&2; exit 1; }
    # DX-8: the per-game DOSBox-X config (autolock + dynrec + fixed cycles +
    # an [autoexec] that mounts . and runs DUKE3D.EXE), so `cd ~/duke3d;
    # dosbox-x` is the whole launch. Ours, not 3D Realms' (condition [C] is
    # about THEIR released files); copied unconditionally like the CFG.
    cp "$REPO_ROOT/usr/ports/dosbox-x/duke3d/dosbox-x.conf" "$stage/dosbox-x.conf" \
        || { echo "==> duke3d: dosbox-x.conf stage failed" >&2; exit 1; }
}

build_tombraider_fixture() {
    # DX-8 (Cryptid): the Tomb Raider (1996) 3dfx DOS demo -> /tombraider. The
    # DX-7 showcase: TOMB.EXE (the DOS4GW 3dfx build) drives Glide into
    # DOSBox-X's built-in GLIDE2X.OVL -> the software Voodoo, on the CAP_JIT
    # dynrec. DATA only -- no compile (the Duke3D shape).
    #
    # tomb3dem.zip is the archive.org item `tomb3dem` (2,310,970 B, sha256-
    # pinned), fetched ONCE into build/tombraider/ and NEVER committed. The zip
    # carries a single tomb3dem/ directory holding the released demo file set
    # (TOMB.EXE, SETUP.EXE, DOS4GW.EXE, the two HMI sound drivers, SETTINGS.DAT,
    # DATA/{TITLE,LEVEL2}.PHD + two PCX) -- all ten files are staged as-is and
    # TOMB.EXE is sha256-verified as the fixture's identity. The demo is the
    # freely distributed 1996/97 promotional demo (Core Design / Eidos; the 3dfx
    # site + cover discs); commercial/product redistribution of a shipped image
    # is the same v1.0-packaging decision the Duke3D/Quake shareware carries.
    local tr_dir="$BUILD_DIR/tombraider"
    local stage="$tr_dir/stage"
    local zip="$tr_dir/tomb3dem.zip"
    local zip_sha="4ffd686c7cc21513abd5bc352057314ed6bcf5519acd532987807d29a8cdfd72"
    local exe_sha="6a333d2da2a099f88ad04f78707d0fd0392caad07b7502c81f93b622ab02d53d"

    # Cache-guarded on the TOMB.EXE sha (a truncated/wrong stage re-fetches
    # rather than baking corrupt game data); the per-game config copy at the
    # end always runs, so a config change never busts the fetch.
    local need_extract=1
    if [[ -f "$stage/TOMB.EXE" ]]; then
        local have_sha
        have_sha="$(shasum -a 256 "$stage/TOMB.EXE" | awk '{print $1}')"
        if [[ "$have_sha" == "$exe_sha" ]]; then
            need_extract=0
        else
            echo "==> tombraider: cached TOMB.EXE sha mismatch ($have_sha); re-staging" >&2
            rm -rf "$stage"
        fi
    fi

    if [[ "$need_extract" == "1" ]]; then
        mkdir -p "$tr_dir"
        if [[ ! -f "$zip" ]]; then
            echo "==> tombraider: fetching tomb3dem.zip (the 1996 3dfx demo, ~2.3 MB)"
            curl -sL --max-time 300 -o "$zip" \
                "https://archive.org/download/tomb3dem/tomb3dem.zip" \
                || { echo "==> tombraider: demo fetch failed" >&2; exit 1; }
        fi
        local got_sha
        got_sha="$(shasum -a 256 "$zip" | awk '{print $1}')"
        if [[ "$got_sha" != "$zip_sha" ]]; then
            echo "==> tombraider: tomb3dem.zip sha256 mismatch ($got_sha)" >&2
            exit 1
        fi

        rm -rf "$tr_dir/unzip" "$stage"
        mkdir -p "$tr_dir/unzip"
        unzip -o -q "$zip" -d "$tr_dir/unzip" \
            || { echo "==> tombraider: unzip failed" >&2; exit 1; }
        # The zip's single top-level directory IS the released file set.
        [[ -f "$tr_dir/unzip/tomb3dem/TOMB.EXE" ]] \
            || { echo "==> tombraider: tomb3dem/TOMB.EXE not in the zip (layout changed?)" >&2; exit 1; }
        mv "$tr_dir/unzip/tomb3dem" "$stage"
        rm -rf "$tr_dir/unzip"

        local exe_got
        exe_got="$(shasum -a 256 "$stage/TOMB.EXE" | awk '{print $1}')"
        if [[ "$exe_got" != "$exe_sha" ]]; then
            echo "==> tombraider: TOMB.EXE sha256 mismatch ($exe_got) -- not the 3dfx demo build" >&2
            exit 1
        fi
        echo "    tombraider 3dfx demo staged ($(du -sh "$stage" | cut -f1), TOMB.EXE $(wc -c < "$stage/TOMB.EXE" | tr -d ' ') bytes)"
    fi

    # The per-game DOSBox-X config (autolock + dynrec + fixed cycles + the
    # software Voodoo + an [autoexec] that mounts . and runs TOMB.EXE), so
    # `cd ~/tombraider; dosbox-x` is the whole launch. Ours, not Eidos's: it
    # rides the repo, copied unconditionally (idempotent).
    mkdir -p "$stage"
    cp "$REPO_ROOT/usr/ports/dosbox-x/tombraider/dosbox-x.conf" "$stage/dosbox-x.conf" \
        || { echo "==> tombraider: dosbox-x.conf stage failed" >&2; exit 1; }
}

stage_dosbox_sysconf() {
    # DX-8 (Cryptid): render the DOSBox-X SYSTEM default config the 0008 patch
    # parses under every launch (/lib/dosbox-x/dosbox-x.conf; populate_stratum_pool
    # bakes it). Three values, each one upstream's default gets wrong for us:
    # autolock=true (mouse-look works out of the box; upstream is false),
    # core=dynamic_rec (the CAP_JIT dynrec every showcase + gate runs; upstream's
    # `auto` switches cores only on entering protected mode), and a FIXED cycle
    # count from the build config's CPU preset (cycles=auto hunts -- DX-5), and quit warning=false (Ctrl+F9 quits at once:
    # DOSBox-X's confirmation has no GUI dialog on this port -- it prompts "y/n"
    # on the CONSOLE, unreachable behind a captured game window, and a
    # backgrounded launch loops the prompt onto the console pane forever;
    # measured in the DX-8 gate).
    local preset="${THYLACINE_DOSBOX_CPU_PRESET:-pentium}"
    local cycles
    case "$preset" in
        xt)       cycles=500 ;;      # ~4.77 MHz 8088
        286)      cycles=3000 ;;     # ~12 MHz 286
        386)      cycles=12000 ;;    # ~25-40 MHz 386
        486)      cycles=45000 ;;    # ~66 MHz 486
        pentium)  cycles=60000 ;;    # ~100-133 MHz Pentium (the showcases)
        pentium2) cycles=200000 ;;   # ~233-450 MHz Pentium II
        *) echo "==> dosbox-x: unknown THYLACINE_DOSBOX_CPU_PRESET '$preset' (xt|286|386|486|pentium|pentium2)" >&2; exit 1 ;;
    esac
    local out_dir="$BUILD_DIR/dosbox-x-sysconf"
    mkdir -p "$out_dir"
    cat > "$out_dir/dosbox-x.conf" <<DOSBOXSYSCONF
# Thylacine system defaults for DOSBox-X -- the base layer under every launch.
# Baked by tools/build.sh from the build config (DOSBOX_CPU_PRESET=$preset);
# SYSTEM-owned, read-only. Override it per user in ~/.config/dosbox-x/ (your
# first launch generates that file from these values), per game with a
# dosbox-x.conf in the game directory, or per launch with -conf / -set.
# Reference: docs/manual-drafts/40-dosbox.md.

[sdl]
# Click in the window to capture the mouse (motion then reaches the game);
# Ctrl+F10 releases it.
autolock=true

[cpu]
# The CAP_JIT dynarec (I-42). A fixed cycle count pins the emulated speed:
# preset $preset = $cycles cycles per emulated millisecond.
core=dynamic_rec
cycles=fixed $cycles

[dosbox]
# Ctrl+F9 quits at once (upstream DOSBox behaviour). DOSBox-X's confirmation
# has no dialog here: it asks "y/n" on the CONSOLE, which sits behind a
# captured game window, and a backgrounded launch re-asks it forever.
quit warning=false
DOSBOXSYSCONF
    ledger "dosbox-x: system config rendered (preset $preset -> cycles=fixed $cycles)"
}

# The browser's archives are position independent, so that its programs and a
# shared library can both link them (dec-2026-10-14-b3-port-policy). The
# compiler's default for this target is not, and nothing else would notice.
require_pic() {
    local name="$1"; shift
    python3 "$REPO_ROOT/tools/check-pic-archives.py" --lld "$LLD_PREFIX/bin/ld.lld" "$@" \
        || { echo "==> $name: an archive a shared library could not link" >&2; exit 1; }
}

build_zlib() {
    # zlib 1.3.1 for aarch64-thylacine -- a dependency of the DOSBox-X (Cryptid)
    # port: cdrom_image.cpp unity-includes libchdr (CHD disk images) and
    # include/zip.h (savestates + zip drive mounts), both needing zlib.h/-lz.
    # Pure C, no configure (zconf.h ships pre-made). Installs libz.a + zlib.h +
    # zconf.h into the pouch sysroot for any port to link. (zlib license --
    # permissive, GPL-compatible.)
    local sysroot="$BUILD_DIR/sysroot"
    local vendor="$REPO_ROOT/third_party/zlib"
    local obj="$BUILD_DIR/pouch/zlib-obj"
    local clang="$LLVM_PREFIX/bin/clang"
    local ar_tool="$LLVM_PREFIX/bin/llvm-ar"
    local archive="$sysroot/lib/libz.a"

    if [[ ! -f "$vendor/zlib.h" ]]; then
        echo "==> zlib: vendored source missing at $vendor" >&2
        exit 1
    fi
    if sysroot_is_stale; then build_sysroot; fi

    # Staleness: reuse the archive when newer than the vendored tree + this recipe.
    if [[ -f "$archive" && -f "$sysroot/include/zlib.h" && -f "$sysroot/lib/pkgconfig/zlib.pc" ]]; then
        local stale
        stale="$(find "$vendor" -type f -newer "$archive" -print -quit 2>/dev/null)"
        if [[ -z "$stale" && ! "${BASH_SOURCE[0]}" -nt "$archive" ]]; then
            ledger "libz.a: REUSED (cached + up-to-date)"
            return 0
        fi
    fi

    echo "==> building zlib 1.3.1 (aarch64-thylacine)"
    rm -rf "$obj"; mkdir -p "$obj" "$sysroot/lib" "$sysroot/include"
    local cflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a -moutline-atomics
                   -std=gnu11 -O2 -fPIC -DNDEBUG -DZ_HAVE_UNISTD_H=1
                   -nostdlibinc -isystem "$sysroot/include" -I"$vendor" )
    local zc n=0 f
    local zsrc=( adler32 compress crc32 deflate gzclose gzlib gzread gzwrite
                 infback inffast inflate inftrees trees uncompr zutil )
    for f in "${zsrc[@]}"; do
        "$clang" "${cflags[@]}" -c "$vendor/$f.c" -o "$obj/$f.o"
        n=$((n + 1))
    done
    "$ar_tool" rcs "$archive.tmp" "$obj"/*.o
    require_pic zlib "$archive.tmp"
    mv "$archive.tmp" "$archive"
    cp "$vendor/zlib.h" "$vendor/zconf.h" "$sysroot/include/"
    # zlib's own zlib.pc.in, filled in (the vendored tree omits it): libpng's
    # .pc requires zlib, and a static pkg-config lookup (meson's, B-3f)
    # follows Requires.private.
    mkdir -p "$sysroot/lib/pkgconfig"
    cat > "$sysroot/lib/pkgconfig/zlib.pc" <<EOF_ZPC
prefix=$sysroot
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library
Version: $(sed -n 's/^#define ZLIB_VERSION "\(.*\)"$/\1/p' "$vendor/zlib.h")

Requires:
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF_ZPC
    echo "    libz.a: $n objects -> $(wc -c < "$archive" | tr -d ' ') bytes"
    ledger "libz.a (zlib 1.3.1): BUILT"
}

build_dosbox_x() {
    # DX-1 (the Cryptid DOS/Win9x-emulation arc; docs/DOSBOX.md) -- cross-build
    # DOSBox-X (SDL2 path, core=normal, software-surface video, sound stubbed)
    # for aarch64-thylacine against the pouch sysroot + libc++ + libSDL2.a (the
    # SDL_thylacine Tapestry backend). "TyrQuake, upgraded C -> C++, at larger
    # scale": the vendored tree (third_party/dosbox-x, pruned-pristine per its
    # PRUNE-MANIFEST.md) compiles via a curated object list DERIVED from the
    # upstream Makefile.am SOURCES (tools/dosbox-x-sources.py) + the hand
    # config.h (usr/ports/dosbox-x/). The link is a DIRECT pouch link (fork
    # clang++ driver + -lSDL2), NOT autotools -- we own the static / ET_EXEC /
    # no-PT_DYNAMIC / custom-CRT shape libtool would fight.
    #
    # Feature posture is DX-1: no dynarec (core=normal; the CAP_JIT dynarec is
    # DX-4), no GL/D3D/TTF, no zlib/libpng, no SDL_net/pcap/slirp, no curses
    # debugger. config.h enforces it; the object list omits the disabled libs.
    #
    # DBX_LANDSCAPE=1 -> compile-only, never exit nonzero, report failing TUs +
    # keep per-file logs (the compile-fix loop's instrument). DBX_OPT overrides
    # the opt level (-O0 for a fast iteration loop; default -O2 for the ship).
    local sysroot="$BUILD_DIR/sysroot"
    local dbx_vendor="$REPO_ROOT/third_party/dosbox-x"
    local port_dir="$REPO_ROOT/usr/ports/dosbox-x"
    local dbx_src="$BUILD_DIR/pouch/dosbox-x-src"
    local dbx_obj="$BUILD_DIR/pouch/dosbox-x-obj"
    local progs_out="$BUILD_DIR/pouch/progs"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local clangxx="${POUCH_CXX:-$fork/build/bin/clang++}"
    local clang_c="${POUCH_CC:-$fork/build/bin/clang}"
    local out="$progs_out/dosbox-x"
    local opt="${DBX_OPT:--O2}"
    local jobs="${DBX_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"

    if [[ ! -f "$dbx_vendor/src/dosbox.cpp" ]]; then
        echo "==> dosbox-x: vendored source missing at $dbx_vendor" >&2
        exit 1
    fi
    if [[ ! -x "$clangxx" ]]; then
        echo "==> dosbox-x: fork clang++ not found at $clangxx (the C++ gate --"
        echo "    build the LLVM fork; see build_libcxx). Skipping."
        rm -f "$out"   # an earlier build's binary is not this build's
        return 0
    fi
    if [[ ! -f "$sysroot/lib/libSDL2.a" ]]; then build_sdl2; fi
    need_cxx_sysroot
    if [[ ! -f "$sysroot/lib/libz.a" ]]; then build_zlib; fi

    # Staleness: reuse when the binary is newer than the tree + port + extractor
    # + the archives it links.
    if [[ -f "$out" && -z "${DBX_FORCE:-}" ]]; then
        local stale
        stale="$(find "$dbx_vendor" "$port_dir" "$REPO_ROOT/tools/dosbox-x-sources.py" \
                      "$REPO_ROOT/usr/lib/thylajit" \
                      -type f -newer "$out" -print -quit 2>/dev/null)"
        if [[ -z "$stale" && ! "$sysroot/lib/libSDL2.a" -nt "$out" \
              && ! "$sysroot/lib/libc++.a" -nt "$out" \
              && ! "$sysroot/lib/libz.a" -nt "$out" ]]; then
            ledger "dosbox-x: REUSED (cached + up-to-date)"
            return 0
        fi
    fi

    echo "==> building DOSBox-X 2026.08.31 (SDL2, core=normal, aarch64-thylacine, $opt, -j$jobs)"
    rm -rf "$dbx_src" "$dbx_obj"
    mkdir -p "$dbx_src" "$dbx_obj" "$progs_out"
    cp -R "$dbx_vendor/src" "$dbx_src/src"
    cp -R "$dbx_vendor/include" "$dbx_src/include"
    # vs/sdl/src/cdrom/ carries the SDL1-CD-ROM compat shim (compat_SDL_cdrom.h
    # + SDL_cdrom.c + the dummy "0 host drives" syscdrom backend) that cdrom.h
    # reaches via "../../vs/sdl/src/cdrom/..."; the rest of vs/ is pruned.
    cp -R "$dbx_vendor/vs" "$dbx_src/vs"
    # The hand config lands at the src-copy root (on the -I path). DOSBox sources
    # #include "config.h" -> resolved via -I"$dbx_src/src".
    cp "$port_dir/config.h" "$dbx_src/src/config.h"
    cp "$port_dir/config_package.h" "$dbx_src/src/config_package.h"
    # Port-glue: stubs for host APIs Thylacine lacks at DX-1 (opusfile/speexdsp
    # for opus CD-audio; the SERIAL_* host serial port). Compiled beside the tree.
    cp -R "$port_dir/glue" "$dbx_src/thylacine-glue"
    # Boundary-line patches apply to the COPY; the vendored tree stays pristine.
    local pp
    for pp in "$port_dir"/patches/*.patch; do
        [[ -e "$pp" ]] || continue
        # Fail LOUD on a patch that does not apply (audit DX-4 F3): a silently
        # skipped hunk (patch -t) after a vendored-tree bump would compile with
        # __thylacine__ defined but WITHOUT the dynrec CAP_JIT arm -> the malloc
        # fallback hands back a non-executable region -> a runtime fault the gate
        # only catches downstream. The pouch series' rules (apply_patch_exact).
        apply_patch_exact "$dbx_src" "$pp" "dosbox-x"
    done

    # Include search: the src root (config.h + shared headers), the top include/,
    # and the bundled-lib dirs whose headers cross-included TUs reference.
    # The union of every kept subsystem's AM_CPPFLAGS -I set (a single global
    # search path rather than per-TU flags): the top dir (for "include/menu.h"
    # + "src/ints/int10.h" style includes), src root, include/, the bundled-lib
    # dirs, and the snd_pc98 (PC-98 sound) subtree that hardware/ files reference
    # by bare header name.
    local incs=(
        -I"$dbx_src"
        -I"$dbx_src/src"
        -I"$dbx_src/include"
        -I"$REPO_ROOT/usr/lib/thylajit"   # DX-4: thyla_jit.h + thyla_capjit.h (CAP_JIT dynrec)
        -I"$dbx_src/src/libs"
        -I"$dbx_src/src/libs/gui_tk"
        -I"$dbx_src/src/libs/zmbv"
        -I"$dbx_src/src/aviwriter"
        -I"$dbx_src/src/hardware"
        -I"$dbx_src/src/hardware/snd_pc98/sound"
        -I"$dbx_src/src/hardware/snd_pc98/sound/getsnd"
        -I"$dbx_src/src/hardware/snd_pc98/common"
        -I"$dbx_src/src/hardware/snd_pc98/generic"
        -I"$dbx_src/src/hardware/snd_pc98/x11"
        -I"$dbx_src/src/hardware/snd_pc98/cbus"
        -I"$dbx_src/vs/sdl/src/cdrom"
        -I"$dbx_src/vs/zlib/contrib/minizip"
    )
    # DOSBox-X uses C++ exceptions + RTTI -> keep them ON. -fno-pie for the
    # static ET_EXEC. -Wno-* silence the high-volume legacy-tree warnings that
    # would drown the real errors in the landscape pass.
    # -Wno-register: minizip/decoder C code is unity-#included into .cpp TUs and
    # uses the C++17-removed 'register' keyword; allow it rather than patch vendored C.
    local common_warn=( -Wno-format -Wno-unused-parameter -Wno-unused-variable
                        -Wno-deprecated-declarations -Wno-register )
    local cxxflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a -moutline-atomics
                     -std=gnu++17 "$opt" -fno-pie
                     -nostdlibinc -D_GNU_SOURCE=1 -D__thylacine__=1 -DC_SDL2=1
                     -isystem "$sysroot/include/c++/v1"
                     -isystem "$sysroot/include"
                     -isystem "$sysroot/include/SDL2"
                     "${incs[@]}" "${common_warn[@]}" )
    local cflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a -moutline-atomics
                   -std=gnu11 "$opt" -fno-pie
                   -nostdlibinc -D_GNU_SOURCE=1 -D__thylacine__=1 -DC_SDL2=1
                   -isystem "$sysroot/include"
                   -isystem "$sysroot/include/SDL2"
                   "${incs[@]}" "${common_warn[@]}" )

    # Generate the per-TU compiler (baked flags; xargs -P drives it in parallel).
    # A failure drops a .fail marker beside the object (append-race-free) + keeps
    # the per-file .log -- the compile-fix loop reads build/pouch/dosbox-x-obj.
    local cc1="$dbx_obj/cc-one.sh"
    {
        echo '#!/usr/bin/env bash'
        echo 'set -u'
        echo "SRC='$dbx_src'"
        echo "OBJ='$dbx_obj'"
        echo "CLANGXX='$clangxx'"
        echo "CLANG_C='$clang_c'"
        echo "CXXFLAGS='${cxxflags[*]}'"
        echo "CFLAGS='${cflags[*]}'"
        cat <<'CC1'
f="$1"
src="$SRC/$f"
obj="$OBJ/${f%.*}.o"
log="$OBJ/${f%.*}.log"
mkdir -p "$(dirname "$obj")"
if [[ "$f" == *.c ]]; then
    "$CLANG_C" $CFLAGS -c "$src" -o "$obj" 2>"$log" || touch "$obj.fail"
else
    "$CLANGXX" $CXXFLAGS -c "$src" -o "$obj" 2>"$log" || touch "$obj.fail"
fi
CC1
    } > "$cc1"
    chmod +x "$cc1"

    # The compile list is TOP-RELATIVE (compiled from $dbx_src): the extractor's
    # src/-relative paths get an "src/" prefix. The vs/ SDL1-CD-ROM compat files
    # (SDL_cdrom.c + dummy/SDL_syscdrom.c) are vendored but NOT compiled here --
    # cdrom.cpp unity-#includes them (the dummy backend via its no-platform #else
    # arm), so compiling them standalone would duplicate the SDL_CD* symbols.
    local list_file="$dbx_obj/sources.list"
    {
        python3 "$REPO_ROOT/tools/dosbox-x-sources.py" "$dbx_src/src" | sed 's|^|src/|'
        echo "thylacine-glue/thylacine-audio-stubs.c"
        echo "thylacine-glue/thylacine-serial-stub.cpp"
    } > "$list_file"
    local total
    total="$(wc -l < "$list_file" | tr -d ' ')"
    echo "    compiling $total translation units..."
    xargs -P "$jobs" -n 1 "$cc1" < "$list_file"

    local nfail
    nfail="$(find "$dbx_obj" -name '*.o.fail' | wc -l | tr -d ' ')"
    echo "    compiled $((total - nfail))/$total objects ($nfail failed)"
    if [[ "$nfail" -gt 0 ]]; then
        echo "    == failing TUs (first line of each error log) =="
        find "$dbx_obj" -name '*.o.fail' | sed "s|$dbx_obj/||; s|\.o\.fail\$||" \
            | sort | while read -r ff; do
            echo "      $ff: $(head -1 "$dbx_obj/$ff.log" 2>/dev/null)"
        done | head -60
        if [[ -n "${DBX_LANDSCAPE:-}" ]]; then
            echo "    (DBX_LANDSCAPE: compile-only; logs under $dbx_obj)"
            return 0
        fi
        echo "==> dosbox-x: $nfail compile failures (logs under $dbx_obj)" >&2
        exit 1
    fi

    # Link via the fork clang++ driver (adds --eh-frame-hdr + the c++ runtime
    # trio + CRT + libc + builtins), plus libSDL2 (the Tapestry backend). Publish
    # atomically so a killed link never leaves a fresh-mtime partial the reuse
    # gate would trust.
    echo "    linking dosbox-x..."
    if ! "$clangxx" --target=aarch64-thylacine --sysroot="$sysroot" \
        $(find "$dbx_obj" -name '*.o') \
        -L"$sysroot/lib" -lSDL2 -lz \
        -o "$out.tmp" 2>"$dbx_obj/link.log"; then
        echo "==> dosbox-x: LINK FAILED (see $dbx_obj/link.log)" >&2
        tail -40 "$dbx_obj/link.log" >&2
        [[ -n "${DBX_LANDSCAPE:-}" ]] && return 0
        exit 1
    fi
    mv "$out.tmp" "$out"
    echo "    dosbox-x: $(wc -c < "$out" | tr -d ' ') bytes (ET_EXEC, static)"
    ledger "dosbox-x: BUILT"
}

# Whether a program linked before this build has the SDL port's window client that names who pays
# for its pixels. The word stands alone in that client; Mesa's own, for buffers, is a format string.
prebuilt_window_pays() {
    local words
    words=$("$LLVM_PREFIX/bin/llvm-strings" -a "$1" | grep -cxF " fund=") || true
    [[ "${words:-0}" -gt 0 ]]
}

build_vkquake() {
    # Warp W-4 (the vkQuake FPS gate; docs/WARP-WSI-DESIGN.md section 7,
    # GPU-DESIGN section 8) -- cross-build vkQuake 1.05.3 (QuakeSpasm
    # lineage, the exact vintage v3dv validated its own bring-up against)
    # over the pouch sysroot + libSDL2.a (the W-3e SDL_thylacinevulkan
    # glue) + the venus static ICD archive set fetched from thyla-keep.
    #
    # The vendored tree (third_party/vkquake, pruned-pristine per its
    # PRUNE-MANIFEST.md) compiles via a curated object list mirroring the
    # upstream Quake/Makefile OBJS groups (IN=sdl, SND=sdl+wave-only
    # codec, CDA upstream cd_sdl, VID=gl_vidsdl over Vulkan) -- the
    # tyrquake idiom. The loader story is the port's whole difference:
    # NO Vulkan loader and NO dlopen exist, so every core vk* call
    # resolves through vendored volk (third_party/volk) initialized with
    # usr/ports/vkquake/thy_vkloader.c's filter (patch 0001; the W-1
    # trampoline caveat: vkCreateDevice + vkGetDeviceProcAddr go DIRECT
    # to vn_* symbols, all device-level loads ride the real
    # vkGetDeviceProcAddr), and the link carries
    # -u vk_icdGetInstanceProcAddr -- a weak ref extracts NO archive
    # member, and this link is the closure-from-u-alone proof point the
    # r6-F5 record named.
    #
    # The venus link set (build/clade/venus/{include,lib,venus-libs.list})
    # is FETCHED -- mesa 26.1.6 headers + the exact static archive closure
    # of the mesa-fork witness link on thyla-keep. Optional and ANNOUNCED
    # on tyr-glquake's terms: a checkout without it builds everything else
    # fine and the W-4 gate skips.
    local sysroot="$BUILD_DIR/sysroot"
    local vq_vendor="$REPO_ROOT/third_party/vkquake"
    local port_dir="$REPO_ROOT/usr/ports/vkquake"
    local volk_dir="$REPO_ROOT/third_party/volk"
    local vq_src="$BUILD_DIR/pouch/vkquake-src"
    local vq_obj="$BUILD_DIR/pouch/vkquake-obj"
    local venus="$BUILD_DIR/clade/venus"
    local out="$BUILD_DIR/clade/gl/vkquake"
    local clang="$LLVM_PREFIX/bin/clang"
    local stage="$BUILD_DIR/quake/stage"

    if [[ ! -f "$vq_vendor/Quake/host.c" ]]; then
        echo "==> vkquake: vendored source missing at $vq_vendor" >&2
        exit 1
    fi
    if [[ ! -f "$venus/venus-libs.list" || ! -f "$venus/venus-whole.list" || ! -f "$venus/include/vulkan/vulkan_core.h" ]]; then
        echo "    vkquake: no venus link set at $venus -- skipping (W-4;"
        echo "             fetch it per usr/ports/mesa/README.md 'The venus link set')"
        return 0
    fi
    if [[ ! -f "$sysroot/lib/libSDL2.a" ]]; then
        build_sdl2
    fi
    # The vk glue lives in the GL-mode SDL backend; a nogl-mode sysroot
    # archive would leave THYLACINE_Vulkan_* undefined at link. Fail loud
    # here, where the cause is nameable, not at the link.
    # CAPTURE FIRST, then filter -- `llvm-nm | grep -q` is the SIGPIPE race
    # gl_assert_resolved documents (grep -q exits at the first match, nm dies
    # on SIGPIPE, pipefail reports a symbol MISSING that is present).
    local sdl_syms
    sdl_syms="$("$LLVM_PREFIX/bin/llvm-nm" "$sysroot/lib/libSDL2.a" 2>/dev/null || true)"
    if ! grep -q "T THYLACINE_Vulkan_CreateSurface" <<< "$sdl_syms"; then
        echo "==> vkquake: libSDL2.a lacks the W-3e Vulkan glue (nogl-mode SDL build?)" >&2
        exit 1
    fi

    # The engine's own content pak rides the /quake bake beside id1/
    # (common.c looks for <basedir>/vkquake.pak). The stage itself is
    # build_tyrquake's; without it the pool bake skips /quake entirely.
    if [[ -d "$stage" ]]; then
        if [[ ! -f "$stage/vkquake.pak" || "$vq_vendor/Quake/vkquake.pak" -nt "$stage/vkquake.pak" ]]; then
            cp "$vq_vendor/Quake/vkquake.pak" "$stage/vkquake.pak"
            chmod 0644 "$stage/vkquake.pak"
            echo "    vkquake.pak staged for the /quake bake"
        fi
    else
        echo "    vkquake: no quake stage at $stage (run build_tyrquake) -- the game data half is absent"
    fi

    # Staleness: reuse when newer than the tree + port + volk + libSDL2.a +
    # the fetched venus set (the #204/#139 class: a refreshed venus set must
    # invalidate the binary). The ARCHIVES + HEADERS are in the sweep, not
    # just the list file: a keep cycle that changes only libvulkan_virtio.a
    # leaves the list's mtime alone, and this check once said REUSED for
    # exactly that -- the stale binary would have measured the OLD driver.
    # The venus INPUTS are ALSO gated by CONTENT (round-8 F2; widened at
    # round-9 F2 to the headers + BOTH list files -- venus-whole.list was
    # covered by no tier at all, and its whole/libs split is exactly the
    # closure-correctness input): -newer is mtime, and a fetch that
    # preserves an older source mtime slips it; the stamp written at build
    # time is compared by hash, which cannot. `|| true` + the empty check
    # (round-9 F1): an empty/partial lib/ must force the rebuild -- which
    # then fails loud at the link -- not kill the whole invocation
    # silently under set -e with the shasum error eaten by 2>/dev/null.
    local vstamp="$BUILD_DIR/pouch/vkquake-venus.sha"
    local vcur=""
    vcur="$(cd "$venus" && { find lib include -type f 2>/dev/null; ls venus-libs.list venus-whole.list 2>/dev/null; } | LC_ALL=C sort | xargs shasum -a 256 2>/dev/null | shasum -a 256 | cut -d' ' -f1)" || true
    if [[ -f "$out" && -n "$vcur" ]]; then
        local stale
        stale="$(find "$vq_vendor" "$port_dir" "$volk_dir" "$venus/lib" "$venus/include" -type f -newer "$out" -print -quit 2>/dev/null)"
        if [[ -z "$stale" && ! "$sysroot/lib/libSDL2.a" -nt "$out" && ! "$venus/venus-libs.list" -nt "$out" \
              && -f "$vstamp" && "$vcur" == "$(cat "$vstamp")" ]]; then
            ledger "vkquake: REUSED (cached + up-to-date; venus inputs hash-matched)"
            return 0
        fi
    fi

    echo "==> building vkquake 1.05.3 (Vulkan renderer over venus, aarch64-thylacine)"
    rm -rf "$vq_src" "$vq_obj"
    mkdir -p "$vq_src" "$vq_obj" "$BUILD_DIR/clade/gl"
    cp -R "$vq_vendor/Quake" "$vq_vendor/Shaders" "$vq_src/"
    local qp
    for qp in "$port_dir"/patches/*.patch; do
        # The pouch series' rules (apply_patch_exact); every port patch meets them.
        apply_patch_exact "$vq_src" "$qp" "vkquake"
    done

    # The curated object list (upstream Quake/Makefile OBJS; codecs
    # wave-only so the disabled snd_* stay vendored-but-unbuilt).
    local objs=(
        # SHADER_OBJS (SPIR-V-as-C, upstream-committed under Shaders/Compiled)
        alias_frag alias_alphatest_frag alias_vert basic_alphatest_frag
        screen_warp_comp screen_warp_rgba8_comp cs_tex_warp_comp basic_frag
        basic_notex_frag basic_vert sky_layer_frag sky_layer_vert
        postprocess_frag postprocess_vert world_frag world_vert
        showtris_frag showtris_vert
        # GLOBJS
        gl_refrag gl_rlight gl_rmain gl_fog gl_rmisc r_part r_world
        gl_screen gl_sky gl_warp gl_vidsdl gl_draw image gl_texmgr gl_mesh
        gl_heap r_sprite r_alias r_brush gl_model
        # input + sound (SDL driver; wave codec only) + cd
        in_sdl snd_dma snd_mix snd_mem bgmusic snd_codec snd_wave snd_sdl
        cd_sdl
        # net (unix)
        net_bsd net_udp net_dgrm net_loop net_main
        # client + common + server
        strlcat strlcpy chase cl_demo cl_input cl_main cl_parse cl_tent
        console keys menu sbar view wad cmd common crc cvar cfgfile host
        host_cmd mathlib pr_cmds pr_edict pr_exec sv_main sv_move sv_phys
        sv_user world zone
        # platform
        pl_linux sys_sdl_unix main_sdl
    )

    local cflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a -moutline-atomics
                   -std=gnu11 -O2 -fno-pic -fomit-frame-pointer
                   -fno-stack-protector -fcommon
                   -nostdlibinc -isystem "$sysroot/include"
                   -isystem "$sysroot/include/SDL2"
                   -isystem "$venus/include"
                   -iquote "$vq_src/Quake" -iquote "$volk_dir"
                   -D_GNU_SOURCE=1 -D__thylacine__=1
                   -DPLATFORM_UNIX=1 -DUSE_SDL2 -DUSE_CODEC_WAVE -DNDEBUG )

    local n=0 f src
    for f in "${objs[@]}"; do
        if [[ -f "$vq_src/Quake/$f.c" ]]; then
            src="$vq_src/Quake/$f.c"
        elif [[ -f "$vq_src/Shaders/Compiled/$f.c" ]]; then
            src="$vq_src/Shaders/Compiled/$f.c"
        else
            echo "==> vkquake: source for $f not found" >&2
            exit 1
        fi
        "$clang" "${cflags[@]}" -c "$src" -o "$vq_obj/$f.o"
        n=$((n + 1))
    done
    "$clang" "${cflags[@]}" -c "$volk_dir/volk.c" -o "$vq_obj/volk.o"
    "$clang" "${cflags[@]}" -c "$port_dir/thy_vkloader.c" -o "$vq_obj/thy_vkloader.o"
    echo "    compiled $((n + 2)) objects"

    # The venus closure links exactly as mesa's own witness link does
    # (the thylacine-vk-sdl-prove LINK_ARGS on thyla-keep, the recorded
    # authority): the three runtime archives under --whole-archive (their
    # entrypoint/dispatch tables must be fully present), the rest grouped,
    # -u forcing the ICD member (a weak ref extracts NO archive member --
    # this link is the closure-from-u-alone proof point, r6-F5). The lists
    # are READ from what the keep fetch recorded, never typed here (the
    # gl_link_program discipline: a hardcoded list can only drift from the
    # one known to close).
    local venus_whole=() venus_libs=()
    while IFS= read -r f; do
        [[ -n "$f" ]] && venus_whole+=( "$venus/lib/$f" )
    done < "$venus/venus-whole.list"
    while IFS= read -r f; do
        [[ -n "$f" ]] && venus_libs+=( "$venus/lib/$f" )
    done < "$venus/venus-libs.list"
    POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
        "$REPO_ROOT/tools/pouch-ld" "$vq_obj"/*.o \
        -Wl,-u,vk_icdGetInstanceProcAddr \
        -Wl,--start-group \
        -Wl,--whole-archive "${venus_whole[@]}" -Wl,--no-whole-archive \
        "${venus_libs[@]}" \
        -L"$sysroot/lib" -lSDL2 -lm \
        -Wl,--end-group \
        -o "$out.tmp"
    # Atomic publish (round-9 F3): an interrupted link must never leave a
    # fresh-mtime partial $out that every staleness tier then REUSES.
    mv "$out.tmp" "$out"
    echo "    vkquake: $(wc -c < "$out" | tr -d ' ') bytes (ET_EXEC, static, venus ICD linked)"
    printf '%s' "$vcur" > "$vstamp"
    ledger "vkquake: BUILT (W-4; ramfs-staged, data from /quake)"
}

# --- the GNU make port's source-prep + object census, shared by the host
# cross-build (build_gnumake) and the on-device build storm (stage_storm).
# ONE definition: a Makefile generated from a hand-copied list would rot the
# moment the census changes, and the storm's whole value is that it builds
# the SAME project the host build does.
#
# The explicit object list (CL-1c census: 30 src + 5 lib gnulib). The alt-OS
# files (w32/vms/amiga), remote-cstms, guile-under-HAVE_GUILE, load-under-
# MAKE_LOAD, and lib/alloca.c (musl has alloca) are NOT built.
GNUMAKE_SRC_OBJS=( ar arscan commands default dir expand file function
                   getopt getopt1 guile hash implicit job load loadapi
                   main misc output posixos read remake rule shuffle
                   signame strcache variable version vpath remote-stub )
GNUMAKE_LIB_OBJS=( concat-filename findprog-in fnmatch glob getloadavg )

prepare_gnumake_src() {
    # Materialize the buildable GNU make tree at $1: the pruned-pristine
    # vendored sources + the Thylacine port config (the SDL2/musl idiom --
    # the vendored tree is never edited).
    local dest="$1"
    local mk_vendor="$REPO_ROOT/third_party/gnumake"
    local port_dir="$REPO_ROOT/usr/ports/gnumake"

    if [[ ! -f "$mk_vendor/src/job.c" ]]; then
        echo "==> gnumake: vendored source missing at $mk_vendor" >&2
        exit 1
    fi
    rm -rf "$dest"
    mkdir -p "$dest/src" "$dest/lib"
    cp "$mk_vendor"/src/*.c "$mk_vendor"/src/*.h "$dest/src/"
    cp "$mk_vendor"/lib/*.c "$mk_vendor"/lib/*.h "$mk_vendor"/lib/*.in.h "$dest/lib/"
    cp "$port_dir/config.h" "$dest/src/config.h"
    cp "$port_dir"/generated/fnmatch.h "$port_dir"/generated/glob.h "$dest/lib/"
    local p
    for p in "$port_dir"/patches/*.patch; do
        [[ -e "$p" ]] || continue
        # The pouch series' rules (apply_patch_exact); every port patch meets them.
        apply_patch_exact "$dest" "$p" "gnumake"
    done
}

build_gnumake() {
    # Clade CL-1c (docs/LLVM-DESIGN.md) -- cross-build GNU make 4.4.1 for
    # aarch64-thylacine. make is the first REAL parallel-spawner port: its
    # posix_spawn code path (USE_POSIX_SPAWN) drives CL-1b's posix_spawn +
    # wait4 directly, and with MAKE_JOBSERVER left UNDEFINED a top-level
    # `make -jN` runs the pure job_slots counter + blocking waitpid reap
    # (no pipe/fifo/pselect/SIGCHLD), a clean fit for the Thylacine process
    # substrate. The vendored tree (third_party/gnumake, pruned-pristine)
    # is COPIED into build/pouch/gnumake-{src,lib}, the hand-derived Thylacine
    # config.h (usr/ports/gnumake/config.h -- an autoconf reference config.h
    # with the census flips: no fork/vfork/mkfifo/jobserver/dload, st_mtim)
    # + the committed generated gnulib headers overwrite the copy, and the
    # explicit 35-object list compiles with the pouch toolchain (libsodium
    # idiom -- no cross make). See docs/LLVM-DESIGN.md section 16.12 +
    # third_party/gnumake/PRUNE-MANIFEST.md.
    local sysroot="$BUILD_DIR/sysroot"
    local mk_vendor="$REPO_ROOT/third_party/gnumake"
    local port_dir="$REPO_ROOT/usr/ports/gnumake"
    local mk_src="$BUILD_DIR/pouch/gnumake-src"
    local mk_obj="$BUILD_DIR/pouch/gnumake-obj"
    local progs_out="$BUILD_DIR/pouch/progs"
    local clang="$LLVM_PREFIX/bin/clang"

    if [[ ! -f "$mk_vendor/src/job.c" ]]; then
        echo "==> gnumake: vendored source missing at $mk_vendor" >&2
        exit 1
    fi
    if sysroot_is_stale; then
        echo "==> gnumake: pouch sysroot missing/stale -- building it first"
        build_sysroot
    fi

    # Staleness: reuse the binary when newer than the tree + port + libc.a.
    if [[ -f "$progs_out/make" ]]; then
        local stale
        stale="$(find "$mk_vendor" "$port_dir" -type f -newer "$progs_out/make" -print -quit 2>/dev/null)"
        if [[ -z "$stale" && ! "$sysroot/lib/libc.a" -nt "$progs_out/make" ]]; then
            ledger "make (GNU make 4.4.1): REUSED (cached + up-to-date)"
            return 0
        fi
    fi

    echo "==> building GNU make 4.4.1 (aarch64-thylacine)"
    rm -rf "$mk_obj"
    mkdir -p "$mk_obj" "$progs_out"
    prepare_gnumake_src "$mk_src"

    local cflags=( "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a -moutline-atomics
                   -nostdlibinc -isystem "$sysroot/include"
                   -D_GNU_SOURCE=1 -DHAVE_CONFIG_H
                   -DLIBDIR='"/usr/lib"' -DINCLUDEDIR='"/usr/include"'
                   -DLOCALEDIR='"/usr/share/locale"'
                   -I"$mk_src/src" -I"$mk_src/lib"
                   -std=gnu11 -O2 -fno-pic -fno-stack-protector )

    local src_objs=( "${GNUMAKE_SRC_OBJS[@]}" )
    local lib_objs=( "${GNUMAKE_LIB_OBJS[@]}" )

    local n=0 f
    for f in "${src_objs[@]}"; do
        "$clang" "${cflags[@]}" -c "$mk_src/src/$f.c" -o "$mk_obj/src_$f.o"
        n=$((n + 1))
    done
    for f in "${lib_objs[@]}"; do
        "$clang" "${cflags[@]}" -c "$mk_src/lib/$f.c" -o "$mk_obj/lib_$f.o"
        n=$((n + 1))
    done
    echo "    compiled $n objects"

    POUCH_SYSROOT="$sysroot" LLD_PREFIX="$LLD_PREFIX" \
        "$REPO_ROOT/tools/pouch-ld" "$mk_obj"/*.o \
        -o "$progs_out/make.tmp"
    mv "$progs_out/make.tmp" "$progs_out/make"
    echo "    make: $(wc -c < "$progs_out/make" | tr -d ' ') bytes (ET_EXEC, static)"
    ledger "make (GNU make 4.4.1): BUILT"
}

# The compiler that everything linked with libc++ is built with: its bytes, because one that
# was built again from another source has the same name and version. Fails without one.
fork_compiler_sum() {
    local bin="${LLVMFORK:-$HOME/projects/llvm-thylacine}/build/bin"
    local cc="${POUCH_CC:-$bin/clang}" cxx="${POUCH_CXX:-$bin/clang++}"
    [[ -f "$cc" && -f "$cxx" ]] || return 1
    if [[ "$cc" -ef "$cxx" ]]; then shasum -a 256 < "$cxx" | cut -c1-64; return; fi
    { shasum -a 256 < "$cc" && shasum -a 256 < "$cxx"; } | shasum -a 256 | cut -c1-64
}

# What the C++ runtime takes from the LLVM fork. No part of it is in the compiler.
RUNTIME_SOURCES=( libcxx libcxxabi libunwind libc runtimes cmake llvm/cmake )

# Those files as they lie in the fork, committed or not: each one's mode, sum and name.
runtime_sources_sum() {
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}" idx index files rc=0
    idx="$(mktemp -d "${TMPDIR:-/tmp}/runtime-sources.XXXXXX")" || return 1
    { index="$(git -C "$fork" rev-parse --git-path index)" \
        && ( cd "$fork" && cp "$index" "$idx/index" ) \
        && GIT_INDEX_FILE="$idx/index" git -C "$fork" add -A -- "${RUNTIME_SOURCES[@]}" \
        && files="$(GIT_INDEX_FILE="$idx/index" git -C "$fork" ls-files -s -- "${RUNTIME_SOURCES[@]}")"; } || rc=1
    rm -rf "$idx"
    (( rc == 0 )) || { echo "==> the C++ runtime's sources in $fork could not be read" >&2; return 1; }
    shasum -a 256 <<< "$files" | cut -c1-64
}

# What the C++ runtime in the sysroot is built by. The sysroot itself is no part of it: a new
# one has no runtime.
libcxx_made_of() {
    local recipe sources compiler; recipe="$(recipe_text build_libcxx | shasum -a 256 | cut -c1-64)" || return 1
    sources="$(runtime_sources_sum)" && compiler="$(fork_compiler_sum)" || return 1
    echo "recipe $recipe"
    echo "sources $sources"
    echo "compiler $compiler"
}

libcxx_is_stale() {
    local sysroot="$BUILD_DIR/sysroot" made
    [[ -f "$sysroot/lib/libc++.a" && -f "$sysroot/include/c++/v1/__config_site" ]] || return 0
    made="$(libcxx_made_of)" && [[ -n "$made" ]] || return 0
    [[ "$(cat "$sysroot/.libcxx-made-of" 2>/dev/null)" != "$made" ]]
}

# The C library and the C++ runtime of this tree and this compiler are in the sysroot, whatever
# was there before: for everything that is linked with them.
need_cxx_sysroot() {
    if sysroot_is_stale || libcxx_is_stale; then build_libcxx; fi
}

build_libcxx() {
    # Clade CL-2 (docs/LLVM-DESIGN.md) -- the C++ runtime: libunwind + libc++abi
    # + libc++, static, cross-built for aarch64-thylacine against the pouch sysroot
    # via LLVM_ENABLE_RUNTIMES (the "Alpine-proven musl pairing", section 5.6). The
    # three archives + the c++/v1 headers install into build/sysroot; a C++ prover
    # (/pouch-hello-cxx) exercises exceptions/RTTI/threads/TLS-dtors/iostreams/
    # std::filesystem end to end.
    #
    # The runtime SOURCES live in the LLVM fork ($LLVMFORK, the durable arc artifact
    # -- like the Go arc's $GOFORK), NOT vendored: CL-3/CL-4 build the whole
    # toolchain from it. Absent fork -> skip cleanly (a fresh checkout still builds;
    # the joey prover degrades to "not present").
    #
    # Config decisions (each ground-truthed; see LLVM-DESIGN.md section 16.14/16.15):
    #   - Built with the FORK clang (CL-3): --target=aarch64-thylacine now hits the
    #     real ThylacineTargetInfo (auto-defines __thylacine__/__unix__/_GNU_SOURCE)
    #     + Thylacine ToolChain. Thylacine is NOT __linux__, so libc++'s atomic-wait
    #     still takes the GENERIC pthread fallback (pouch routes pthread), NOT the
    #     Linux direct-futex path (raw syscall(SYS_futex) is the 0xFFFF/ENOSYS
    #     sentinel on pouch) -- the discriminator is __linux__, which stays undefined.
    #   - CMAKE_SYSTEM_NAME=Linux: a CMAKE-TOOLING knob only (uses llvm-ar, not the
    #     Apple libtool that rejects aarch64 ELF); the compiled code's OS stays
    #     thylacine (the --target), so __linux__ is undefined in the emitted code.
    #   - LIBCXX_HAS_PTHREAD_API=ON: forces libc++'s pthread thread-API selection
    #     (the non-__linux__ OS can't auto-detect it -> "No thread API").
    #   - LIBCXXABI_HAS_CXA_THREAD_ATEXIT_IMPL=OFF: musl has no __cxa_thread_atexit_impl
    #     -> use libc++abi's pthread-key fallback.
    #   - __cxa_thread_atexit: guarded `#if __linux__ || __Fuchsia__ || __thylacine__`
    #     (the fork guard patch, CL-3b). The CL-2 surgical -D__linux__ flag RETIRES:
    #     libc++abi is now built WITHOUT __linux__, so its __cxx_contention_t is int64
    #     (same as libc++/consumers) -- the CL-2-audit int32/int64 ODR split is not
    #     merely inert now, it is ELIMINATED (F2b). cxa_guard keys on SYS_gettid
    #     (unaffected; the concurrent-static-init seam is tracked separately).
    #   - LIBCXX_ENABLE_TIME_ZONE_DATABASE=OFF: Thylacine ships no IANA tzdb.
    #   - CMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY: the runtimes aren't built yet,
    #     so a C++ link probe can't work (chicken-and-egg); compile-only probes.
    local sysroot="$BUILD_DIR/sysroot"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local bdir="$BUILD_DIR/pouch/cxx-runtimes"
    local progs_out="$BUILD_DIR/pouch/progs"
    # CL-3: build the C++ runtime with the FORK clang (the real Thylacine
    # driver). This is what auto-defines __thylacine__ + retires the surgical
    # -D__linux__/-D__thylacine__=1 flags.
    local pouch_cc="${POUCH_CC:-$fork/build/bin/clang}"
    local pouch_cxx="${POUCH_CXX:-$fork/build/bin/clang++}"
    local clangxx="$pouch_cxx"
    local readelf="$LLVM_PREFIX/bin/llvm-readelf"

    if [[ ! -f "$fork/runtimes/CMakeLists.txt" ]]; then
        echo "==> libcxx (CL-2): LLVM fork not found at $fork -- skipping (set LLVMFORK)"
        # Drop a stale prover so the ramfs bake cannot ship an outdated one.
        rm -f "$progs_out/pouch-hello-cxx"
        return 0
    fi
    if [[ ! -x "$pouch_cc" || ! -x "$pouch_cxx" ]]; then
        echo "==> libcxx (CL-3): fork clang not built -- skipping the C++ runtime"
        echo "    build it: ninja -C \"$fork/build\" clang clang-resource-headers"
        rm -f "$progs_out/pouch-hello-cxx"
        return 0
    fi
    if sysroot_is_stale; then
        echo "==> libcxx (CL-2): pouch sysroot missing/stale -- building it first"
        build_sysroot
    fi

    local need_runtime=1 made; made="$(libcxx_made_of)" || exit 1
    if ! libcxx_is_stale; then
        need_runtime=0
        ledger "libcxx (libunwind+libc++abi+libc++): REUSED (cached + up-to-date)"
    fi

    if [[ "$need_runtime" -eq 1 ]]; then
        echo "==> building the C++ runtime (libunwind+libc++abi+libc++, aarch64-thylacine)"
        # __thylacine__ is auto-defined by the fork ThylacineTargetInfo (CL-3);
        # _GNU_SOURCE stays explicit -- the target auto-defines it only for C++,
        # and libunwind/libc++abi have C/ASM TUs that need the musl POSIX surface.
        local cflags="${SOURCE_NAMES[*]} -march=armv8-a -moutline-atomics -fno-pic -nostdlibinc -isystem $sysroot/include -D_GNU_SOURCE=1"
        # Configured afresh when it was configured by another recipe or for another
        # compiler: a CMake cache keeps the flags it has, whatever is said later.
        if [[ ! -f "$bdir/CMakeCache.txt" || "$(cat "$bdir/.made-of" 2>/dev/null)" != "$made" ]]; then
            rm -rf "$bdir"
            local cmake_args=(
                -G Ninja -S "$fork/runtimes" -B "$bdir"
                -DCMAKE_BUILD_TYPE=Release
                -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64
                -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY
                -DLLVM_ENABLE_RUNTIMES="libunwind;libcxxabi;libcxx"
                -DLLVM_ENABLE_PER_TARGET_RUNTIME_DIR=OFF
                -DCMAKE_C_COMPILER="$pouch_cc"
                -DCMAKE_CXX_COMPILER="$pouch_cxx"
                -DCMAKE_ASM_COMPILER="$pouch_cc"
                -DCMAKE_C_COMPILER_TARGET=aarch64-thylacine
                -DCMAKE_CXX_COMPILER_TARGET=aarch64-thylacine
                -DCMAKE_ASM_COMPILER_TARGET=aarch64-thylacine
                -DCMAKE_SYSROOT="$sysroot"
                -DCMAKE_C_FLAGS="$cflags" -DCMAKE_CXX_FLAGS="$cflags"
                -DCMAKE_ASM_FLAGS="-march=armv8-a"
                -DCMAKE_AR="$LLVM_PREFIX/bin/llvm-ar"
                -DCMAKE_RANLIB="$LLVM_PREFIX/bin/llvm-ranlib"
                -DCMAKE_NM="$LLVM_PREFIX/bin/llvm-nm"
                -DCMAKE_INSTALL_PREFIX="$bdir/install"
                -DLIBCXX_ENABLE_SHARED=OFF   -DLIBCXX_ENABLE_STATIC=ON
                -DLIBCXXABI_ENABLE_SHARED=OFF -DLIBCXXABI_ENABLE_STATIC=ON
                -DLIBUNWIND_ENABLE_SHARED=OFF -DLIBUNWIND_ENABLE_STATIC=ON
                -DLIBCXX_HAS_MUSL_LIBC=ON -DLIBCXX_CXX_ABI=libcxxabi
                -DLIBCXXABI_USE_LLVM_UNWINDER=ON -DLIBCXXABI_ENABLE_STATIC_UNWINDER=OFF
                -DLIBCXX_USE_COMPILER_RT=ON -DLIBCXXABI_USE_COMPILER_RT=ON
                -DLIBUNWIND_USE_COMPILER_RT=ON
                -DLIBCXX_ENABLE_THREADS=ON -DLIBCXXABI_ENABLE_THREADS=ON
                -DLIBCXX_HAS_PTHREAD_API=ON
                -DLIBCXXABI_HAS_CXA_THREAD_ATEXIT_IMPL=OFF
                -DLIBCXX_ENABLE_FILESYSTEM=ON
                -DLIBCXX_ENABLE_TIME_ZONE_DATABASE=OFF
                -DLIBCXX_ENABLE_EXCEPTIONS=ON -DLIBCXXABI_ENABLE_EXCEPTIONS=ON
                -DLIBCXX_ENABLE_RTTI=ON
                -DLIBCXX_INCLUDE_TESTS=OFF -DLIBCXX_INCLUDE_BENCHMARKS=OFF
                -DLIBCXX_INCLUDE_DOCS=OFF -DLIBCXXABI_INCLUDE_TESTS=OFF
                -DLIBUNWIND_INCLUDE_TESTS=OFF
            )
            cmake "${cmake_args[@]}" >/dev/null
            printf '%s\n' "$made" > "$bdir/.made-of"
        fi
        ninja -C "$bdir" install-unwind install-cxxabi install-cxx >/dev/null

        # Stage the three archives + the c++/v1 header tree into the sysroot.
        # The libunwind top-level headers (unwind.h etc.) are DELIBERATELY not
        # copied -- they would shadow clang's resource unwind.h; no C++ consumer
        # needs libunwind's public API.
        local a
        for a in libc++.a libc++abi.a libunwind.a; do
            if [[ ! -f "$bdir/install/lib/$a" ]]; then
                echo "    libcxx: expected archive $a not produced" >&2
                exit 1
            fi
        done
        # Publish order is the reuse contract: the gate above keys on
        # libc++.a, so it lands LAST (atomically, after the completeness
        # gate below). A staging pass killed part-way then leaves the old
        # libc++.a, still older than whatever triggered this rebuild -- the
        # next run rebuilds instead of serving a mixed or truncated set.
        cp "$bdir/install/lib/libc++abi.a" "$sysroot/lib/libc++abi.a"
        cp "$bdir/install/lib/libunwind.a" "$sysroot/lib/libunwind.a"
        # F4: clear the destination first -- cp -R MERGES, so a header removed or
        # renamed across a fork bump would survive as a stale ghost that could
        # shadow/misdirect a later include.
        rm -rf "$sysroot/include/c++/v1"
        mkdir -p "$sysroot/include/c++/v1"
        cp -R "$bdir/install/include/c++/v1/." "$sysroot/include/c++/v1/"
        # Toolchain-completeness gate: the exception personality + the TLS-dtor
        # ABI must be defined, or every C++ throw / thread_local dies at link.
        local defined sym
        defined="$("$LLVM_PREFIX/bin/llvm-nm" --defined-only "$sysroot/lib/libc++abi.a" 2>/dev/null)"$'\n'
        for sym in __gxx_personality_v0 __cxa_throw __cxa_thread_atexit; do
            case "$defined" in
                *" T $sym"$'\n'*) ;;
                *) echo "    libcxx: libc++abi.a missing $sym -- C++ runtime incomplete" >&2
                   exit 1 ;;
            esac
        done
        # F2b (CL-3b): -D__linux__ is retired, so libc++abi's __cxx_contention_t
        # is int64 -- identical to libc++/consumers. The CL-2 int32/int64 ODR
        # split is ELIMINATED (not merely inert), and the old atomic-wait-symbol
        # tripwire that pinned its inertness retires with it (LLVM-DESIGN 16.15).
        cp "$bdir/install/lib/libc++.a" "$sysroot/lib/libc++.a.tmp"
        mv "$sysroot/lib/libc++.a.tmp" "$sysroot/lib/libc++.a"
        printf '%s\n' "$made" > "$sysroot/.libcxx-made-of"
        ledger "libcxx (libunwind+libc++abi+libc++): BUILT"
    fi

    # The C++ prover (/pouch-hello-cxx). Compiled with the fork clang++ (the pouch
    # C++ consumer flags: -std=c++20, explicit -isystem c++/v1, _GNU_SOURCE for the
    # musl POSIX surface libc++ headers reference), then linked through the fork
    # clang++ *driver* (CL-3): the Thylacine ToolChain adds --eh-frame-hdr (so
    # libunwind finds .eh_frame via PT_GNU_EH_FRAME) + the three C++ archives + the
    # CRT + libc + builtins. NOT part of build_pouch_progs (that path is C-only).
    local cxxsrc="$REPO_ROOT/usr/pouch-hello/pouch-hello-cxx.cpp"
    if [[ -f "$cxxsrc" ]]; then
        mkdir -p "$progs_out"
        echo "==> pouch prog (C++): pouch-hello-cxx"
        # -Wno-potentially-evaluated-expression: the prover's typeid(*polymorphic)
        # RTTI check intentionally evaluates its operand (that IS the runtime-type
        # test) -- the warning is expected, not a defect.
        "$clangxx" "${SOURCE_NAMES[@]}" --target=aarch64-thylacine -march=armv8-a -moutline-atomics \
            -std=c++20 -O2 -fno-pie -nostdlibinc -D_GNU_SOURCE=1 \
            -Wno-potentially-evaluated-expression \
            -isystem "$sysroot/include/c++/v1" -isystem "$sysroot/include" \
            -c "$cxxsrc" -o "$progs_out/pouch-hello-cxx.o"
        # The Thylacine ToolChain wraps -lc++ -lc++abi -lunwind in a --start-group
        # itself, so their cross-references (libc++ -> libc++abi -> libunwind, +
        # libc++abi -> libc++ for the new/terminate handlers) resolve regardless of
        # scan order -- no hand-rolled group needed.
        "$clangxx" --target=aarch64-thylacine --sysroot="$sysroot" \
            "$progs_out/pouch-hello-cxx.o" -o "$progs_out/pouch-hello-cxx"
        # Verify the layout the kernel ELF loader requires (ET_EXEC, no PT_DYNAMIC).
        local elf_hdr elf_phdrs
        elf_hdr="$("$readelf" -h "$progs_out/pouch-hello-cxx")"
        elf_phdrs="$("$readelf" -l "$progs_out/pouch-hello-cxx")"
        case "$elf_hdr" in
            *"Type:"*EXEC*) ;;
            *) echo "    pouch-hello-cxx: not ET_EXEC -- kernel/elf.c would reject it" >&2; exit 1 ;;
        esac
        case "$elf_phdrs" in
            *DYNAMIC*) echo "    pouch-hello-cxx: has PT_DYNAMIC -- kernel/elf.c would reject it" >&2; exit 1 ;;
        esac
        echo "    pouch-hello-cxx: $(wc -c < "$progs_out/pouch-hello-cxx" | tr -d ' ') bytes (ET_EXEC, static)"
    fi
}

# --- Boosty (the browser arc, docs/BROWSER-DESIGN.md): ICU + JavaScriptCore -------
# B-0: WebKit's JSCOnly port, static, against a cross-built ICU. B-2c: every JIT tier is
# built (upstream no longer builds JIT without DFG/FTL on ARM64) and patch 0002 forced
# DFG, FTL, BBQ and OMG off at run time, so the Baseline JIT and the YARR regexp JIT ran;
# patch 0004 (B-2d) opened the DFG, patch 0005 (B-2e1) the FTL, and patch 0006 (B-2e3)
# Wasm's BBQ and OMG, synchronized through SYS_ICACHE_SYNC_SPACE;
# the pool is one SYS_JIT_CREATE region written through a sealed execute-only thunk
# (usr/ports/webkit/patches/0002); jsc takes CAP_JIT by the SELF form.
# Without CAP_JIT the pool is refused and JSC runs its LLInt + IPInt interpreters. DEFAULT-OFF (CHUNK_WEBKIT /
# THYLACINE_BAKE_WEBKIT=1): ~10 min of ICU + ~30 min of JSC on this host, and the
# source is neither vendored nor small (a sparse partial clone beside the other
# forks). Pins live in tools/build-manifest.toml ([source.webkit], [cache.icu4c]);
# `tools/forage.sh webkit` gathers both. Everything lands under build/pouch/ ON
# PURPOSE: a sysroot rebuild wipes it, and a static binary linked against the old
# libc.a is exactly what must not survive one.
WEBKIT_PIN="57bd049a46a7b7259b5c6af5acc9d4ac8322b752"   # tag webkitgtk-2.54.6
ICU_VER="78.3"
ICU_TGZ="icu4c-78.3-sources.tgz"
ICU_SHA256="3a2e7a47604ba702f345878308e6fefeca612ee895cf4a5f222e7955fabfe0c0"
# --- Boosty B-3d: the browser's image codecs (libpng, libjpeg-turbo, libwebp),
# cross-built static. Pins mirror tools/build-manifest.toml [cache.libpng] /
# [cache.libjpeg-turbo] / [cache.libwebp]. ---
PNG_VER="1.6.59"
PNG_TARBALL="libpng-1.6.59.tar.xz"
PNG_SHA256="d80dd2a38a37f803cb9b6ac7b14bd6e74ddc3b654780a8380bdf93523fdb4389"
JPEG_VER="3.2.0"
JPEG_TARBALL="libjpeg-turbo-3.2.0.tar.gz"
JPEG_SHA256="6f30092cef9fb839779646608f4ee14ae3cbac989c47fa05e841b0841f09878e"
WEBP_VER="1.6.0"
WEBP_TARBALL="libwebp-1.6.0.tar.gz"
WEBP_SHA256="e4ab7009bf0629fd11982d4c2aa83964cf244cffba7347ecd39019a9e38c4564"
# --- Boosty B-3e: libxml2, with the W3C XML conformance suite its CI runs
# (runxmlconf). Pins mirror [cache.libxml2] / [cache.xmlts]. ---
XML_VER="2.15.4"
XML_TARBALL="libxml2-2.15.4.tar.xz"
XML_SHA256="98087fd181d9070724f3fbc65c7377db03038eb92bd882374daff44940138821"
XMLTS_TARBALL="xmlts20080827.tar.gz"
XMLTS_SHA256="96151685cec997e1f9f3387e3626d61e6284d4d6e66e0e440c209286c03e9cc7"
# --- Boosty B-3f: FreeType and HarfBuzz. Both register their tests with meson,
# so meson is pinned too, run from its release tarball. FreeType's issue-1063
# reads a font its download script fetches; the zip is trusted on first fetch
# and the font in it is checked by the digest upstream's script pins the head
# of. Pins mirror [cache.meson] / [cache.freetype] / [cache.ftfont] /
# [cache.harfbuzz]. ---
MESON_VER="1.12.1"
MESON_TARBALL="meson-1.12.1.tar.gz"
MESON_SHA256="ab0a6ca09f8ef70c564c8241fb5a23957886a0b53fb58412b5e07eaf07dba743"
FT_VER="2.15.0"
FT_TARBALL="freetype-2.15.0.tar.xz"
FT_SHA256="93cd47eb719c325107f2d3cf087d06299e944c3b48a40b55537302304dea1dd5"
FTFONT_ZIP="As.I.Lay.Dying.zip"
FTFONT_SHA256="09fceee7c335975a454500b000f75ee7f7b5c4f14b2dc241d6416f77967e9d1b"
FTFONT_TTF_SHA256="ef146bbc2673b38715afcc70dca484cc64457438da8627a27cf95680e982f0a6"
HB_VER="14.6.0"
HB_TARBALL="harfbuzz-14.6.0.tar.xz"
HB_SHA256="d07a007327277708a2a73ae437887cdbaf282937f6d03ca5467723e9099af586"
# --- Boosty B-3g: fontconfig, and the DejaVu release /lib/font's DejaVu faces
# come from (third_party/dejavu-fonts vendors that release's four Sans
# Condensed faces). Pins mirror [cache.fontconfig] / [cache.dejavu]. ---
FC_VER="2.18.3"
FC_TARBALL="fontconfig-2.18.3.tar.xz"
FC_SHA256="4f7b554a38cdf78c033f666c8871f3749e14a094f65a07f630c91ed0b43d35e3"
DEJAVU_VER="2.37"
DEJAVU_TARBALL="dejavu-fonts-ttf-2.37.tar.bz2"
DEJAVU_SHA256="fa9ca4d13871dd122f61258a80d01751d603b4d3ee14095d65453b4e846e17d7"
# --- Boosty B-3i: SQLite. The source zip, not the amalgamation: only it has the
# test programs and their data. Pins mirror [cache.sqlite]. ---
SQLITE_VER="3.55.0"
SQLITE_VNUM="3550000"
SQLITE_ZIP="sqlite-src-3550000.zip"
SQLITE_SHA256="253298b330bb5c78035db3334610b7aad3f03f92f6079a667ab22d58e3c91a8f"
# --- Boosty B-3j: OpenSSL, the long-term release line. Pins mirror
# [cache.openssl]. usr/ports/openssl/tests holds upstream's test suite as it
# was recorded with this release and these options: with others
# tools/openssl-testlist.py stops the build until it is recorded again. ---
OPENSSL_VER="3.5.10"
OPENSSL_TARBALL="openssl-3.5.10.tar.gz"
OPENSSL_SHA256="809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03"
# Static: no shared libraries, no loadable modules, nothing that calls dlopen.
# async switches stacks with ucontext, which musl has not; afalg is a Linux
# socket family.
OPENSSL_OPTIONS=( linux-aarch64 no-shared no-module no-dso no-async no-afalgeng )
# Upstream's switch for a system without IPv6, which would else be taken from
# AF_INET6 being defined; netd speaks IPv4 (NET-DESIGN section 18). Not among the
# options, because no recipe asks for it: the recording stands with and without.
OPENSSL_DEFINES=( -DOPENSSL_USE_IPV6=0 )


# --- Boosty B-3l: libpsl (which names may not hold a cookie) and curl. Pins
# mirror [cache.libpsl] and [cache.curl]. ---
PSL_VER="0.23.3"
PSL_TARBALL="libpsl-0.23.3.tar.gz"
PSL_SHA256="93941f85a1e7bd593fa94f299233cb5dfc91cd144fd9a78a6ceb75001c5b03be"
CURL_VER="8.24.0"
CURL_TARBALL="curl-8.24.0.tar.xz"
CURL_SHA256="fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174"
# The protocols are the three WebKit names (CurlContext.cpp), which refuses to
# start when one is missing. It speaks WebSocket itself over CONNECT_ONLY. No
# HTTP/2: that is nghttp2, a port of its own.
CURL_OPTIONS=( --disable-shared --enable-static --with-pic --disable-docs
    --with-ca-bundle=/etc/ssl/certs/ca-certificates.crt
    --disable-dict --disable-ftp --disable-gopher --disable-imap --disable-ipfs --disable-ldap --disable-ldaps
    --disable-mqtt --disable-pop3 --disable-rtsp --disable-smtp --disable-telnet --disable-tftp --disable-websockets
    --without-nghttp2 --without-brotli --without-zstd --without-libidn2 --without-libssh2 )

webkit_jobs() {
    # JSC's unified sources peak well over 1 GiB per job; this host has 8 GiB.
    # Default = min(ncpu, RAM_GiB * 5 / 8), floor 2. WEBKIT_JOBS overrides.
    if [[ -n "${WEBKIT_JOBS:-}" ]]; then echo "$WEBKIT_JOBS"; return; fi
    local ncpu mem_gib j
    ncpu="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
    mem_gib="$(( $(sysctl -n hw.memsize 2>/dev/null || echo 8589934592) / 1073741824 ))"
    j=$(( mem_gib * 5 / 8 )); (( j > ncpu )) && j="$ncpu"; (( j < 2 )) && j=2
    echo "$j"
}

# The machine that builds, for a configure that is told --host. Told no --build, autoconf finds out
# whether it crosses by starting the first program it links. An ARM Linux does start one of
# Thylacine's: its system calls mean something else there, the one that ends it too, and
# configure waits for it for ever. (The OS version is left out: it is no input of a library.)
build_machine() {
    "$LLVM_PREFIX/bin/clang" -dumpmachine | sed 's/darwin.*/darwin/'
}

build_icu() {
    # Two passes, because ICU's build runs its own tools (genrb, pkgdata, icupkg):
    # a HOST build supplies them, the CROSS build consumes it via --with-cross-build.
    # Static data packaging + --disable-dyload: jsc links statically, and ICU's
    # data rides in libicudata.a rather than a file it would map MAP_SHARED,
    # which Pouch does not serve. The target triple goes in CC/CXX THEMSELVES -- with --target only
    # in CFLAGS, ICU's dependency-generation steps compile for the host.
    local sysroot="$BUILD_DIR/sysroot"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local clang_c="${POUCH_CC:-$fork/build/bin/clang}"
    local clangxx="${POUCH_CXX:-$fork/build/bin/clang++}"
    local tgz="$BUILD_DIR/cache/$ICU_TGZ"
    local base="$BUILD_DIR/pouch/icu"
    local host="$BUILD_DIR/icu-host"          # host tools: survive a sysroot rebuild
    local stage="$base/stage"
    local jobs; jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"

    if [[ ! -x "$clangxx" ]]; then
        echo "==> icu: fork clang++ not found at $clangxx -- skipping (build the LLVM fork)"
        return 0
    fi
    if [[ ! -f "$tgz" ]]; then
        echo "==> icu: $tgz is absent -- run 'tools/forage.sh webkit' (pin: [cache.icu4c])" >&2
        exit 1
    fi
    local have; have="$(shasum -a 256 "$tgz" | awk '{print $1}')"
    if [[ "$have" != "$ICU_SHA256" ]]; then
        echo "==> icu: $ICU_TGZ sha256 mismatch (got $have, want $ICU_SHA256)" >&2
        exit 1
    fi
    need_cxx_sysroot

    # U_HAVE_MMAP=0: a data file ICU opens by path (the tests' packages; none of
    # the common data, which libicudata.a carries) is read into memory, not
    # mapped MAP_SHARED. --enable-tests only generates the test makefiles
    # (build_lib_tests runs them); `make all` builds no test.
    local tflags="${SOURCE_NAMES[*]} --target=aarch64-thylacine -march=armv8-a -moutline-atomics"
    local cflags="-O2 -fPIC -nostdlibinc -D_GNU_SOURCE=1 -DU_HAVE_MMAP=0 -isystem $sysroot/include"
    local cxxflags="-O2 -fPIC -nostdlibinc -D_GNU_SOURCE=1 -DU_HAVE_MMAP=0 -isystem $sysroot/include/c++/v1 -isystem $sysroot/include"
    local cfgargs=( --build="$(build_machine)" --host=aarch64-unknown-linux-musl --with-cross-build="$host"
          --disable-shared --enable-static --with-data-packaging=static --enable-tests
          --disable-samples --disable-extras --disable-icuio --disable-layoutex
          --disable-dyload --prefix=/ )
    # The reuse test compares the flags too: a stage built under other flags is
    # not up to date because its files are newer than their inputs.
    local stamp="$stage/.thylacine-config"
    local recipe; recipe="$(recipe_sum_cxx build_icu)" || exit 1
    local want_stamp="$recipe | $tflags | $cflags | $cxxflags | ${cfgargs[*]}"

    if [[ -f "$stage/lib/libicuuc.a" && -f "$stage/lib/libicui18n.a" && -f "$stage/lib/libicudata.a" \
          && ! "$sysroot/lib/libc++.a" -nt "$stage/lib/libicuuc.a" \
          && ! "$tgz" -nt "$stage/lib/libicuuc.a" \
          && -f "$stamp" && "$(cat "$stamp")" == "$want_stamp" ]]; then
        ledger "icu $ICU_VER: REUSED (cached + up-to-date)"
        return 0
    fi

    echo "==> building ICU $ICU_VER (host tools, then aarch64-thylacine static, -j$jobs)"
    rm -rf "$base"; mkdir -p "$base/src" "$base/cross"
    tar -xzf "$tgz" -C "$base/src"
    local src="$base/src/icu/source"
    [[ -f "$src/configure" ]] || { echo "==> icu: unexpected tarball layout (no icu/source/configure)" >&2; exit 1; }

    if [[ ! -x "$host/bin/genrb" || "$tgz" -nt "$host/bin/genrb" ]]; then
        rm -rf "$host"; mkdir -p "$host"
        ( cd "$host" && "$src/configure" --disable-shared --enable-static --disable-tests \
              --disable-samples --disable-extras --disable-icuio --disable-layoutex \
              > configure.log 2>&1 && make -j"$jobs" > build.log 2>&1 ) \
            || { echo "==> icu: HOST build failed -- see $host/{configure,build}.log" >&2; exit 1; }
    fi

    ( cd "$base/cross" && \
      CC="$clang_c $tflags" CXX="$clangxx $tflags" \
      CFLAGS="$cflags" CXXFLAGS="$cxxflags" LDFLAGS="--sysroot=$sysroot -static" \
      AR="$LLVM_PREFIX/bin/llvm-ar" RANLIB="$LLVM_PREFIX/bin/llvm-ranlib" \
      "$src/configure" "${cfgargs[@]}" > configure.log 2>&1 \
      && make -j"$jobs" > build.log 2>&1 \
      && make install DESTDIR="$stage" > install.log 2>&1 ) \
        || { echo "==> icu: CROSS build failed -- see $base/cross/{configure,build,install}.log" >&2; exit 1; }
    [[ -f "$stage/lib/libicuuc.a" && -f "$stage/include/unicode/uversion.h" ]] \
        || { echo "==> icu: install produced no libicuuc.a / headers under $stage" >&2; exit 1; }
    require_pic icu "$stage"/lib/*.a
    printf '%s' "$want_stamp" > "$stamp"
    echo "    icu: $(du -sh "$stage/lib" | cut -f1) of static libs at $stage"
    ledger "icu $ICU_VER: BUILT (static, data packaged in libicudata.a)"
}

# One CMake library under build/pouch/<name>: the tarball checked against its
# pin, unpacked fresh with the port's patches (usr/ports/<name>/patches, in
# order), configured with the pouch C++ toolchain, built WHOLE -- the library
# and upstream's test programs, which build_lib_tests runs -- and the library
# installed into <name>/stage. Reused when the stamp (pin, patch contents,
# configure line) matches and neither libc nor the toolchain is newer. A
# leading `+<tarball>=<sha256>` is a second pinned tarball (test data upstream
# fetches separately), unpacked into the source top after the patches.
#   cmake_lib <name> <tarball> <sha256> <top-dir> [+<tarball>=<sha256>...] [cmake args...]
cmake_lib() {
    local name="$1" tarball="$2" sha="$3" top="$4"; shift 4
    local -a extras=()
    while [[ "${1:-}" == +* ]]; do extras+=("${1#+}"); shift; done
    local sysroot="$BUILD_DIR/sysroot"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local base="$BUILD_DIR/pouch/$name"
    local src="$base/src/$top" bdir="$base/build" stage="$base/stage"
    local file="$BUILD_DIR/cache/$tarball"
    local toolchain="$REPO_ROOT/cmake/Toolchain-aarch64-pouch-cxx.cmake"
    local jobs; jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
    local -a patches=()
    local p
    for p in "$REPO_ROOT/usr/ports/$name/patches"/*.patch; do
        [[ -e "$p" ]] && patches+=("$p")
    done

    [[ -x "$fork/build/bin/clang++" ]] \
        || { echo "==> $name: fork clang++ not found at $fork/build/bin/clang++ (build the LLVM fork)" >&2; exit 1; }
    [[ -f "$file" ]] \
        || { echo "==> $name: $file is absent -- run 'tools/forage.sh cache.$name'" >&2; exit 1; }
    local have; have="$(shasum -a 256 "$file" | awk '{print $1}')"
    [[ "$have" == "$sha" ]] \
        || { echo "==> $name: $tarball sha256 mismatch (got $have, want $sha)" >&2; exit 1; }
    local x xf
    for x in ${extras[@]+"${extras[@]}"}; do
        xf="$BUILD_DIR/cache/${x%%=*}"
        [[ -f "$xf" ]] \
            || { echo "==> $name: $xf is absent -- run 'tools/forage.sh' for its [cache.*] pin" >&2; exit 1; }
        have="$(shasum -a 256 "$xf" | awk '{print $1}')"
        [[ "$have" == "${x#*=}" ]] \
            || { echo "==> $name: ${x%%=*} sha256 mismatch (got $have, want ${x#*=})" >&2; exit 1; }
    done
    need_cxx_sysroot

    # The patches by content: an edited patch rebuilds even when its name stays.
    local patch_sums=""
    (( ${#patches[@]} )) && patch_sums="$(shasum -a 256 "${patches[@]}" | awk '{print $1}' | tr '\n' ' ')"
    # So are the archives an option names (libwebp's -DPNG_LIBRARY=...): a
    # dependency rebuilt with other bytes relinks the tests here, and one
    # rebuilt byte for byte does not.
    local dep_sums="" arg val
    for arg in "$@"; do
        val="${arg#-D*=}"
        if [[ "$val" != "$arg" && -f "$val" ]]; then
            dep_sums="$dep_sums$(shasum -a 256 "$val" | awk '{print $1}') "
        fi
    done
    local -a common=( -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON )
    local recipe; recipe="$(recipe_sum_cxx cmake_lib "${FUNCNAME[1]}")" || exit 1
    local want_stamp="$sha | $patch_sums | ${extras[*]-} | $dep_sums| $recipe | ${common[*]} | $*"
    local stamp="$stage/.thylacine-config"
    if [[ -f "$stamp" && "$(cat "$stamp")" == "$want_stamp" \
          && ! "$sysroot/lib/libc.a" -nt "$stamp" && ! "$sysroot/lib/libc++.a" -nt "$stamp" \
          && ! "$toolchain" -nt "$stamp" && ! "$REPO_ROOT/cmake/Platform/Thylacine.cmake" -nt "$stamp" ]]; then
        ledger "$name: REUSED (cached + up-to-date)"
        return 0
    fi

    echo "==> building $name (static, with upstream's tests, -j$jobs)"
    rm -rf "$base"; mkdir -p "$base/src" "$bdir"
    tar -xf "$file" -C "$base/src"
    [[ -f "$src/CMakeLists.txt" ]] \
        || { echo "==> $name: unexpected tarball layout (no $top/CMakeLists.txt)" >&2; exit 1; }
    for p in ${patches[@]+"${patches[@]}"}; do
        apply_patch_exact "$src" "$p" "$name"
    done
    for x in ${extras[@]+"${extras[@]}"}; do
        tar -xf "$BUILD_DIR/cache/${x%%=*}" -C "$src" \
            || { echo "==> $name: ${x%%=*} does not unpack" >&2; exit 1; }
    done
    cmake -S "$src" -B "$bdir" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
        -DLLVMFORK="$fork/build" -DHOSTLLVM="$LLVM_PREFIX" -DTHYLACINE_SYSROOT="$sysroot" \
        "${common[@]}" -DCMAKE_INSTALL_PREFIX="$stage" "$@" \
        > "$base/configure.log" 2>&1 \
        || { echo "==> $name: cmake configure failed -- see $base/configure.log" >&2; tail -20 "$base/configure.log" >&2; exit 1; }
    ninja -C "$bdir" -j"$jobs" > "$base/build.log" 2>&1 \
        || { echo "==> $name: build failed -- see $base/build.log" >&2; tail -30 "$base/build.log" >&2; exit 1; }
    # Installed at the stage itself: GNUInstallDirs puts a prefix of / under
    # /usr, which would leave the stage's lib/ and include/ empty.
    cmake --install "$bdir" > "$base/install.log" 2>&1 \
        || { echo "==> $name: install failed -- see $base/install.log" >&2; exit 1; }
    [[ -d "$stage/lib" && -d "$stage/include" ]] \
        || { echo "==> $name: the install left no lib/ and include/ under $stage" >&2; exit 1; }
    require_pic "$name" "$stage"/lib/*.a
    printf '%s' "$want_stamp" > "$stamp"
    ledger "$name: BUILT (static, $(du -sh "$stage/lib" | cut -f1) of libs at $stage)"
}

build_libpng() {
    build_zlib
    local sysroot="$BUILD_DIR/sysroot"
    # FindZLIB's root-path search finds nothing in the sysroot's flat layout.
    cmake_lib libpng "$PNG_TARBALL" "$PNG_SHA256" "libpng-$PNG_VER" \
        -DPNG_SHARED=OFF -DPNG_STATIC=ON -DPNG_TESTS=ON -DPNG_TOOLS=OFF -DPNG_FRAMEWORK=OFF \
        -DZLIB_LIBRARY="$sysroot/lib/libz.a" -DZLIB_INCLUDE_DIR="$sysroot/include"
}

build_libjpeg() {
    cmake_lib libjpeg-turbo "$JPEG_TARBALL" "$JPEG_SHA256" "libjpeg-turbo-$JPEG_VER" \
        -DENABLE_SHARED=OFF -DENABLE_STATIC=ON -DWITH_TURBOJPEG=ON -DWITH_TOOLS=ON -DWITH_TESTS=ON
}

# cwebp and dwebp read and write PNG and JPEG through libpng and libjpeg-turbo
# above, so the round trip also crosses the other two codecs.
build_libwebp() {
    build_libpng
    build_libjpeg
    local png="$BUILD_DIR/pouch/libpng/stage" jpeg="$BUILD_DIR/pouch/libjpeg-turbo/stage"
    local sysroot="$BUILD_DIR/sysroot"
    cmake_lib libwebp "$WEBP_TARBALL" "$WEBP_SHA256" "libwebp-$WEBP_VER" \
        -DWEBP_LINK_STATIC=ON -DBUILD_SHARED_LIBS=OFF \
        -DWEBP_BUILD_CWEBP=ON -DWEBP_BUILD_DWEBP=ON -DWEBP_BUILD_WEBPINFO=ON \
        -DWEBP_BUILD_WEBPMUX=ON -DWEBP_BUILD_LIBWEBPMUX=ON -DWEBP_BUILD_EXTRAS=ON \
        -DWEBP_BUILD_IMG2WEBP=OFF -DWEBP_BUILD_GIF2WEBP=OFF -DWEBP_BUILD_ANIM_UTILS=OFF \
        -DWEBP_BUILD_VWEBP=OFF -DWEBP_BUILD_WEBP_JS=OFF -DWEBP_BUILD_FUZZTEST=OFF \
        -DZLIB_LIBRARY="$sysroot/lib/libz.a" -DZLIB_INCLUDE_DIR="$sysroot/include" \
        -DPNG_LIBRARY="$png/lib/libpng16.a" -DPNG_PNG_INCLUDE_DIR="$png/include" \
        -DJPEG_LIBRARY="$jpeg/lib/libjpeg.a" -DJPEG_INCLUDE_DIR="$jpeg/include"
}

# The configuration of upstream's static CMake CI job (.gitlab-ci.yml
# cmake:linux:gcc:static, .gitlab-ci/test_cmake.sh): schematron, zlib and the
# HTTP ABI stubs on; the Python bindings, which carry no C tests, off. The W3C
# suite unpacks as xmlconf/, which registers runxmlconf, as upstream's CI
# image links it.
build_libxml2() {
    build_zlib
    local sysroot="$BUILD_DIR/sysroot"
    cmake_lib libxml2 "$XML_TARBALL" "$XML_SHA256" "libxml2-$XML_VER" "+$XMLTS_TARBALL=$XMLTS_SHA256" \
        -DBUILD_SHARED_LIBS=OFF -DLIBXML2_WITH_TESTS=ON -DLIBXML2_WITH_PROGRAMS=ON \
        -DLIBXML2_WITH_HTTP=ON -DLIBXML2_WITH_SCHEMATRON=ON -DLIBXML2_WITH_ZLIB=ON \
        -DLIBXML2_WITH_PYTHON=OFF -DLIBXML2_WITH_DOCS=OFF \
        -DZLIB_LIBRARY="$sysroot/lib/libz.a" -DZLIB_INCLUDE_DIR="$sysroot/include"
}

# The pinned meson, unpacked once from its release tarball: meson.py runs from
# the tree, and this host has no meson of its own. Prints the meson.py path.
meson_tool() {
    local file="$BUILD_DIR/cache/$MESON_TARBALL" dir="$BUILD_DIR/meson"
    local py="$dir/meson-$MESON_VER/meson.py"
    if [[ -f "$py" && "$(cat "$dir/.sha256" 2>/dev/null)" == "$MESON_SHA256" ]]; then
        echo "$py"
        return 0
    fi
    [[ -f "$file" ]] \
        || { echo "==> meson: $file is absent -- run 'tools/forage.sh cache.meson'" >&2; exit 1; }
    local have; have="$(shasum -a 256 "$file" | awk '{print $1}')"
    [[ "$have" == "$MESON_SHA256" ]] \
        || { echo "==> meson: $MESON_TARBALL sha256 mismatch (got $have, want $MESON_SHA256)" >&2; exit 1; }
    rm -rf "$dir"; mkdir -p "$dir"
    tar -xzf "$file" -C "$dir" && [[ -f "$py" ]] \
        || { echo "==> meson: $MESON_TARBALL did not unpack to meson-$MESON_VER/meson.py" >&2; exit 1; }
    printf '%s' "$MESON_SHA256" > "$dir/.sha256"
    echo "$py"
}

# cmake_lib's contract for a project whose tests only meson registers: a
# pinned tarball, the port's patches (usr/ports/<project>/patches, the project
# named by the tarball's top directory, so FreeType's two passes share one
# series), static, its tests built, a stamp of every input. `--pc DIR`
# (repeated, first) names a dependency's pkg-config directory; `--prefix DIR`
# (first too) is the prefix on the device, for a library that compiles its
# install paths in: it installs under the stage with DESTDIR, so the stage
# holds DIR's tree rather than lib/ and include/ at its top. The rest are
# meson -D options. The cross file is cmake/Toolchain-aarch64-pouch-cxx.cmake
# in meson's terms, and only the named pkg-config directories are searched,
# so nothing from this host's own libraries can be found. The toolchain flags
# sit in the compiler exelist, as tools/clade-mesa-cross.sh measured they must:
# meson's header and function checks drop an `-isystem <dir>` pair from
# c_args, and with -nostdlibinc that leaves no libc headers at all (measured
# here too: FreeType's checks found no unistd.h, fcntl.h or sys/mman.h).
meson_lib() {
    local name="$1" tarball="$2" sha="$3" top="$4"; shift 4
    local sysroot="$BUILD_DIR/sysroot"
    local -a pcdirs=( "$sysroot/lib/pkgconfig" )
    local prefix=""
    while [[ "${1:-}" == --pc || "${1:-}" == --prefix ]]; do
        if [[ "$1" == --pc ]]; then pcdirs+=("$2"); else prefix="$2"; fi
        shift 2
    done
    [[ -z "$prefix" || "$prefix" == /* ]] \
        || { echo "==> $name: --prefix $prefix is not an absolute device path" >&2; exit 1; }
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local base="$BUILD_DIR/pouch/$name"
    local src="$base/src/$top" bdir="$base/build" stage="$base/stage"
    # Where lib/ and include/ land: the stage, or the prefix's tree inside it.
    local root="$stage$prefix"
    local file="$BUILD_DIR/cache/$tarball"
    local cc="$fork/build/bin/clang" cxx="$fork/build/bin/clang++"
    local jobs; jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
    local -a patches=()
    local p
    for p in "$REPO_ROOT/usr/ports/${top%-*}/patches"/*.patch; do
        [[ -e "$p" ]] && patches+=("$p")
    done

    [[ -x "$cxx" ]] \
        || { echo "==> $name: fork clang++ not found at $cxx (build the LLVM fork)" >&2; exit 1; }
    [[ -f "$file" ]] \
        || { echo "==> $name: $file is absent -- run 'tools/forage.sh' for its [cache.*] pin" >&2; exit 1; }
    local have; have="$(shasum -a 256 "$file" | awk '{print $1}')"
    [[ "$have" == "$sha" ]] \
        || { echo "==> $name: $tarball sha256 mismatch (got $have, want $sha)" >&2; exit 1; }
    need_cxx_sysroot
    local meson; meson="$(meson_tool)" || exit 1
    local pkgconf; pkgconf="$(command -v pkg-config)" \
        || { echo "==> $name: this host has no pkg-config (brew install pkgconf)" >&2; exit 1; }

    local d pclist=""
    for d in "${pcdirs[@]}"; do
        [[ -d "$d" ]] || { echo "==> $name: pkg-config directory $d is absent" >&2; exit 1; }
        pclist="$pclist${pclist:+, }'$d'"
    done
    local flags="$(printf "'%s', " "${SOURCE_NAMES[@]}")'--target=aarch64-thylacine', '--sysroot=$sysroot', '-march=armv8-a', '-moutline-atomics', '-fno-pie', '-nostdlibinc'"
    local cross="[binaries]
c = ['$cc', $flags, '-isystem', '$sysroot/include']
cpp = ['$cxx', $flags, '-isystem', '$sysroot/include/c++/v1', '-isystem', '$sysroot/include']
ar = '$LLVM_PREFIX/bin/llvm-ar'
nm = '$LLVM_PREFIX/bin/llvm-nm'
ranlib = '$LLVM_PREFIX/bin/llvm-ranlib'
strip = '$LLVM_PREFIX/bin/llvm-strip'
objcopy = '$LLVM_PREFIX/bin/llvm-objcopy'
pkg-config = '$pkgconf'
# A dependency pkg-config cannot find would otherwise be looked for among this
# host's own CMake packages (measured: \"tried pkg-config and cmake\").
cmake = 'false'

[properties]
needs_exe_wrapper = true
pkg_config_libdir = [$pclist]

[built-in options]
c_args = ['-D_GNU_SOURCE=1']
cpp_args = ['-D_GNU_SOURCE=1']
c_link_args = ['-static']
cpp_link_args = ['-static']
default_library = 'static'
prefer_static = true

[host_machine]
system = 'thylacine'
cpu_family = 'aarch64'
cpu = 'armv8-a'
endian = 'little'
"

    # Every input by content: the tarball, the patches, the cross file (this
    # function's text), and the archives and .pc files of each dependency
    # directory -- the sysroot's included, so a new libc relinks the tests.
    local patch_sums="" dep_sums cross_sum
    (( ${#patches[@]} )) && patch_sums="$(shasum -a 256 "${patches[@]}" | awk '{print $1}' | tr '\n' ' ')"
    dep_sums="$(for d in "${pcdirs[@]}"; do find "$d" "$d/.." -maxdepth 1 -type f \( -name '*.pc' -o -name '*.a' \); done \
                | LC_ALL=C sort | xargs shasum -a 256 | shasum -a 256 | awk '{print $1}')"
    cross_sum="$(printf '%s' "$cross" | shasum -a 256 | awk '{print $1}')"
    local recipe; recipe="$(recipe_sum_cxx meson_tool meson_lib "${FUNCNAME[1]}")" || exit 1
    local want_stamp="$sha | $patch_sums | meson $MESON_VER | $recipe | cross $cross_sum | deps $dep_sums | ${prefix:+prefix $prefix | }$*"
    local stamp="$stage/.thylacine-config"
    if [[ -f "$stamp" && "$(cat "$stamp")" == "$want_stamp" ]]; then
        ledger "$name: REUSED (cached + up-to-date)"
        return 0
    fi

    echo "==> building $name (static, meson, with upstream's tests, -j$jobs)"
    rm -rf "$base"; mkdir -p "$base/src"
    tar -xf "$file" -C "$base/src"
    [[ -f "$src/meson.build" ]] \
        || { echo "==> $name: unexpected tarball layout (no $top/meson.build)" >&2; exit 1; }
    for p in ${patches[@]+"${patches[@]}"}; do
        apply_patch_exact "$src" "$p" "$name"
    done
    printf '%s' "$cross" > "$base/cross.ini"
    # nofallback: a dependency comes from the directories above or not at all,
    # never from a subproject meson would fetch.
    python3 "$meson" setup "$bdir" "$src" --cross-file "$base/cross.ini" \
        --prefix "${prefix:-$stage}" --libdir lib --wrap-mode=nofallback "$@" > "$base/configure.log" 2>&1 \
        || { echo "==> $name: meson setup failed -- see $base/configure.log" >&2; tail -20 "$base/configure.log" >&2; exit 1; }
    ninja -C "$bdir" -j"$jobs" > "$base/build.log" 2>&1 \
        || { echo "==> $name: build failed -- see $base/build.log" >&2; tail -30 "$base/build.log" >&2; exit 1; }
    # A device prefix installs under DESTDIR, which meson also applies to the
    # absolute directories it derives from that prefix (/usr's sysconfdir is
    # /etc), so nothing is written outside the stage.
    if [[ -n "$prefix" ]]; then
        DESTDIR="$stage" python3 "$meson" install -C "$bdir" > "$base/install.log" 2>&1 \
            || { echo "==> $name: install failed -- see $base/install.log" >&2; exit 1; }
    else
        python3 "$meson" install -C "$bdir" > "$base/install.log" 2>&1 \
            || { echo "==> $name: install failed -- see $base/install.log" >&2; exit 1; }
    fi
    [[ -d "$root/lib" && -d "$root/include" ]] \
        || { echo "==> $name: the install left no lib/ and include/ under $root" >&2; exit 1; }
    require_pic "$name" "$root"/lib/*.a
    printf '%s' "$want_stamp" > "$stamp"
    ledger "$name: BUILT (static, meson $MESON_VER, $(du -sh "$root/lib" | cut -f1) of libs at $root)"
}

# FreeType and HarfBuzz each use the other: HarfBuzz shapes FreeType faces, and
# FreeType's autohinter finds a script's glyphs through HarfBuzz. So FreeType
# builds twice, the order distributions use: without HarfBuzz, for HarfBuzz to
# build against, then with it (which also registers FreeType's issue-1441).
# PNG for colour bitmap glyphs (libpng, B-3d); zlib from the sysroot; brotli
# (WOFF2 inside FreeType) and bzip2 off.
FT_OPTIONS=( -Dpng=enabled -Dzlib=system -Dbrotli=disabled -Dbzip2=disabled )

build_freetype_nohb() {
    build_libpng
    meson_lib freetype-nohb "$FT_TARBALL" "$FT_SHA256" "freetype-$FT_VER" \
        --pc "$BUILD_DIR/pouch/libpng/stage/lib/pkgconfig" \
        "${FT_OPTIONS[@]}" -Dharfbuzz=disabled -Dtests=disabled
}

# Upstream's defaults (buildtype debugoptimized, b_ndebug if-release: its tests
# and the fuzzer driver assert), with ICU and FreeType on. GLib is off, and with
# it the utilities (hb-shape, hb-subset: util/meson.build builds them only with
# GLib) and the suites they drive -- test/api, test/shape, test/subset:
# dec-2026-10-14-b3-test-bar skips HarfBuzz's GLib suites. The utilities option
# stays at its default, on: it also registers test/vector. Cairo, chafa, the
# docs and introspection need GLib or the host.
build_harfbuzz() {
    build_freetype_nohb
    build_icu
    local icu="$BUILD_DIR/pouch/icu/stage" f
    [[ -f "$icu/lib/libicuuc.a" ]] \
        || { echo "==> harfbuzz: ICU is not built (see above)" >&2; exit 1; }
    # ICU installs with prefix / under DESTDIR=<stage>, so its .pc files name
    # -L/lib; meson gets copies naming the stage instead (ICU itself, which
    # JSC links, is left as it is). Beside lib/pkgconfig, so meson_lib's stamp
    # still hashes the archives in lib/.
    rm -rf "$icu/lib/pkgconfig-staged"; mkdir -p "$icu/lib/pkgconfig-staged"
    for f in "$icu/lib/pkgconfig"/*.pc; do
        sed "s|^prefix = /\$|prefix = $icu|" "$f" > "$icu/lib/pkgconfig-staged/$(basename "$f")"
        grep -q "^prefix = $icu\$" "$icu/lib/pkgconfig-staged/$(basename "$f")" \
            || { echo "==> harfbuzz: $f has no 'prefix = /' line to rewrite" >&2; exit 1; }
    done
    meson_lib harfbuzz "$HB_TARBALL" "$HB_SHA256" "harfbuzz-$HB_VER" \
        --pc "$BUILD_DIR/pouch/freetype-nohb/stage/lib/pkgconfig" \
        --pc "$BUILD_DIR/pouch/libpng/stage/lib/pkgconfig" \
        --pc "$icu/lib/pkgconfig-staged" \
        -Dfreetype=enabled -Dicu=enabled -Dglib=disabled -Dgobject=disabled \
        -Dcairo=disabled -Dchafa=disabled -Ddocs=disabled -Dintrospection=disabled \
        -Dtests=enabled
}

# The FreeType the browser links, and the one whose tests run (harfbuzz.pc
# requires freetype2, which the first pass provides). issue-1063's font goes
# into tests/data, checked by its own digest as well as the zip's.
build_freetype() {
    build_harfbuzz
    meson_lib freetype "$FT_TARBALL" "$FT_SHA256" "freetype-$FT_VER" \
        --pc "$BUILD_DIR/pouch/libpng/stage/lib/pkgconfig" \
        --pc "$BUILD_DIR/pouch/harfbuzz/stage/lib/pkgconfig" \
        --pc "$BUILD_DIR/pouch/freetype-nohb/stage/lib/pkgconfig" \
        "${FT_OPTIONS[@]}" -Dharfbuzz=enabled -Dtests=enabled
    local data="$BUILD_DIR/pouch/freetype/src/freetype-$FT_VER/tests/data"
    local ttf="$data/As.I.Lay.Dying.ttf" zip="$BUILD_DIR/cache/$FTFONT_ZIP" have
    if [[ "$(shasum -a 256 "$ttf" 2>/dev/null | awk '{print $1}')" != "$FTFONT_TTF_SHA256" ]]; then
        [[ -f "$zip" ]] \
            || { echo "==> freetype: $zip is absent -- run 'tools/forage.sh cache.ftfont'" >&2; exit 1; }
        have="$(shasum -a 256 "$zip" | awk '{print $1}')"
        [[ "$have" == "$FTFONT_SHA256" ]] \
            || { echo "==> freetype: $FTFONT_ZIP sha256 mismatch (got $have, want $FTFONT_SHA256)" >&2; exit 1; }
        unzip -p "$zip" "As I Lay Dying.ttf" > "$ttf.tmp" \
            || { echo "==> freetype: $FTFONT_ZIP holds no 'As I Lay Dying.ttf'" >&2; exit 1; }
        have="$(shasum -a 256 "$ttf.tmp" | awk '{print $1}')"
        [[ "$have" == "$FTFONT_TTF_SHA256" ]] \
            || { echo "==> freetype: the font in $FTFONT_ZIP has sha256 $have, not $FTFONT_TTF_SHA256" >&2; exit 1; }
        mv "$ttf.tmp" "$ttf"
    fi
}

# fontconfig, against the FreeType the browser links and libxml2
# (dec-2026-10-14-b3-fontconfig-port). It compiles in its config, cache and
# template directories from its prefix, so it is built for /usr on the device
# (meson then puts sysconfdir at /etc) and installed under the stage. The
# layout is upstream's (dec-2026-10-21-fontconfig-layout-dejavu): /etc/fonts,
# /usr/share/fontconfig/conf.avail, /usr/share/xml/fontconfig. Its one font
# directory is /lib/font, and none of this host's X11 directories is probed.
# The system cache directory it installs (/var/cache/fontconfig) is never
# staged, so it caches in the user's own directory
# (dec-2026-10-21-no-system-font-cache). NLS, iconv and the docs are off;
# gperf and python3 run on the host. cache-build would run the cross-built
# fc-cache at install.
build_fontconfig() {
    build_freetype
    build_libxml2
    meson_lib fontconfig "$FC_TARBALL" "$FC_SHA256" "fontconfig-$FC_VER" \
        --pc "$BUILD_DIR/pouch/freetype/stage/lib/pkgconfig" \
        --pc "$BUILD_DIR/pouch/harfbuzz/stage/lib/pkgconfig" \
        --pc "$BUILD_DIR/pouch/libpng/stage/lib/pkgconfig" \
        --pc "$BUILD_DIR/pouch/libxml2/stage/lib/pkgconfig" \
        --prefix /usr \
        -Dxml-backend=libxml2 -Dnls=disabled -Ddoc=disabled -Diconv=disabled \
        -Dtests=enabled -Dtests-external-fonts=disabled -Dtests-bwrap=disabled \
        -Dcache-build=disabled -Dtools=enabled -Dfontations=disabled \
        -Ddefault-fonts-dirs=/lib/font -Dadditional-fonts-dirs=no
}

# SQLite, for WebKit (dec-2026-10-14-b3-sqlite-9p-locks), by upstream's own
# configure and Makefile: it has neither CMake nor meson. One source tree,
# unpatched, and two build directories, because the library and its tests want
# opposite locking modes:
#   lib    what the browser links, installed into the stage: EXCLUSIVE by
#          default, no extension loading.
#   build  upstream's test programs with upstream's default, NORMAL. mptester
#          is several processes on one database, which EXCLUSIVE would answer
#          SQLITE_BUSY, and speedtest1 opens a second connection.
# Neither maps a file (Pouch has no MAP_SHARED, and 3.55.0's default is to map).
# The port's own test is linked against each (modes-exclusive, modes-normal).
# The generated sqlite3.c is the same for both, so it is made once.
build_sqlite() {
    build_zlib
    local name=sqlite top="sqlite-src-$SQLITE_VNUM"
    local sysroot="$BUILD_DIR/sysroot"
    local base="$BUILD_DIR/pouch/$name"
    local src="$base/src/$top" stage="$base/stage"
    local file="$BUILD_DIR/cache/$SQLITE_ZIP"
    local cc="$REPO_ROOT/tools/pouch-clang"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local modes="$REPO_ROOT/usr/ports/sqlite/tests/sqlite-modes.c"
    local jobs; jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"

    [[ -x "$fork/build/bin/clang" ]] \
        || { echo "==> $name: fork clang not found at $fork/build/bin/clang (build the LLVM fork)" >&2; exit 1; }
    [[ -f "$file" ]] \
        || { echo "==> $name: $file is absent -- run 'tools/forage.sh cache.$name'" >&2; exit 1; }
    local have; have="$(shasum -a 256 "$file" | awk '{print $1}')"
    [[ "$have" == "$SQLITE_SHA256" ]] \
        || { echo "==> $name: $SQLITE_ZIP sha256 mismatch (got $have, want $SQLITE_SHA256)" >&2; exit 1; }

    local -a common=( --build="$(build_machine)" --host=aarch64-unknown-linux-musl --disable-tcl --disable-readline --disable-shared --disable-rpath )
    local test_opts="-DSQLITE_MAX_MMAP_SIZE=0"
    local lib_opts="-DSQLITE_DEFAULT_LOCKING_MODE=1 -DSQLITE_MAX_MMAP_SIZE=0"
    local cflags="-O2 -fPIC" ldflags="-static"
    # Every input by content: the pin, the port's test, the compiler wrapper,
    # and the archives linked.
    local in_sums; in_sums="$(shasum -a 256 "$modes" "$cc" "$sysroot/lib/libc.a" "$sysroot/lib/libz.a" | awk '{print $1}' | tr '\n' ' ')"
    local recipe; recipe="$(recipe_sum build_sqlite)" || exit 1
    local want_stamp="$SQLITE_SHA256 | $in_sums$recipe | ${common[*]} | $cflags | $ldflags | build $test_opts | lib --disable-load-extension $lib_opts"
    local stamp="$stage/.thylacine-config"
    if [[ -f "$stamp" && "$(cat "$stamp")" == "$want_stamp" && ! "$fork/build/bin/clang" -nt "$stamp" ]]; then
        ledger "$name: REUSED (cached + up-to-date)"
        return 0
    fi

    echo "==> building $name $SQLITE_VER (static, with upstream's test programs, -j$jobs)"
    rm -rf "$base"; mkdir -p "$base/src" "$base/build" "$base/lib"
    unzip -q "$file" -d "$base/src" \
        || { echo "==> $name: $SQLITE_ZIP does not unpack" >&2; exit 1; }
    [[ -f "$src/main.mk" && -f "$src/configure" ]] \
        || { echo "==> $name: unexpected zip layout (no $top/main.mk)" >&2; exit 1; }

    # autosetup looks for <host>-ar and falls back to the host's own, which
    # writes no index for ELF members: AR names LLVM's.
    local d; local -a more
    for d in build lib; do
        more=(); [[ "$d" == lib ]] && more=( --disable-load-extension --prefix="$stage" )
        ( cd "$base/$d" && env CC="$cc" CC_FOR_BUILD=cc AR="$LLVM_PREFIX/bin/llvm-ar" \
            CFLAGS="$cflags" LDFLAGS="$ldflags" \
            "$src/configure" "${common[@]}" ${more[@]+"${more[@]}"} ) > "$base/$d-configure.log" 2>&1 \
            || { echo "==> $name: configure ($d) failed -- see $base/$d-configure.log" >&2; tail -20 "$base/$d-configure.log" >&2; exit 1; }
    done
    make -C "$base/build" -j"$jobs" sqlite3.c sqlite3.h > "$base/generate.log" 2>&1 \
        || { echo "==> $name: sqlite3.c was not generated -- see $base/generate.log" >&2; tail -20 "$base/generate.log" >&2; exit 1; }
    make -C "$base/build" -j"$jobs" OPTIONS="$test_opts" libsqlite3.a fuzzcheck sessionfuzz mptester speedtest1 \
        > "$base/build.log" 2>&1 \
        || { echo "==> $name: the test programs did not build -- see $base/build.log" >&2; tail -30 "$base/build.log" >&2; exit 1; }
    make -C "$base/lib" -j"$jobs" OPTIONS="$lib_opts" install-lib install-headers install-pc \
        > "$base/lib.log" 2>&1 \
        || { echo "==> $name: the library did not build -- see $base/lib.log" >&2; tail -30 "$base/lib.log" >&2; exit 1; }
    [[ -f "$stage/lib/libsqlite3.a" && -f "$stage/include/sqlite3.h" && -f "$stage/lib/pkgconfig/sqlite3.pc" ]] \
        || { echo "==> $name: the install left no library, header or .pc under $stage" >&2; exit 1; }
    require_pic "$name" "$stage/lib/libsqlite3.a"
    cmp -s "$base/build/sqlite3.c" "$base/lib/sqlite3.c" \
        || { echo "==> $name: the two build directories generated different sqlite3.c" >&2; exit 1; }
    local m from
    for m in exclusive normal; do
        from="$base/build"; [[ "$m" == exclusive ]] && from="$base/lib"
        "$cc" $cflags $ldflags -I"$from" -o "$base/build/modes-$m" "$modes" "$from/libsqlite3.a" -lm \
            > "$base/modes-$m.log" 2>&1 \
            || { echo "==> $name: modes-$m did not link -- see $base/modes-$m.log" >&2; tail -20 "$base/modes-$m.log" >&2; exit 1; }
    done
    printf '%s' "$want_stamp" > "$stamp"
    ledger "$name $SQLITE_VER: BUILT (static, $(du -sh "$stage/lib" | cut -f1) of libs at $stage)"
}

# OpenSSL, for WebKit's curl (dec-2026-10-14-b3-port-policy), by upstream's own
# Configure and Makefile. The port's patches are for what upstream does only on
# the systems it knows: read the CPU's features from getauxval, and take the
# seed from getrandom. Both are checked in the archive, where a build that lost
# one would still work on this machine. The device paths are compiled in
# (/etc/ssl, /usr/lib), so it installs under the stage with DESTDIR. The test
# programs become one (tools/openssl-onebin.py).
build_openssl() {
    if sysroot_is_stale; then build_sysroot; fi
    local name=openssl top="openssl-$OPENSSL_VER"
    local sysroot="$BUILD_DIR/sysroot"
    local base="$BUILD_DIR/pouch/$name"
    local src="$base/src/$top" stage="$base/stage"
    local file="$BUILD_DIR/cache/$OPENSSL_TARBALL"
    local cc="$REPO_ROOT/tools/pouch-clang"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local rec="$REPO_ROOT/usr/ports/openssl/tests" onebin="$REPO_ROOT/tools/openssl-onebin.py"
    local jobs; jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
    local -a patches=( "$REPO_ROOT/usr/ports/$name/patches"/*.patch )

    [[ -x "$fork/build/bin/clang" ]] \
        || { echo "==> $name: fork clang not found at $fork/build/bin/clang (build the LLVM fork)" >&2; exit 1; }
    [[ -f "$file" ]] \
        || { echo "==> $name: $file is absent -- run 'tools/forage.sh cache.$name'" >&2; exit 1; }
    local have; have="$(shasum -a 256 "$file" | awk '{print $1}')"
    [[ "$have" == "$OPENSSL_SHA256" ]] \
        || { echo "==> $name: $OPENSSL_TARBALL sha256 mismatch (got $have, want $OPENSSL_SHA256)" >&2; exit 1; }

    # Every input by content: the pin, the patches, the recording (it names the
    # programs to link), the linking tool, the compiler wrapper, and libc.
    local in_sums; in_sums="$(shasum -a 256 "${patches[@]}" "$rec/recording.json" "$onebin" "$cc" "$sysroot/lib/libc.a" | awk '{print $1}' | tr '\n' ' ')"
    local recipe; recipe="$(recipe_sum build_openssl)" || exit 1
    local want_stamp="$OPENSSL_SHA256 | $in_sums$recipe | ${OPENSSL_OPTIONS[*]} ${OPENSSL_DEFINES[*]}"
    local stamp="$stage/.thylacine-config"
    if [[ -f "$stamp" && "$(cat "$stamp")" == "$want_stamp" && ! "$fork/build/bin/clang" -nt "$stamp" ]]; then
        ledger "$name: REUSED (cached + up-to-date)"
        return 0
    fi

    echo "==> building $name $OPENSSL_VER (static, with upstream's test programs, -j$jobs)"
    rm -rf "$base"; mkdir -p "$base/src" "$base/build"
    tar -xf "$file" -C "$base/src"
    [[ -f "$src/Configure" ]] \
        || { echo "==> $name: unexpected tarball layout (no $top/Configure)" >&2; exit 1; }
    local p
    for p in "${patches[@]}"; do
        apply_patch_exact "$src" "$p" "$name"
    done
    # No LDFLAGS=-static here: Configure answers it by leaving out threads and
    # -fPIC, that is by a library without locks.
    ( cd "$base/build" && env -u LDFLAGS CC="$cc" AR="$LLVM_PREFIX/bin/llvm-ar" RANLIB="$LLVM_PREFIX/bin/llvm-ranlib" \
        perl "../src/$top/Configure" "${OPENSSL_OPTIONS[@]}" "${OPENSSL_DEFINES[@]}" --prefix=/usr --openssldir=/etc/ssl --libdir=lib ) \
        > "$base/configure.log" 2>&1 \
        || { echo "==> $name: Configure failed -- see $base/configure.log" >&2; tail -20 "$base/configure.log" >&2; exit 1; }
    make -C "$base/build" -j"$jobs" build_libs > "$base/build.log" 2>&1 \
        || { echo "==> $name: the libraries did not build -- see $base/build.log" >&2; tail -30 "$base/build.log" >&2; exit 1; }
    make -C "$base/build" install_dev DESTDIR="$stage" > "$base/install.log" 2>&1 \
        || { echo "==> $name: install failed -- see $base/install.log" >&2; tail -20 "$base/install.log" >&2; exit 1; }
    local lib="$stage/usr/lib" fn
    [[ -f "$lib/libcrypto.a" && -f "$lib/libssl.a" && -f "$stage/usr/include/openssl/ssl.h" ]] \
        || { echo "==> $name: the install left no libraries or headers under $stage/usr" >&2; exit 1; }
    grep -Eq '^# *define OPENSSL_THREADS$' "$stage/usr/include/openssl/configuration.h" \
        || { echo "==> $name: configured without threads: its locks would do nothing" >&2; exit 1; }
    require_pic "$name" "$lib/libcrypto.a" "$lib/libssl.a"
    "$LLVM_PREFIX/bin/llvm-nm" "$lib/libcrypto.a" "$lib/libssl.a" > "$base/symbols" 2>/dev/null
    for fn in getauxval getrandom pipe2; do
        grep -Eq "^ +U $fn\$" "$base/symbols" \
            || { echo "==> $name: the libraries do not call $fn: a patch of the port has no effect" >&2; exit 1; }
    done
    if grep -Eq "^ +U (send|recv)m?msg\$" "$base/symbols"; then
        echo "==> $name: the libraries call sendmsg or a relative of it, which Pouch answers ENOSYS" >&2; exit 1
    fi
    "$onebin" --build "$base/build" --recording "$rec" --cc "$cc" --lld "$LLD_PREFIX/bin/ld.lld" \
        --objcopy "$LLVM_PREFIX/bin/llvm-objcopy" --jobs "$jobs" --log "$base/tests.log" \
        || { echo "==> $name: the test programs did not link -- see $base/tests.log" >&2; exit 1; }
    printf '%s' "$want_stamp" > "$stamp"
    ledger "$name $OPENSSL_VER: BUILT (static, $(du -sh "$lib" | cut -f1) of libs at $lib)"
}

# What build_libpsl and build_curl ask before they start: the fork's compiler
# and the pinned tarball. need_source <name> <tarball> <sha256>
need_source() {
    local name="$1" file="$BUILD_DIR/cache/$2" fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    [[ -x "$fork/build/bin/clang" ]] \
        || { echo "==> $name: fork clang not found at $fork/build/bin/clang (build the LLVM fork)" >&2; exit 1; }
    [[ -f "$file" ]] \
        || { echo "==> $name: $file is absent -- run 'tools/forage.sh cache.$name'" >&2; exit 1; }
    local have; have="$(shasum -a 256 "$file" | awk '{print $1}')"
    [[ "$have" == "$3" ]] \
        || { echo "==> $name: $2 sha256 mismatch (got $have, want $3)" >&2; exit 1; }
}

# The recipes NAMED, the compiler and the sysroot's headers, for the stamp of a library's stage:
# with another of these the same source gives another library. The headers as build_sysroot summed
# them, not as they lie there now: a port that installs its own beside them later (zlib) would have
# every library that was built before it built again. Who links libz.a has its bytes in the stamp.
recipe_sum() {
    { recipe_text "$@" && fork_compiler_sum && grep -s . "$BUILD_DIR/sysroot/.headers"; } | shasum -a 256 | cut -c1-64 \
        || { echo "==> what $* works with could not be read" >&2; return 1; }
}

# The same for a recipe that has a C++ compiler: the C++ runtime's headers are an input then.
recipe_sum_cxx() {
    local sum; sum="$(recipe_sum "$@")" || return 1
    { echo "$sum" && grep -s . "$BUILD_DIR/sysroot/.libcxx-made-of"; } | shasum -a 256 | cut -c1-64 \
        || { echo "==> $*: no C++ runtime in $BUILD_DIR/sysroot" >&2; return 1; }
}

# libpsl, for curl's cookies and WebKit's: the public suffix list compiled in.
# Its own list, not the system's: --disable-runtime needs no IDN library, and
# WebKit hands it names in ASCII. Configured by a relative path, which is the
# one its tests hold for their data.
build_libpsl() {
    if sysroot_is_stale; then build_sysroot; fi
    local name=libpsl top="libpsl-$PSL_VER"
    local sysroot="$BUILD_DIR/sysroot"
    local base="$BUILD_DIR/pouch/$name"
    local src="$base/src/$top" stage="$base/stage"
    local cc="$REPO_ROOT/tools/pouch-clang"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local jobs; jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
    need_source "$name" "$PSL_TARBALL" "$PSL_SHA256"

    local -a options=( --disable-shared --enable-static --with-pic --disable-runtime --enable-builtin )
    local in_sums; in_sums="$(shasum -a 256 "$cc" "$sysroot/lib/libc.a" | awk '{print $1}' | tr '\n' ' ')"
    options+=( --build="$(build_machine)" --host=aarch64-linux-musl --prefix=/usr CC="$cc" CFLAGS="-O2 -fPIC"
        AR="$LLVM_PREFIX/bin/llvm-ar" RANLIB="$LLVM_PREFIX/bin/llvm-ranlib" )
    local recipe; recipe="$(recipe_sum build_libpsl)" || exit 1
    local want_stamp="$PSL_SHA256 | $in_sums$recipe | ${options[*]}"
    local stamp="$stage/.thylacine-config"
    if [[ -f "$stamp" && "$(cat "$stamp")" == "$want_stamp" && ! "$fork/build/bin/clang" -nt "$stamp" ]]; then
        ledger "$name: REUSED (cached + up-to-date)"
        return 0
    fi

    echo "==> building $name $PSL_VER (static, with upstream's test programs, -j$jobs)"
    rm -rf "$base"; mkdir -p "$base/src" "$base/build"
    # tar and not a copy of a tree: files newer than what was made from them
    # would have make call autoconf.
    tar -xf "$BUILD_DIR/cache/$PSL_TARBALL" -C "$base/src"
    [[ -f "$src/configure" && -f "$src/list/public_suffix_list.dat" ]] \
        || { echo "==> $name: unexpected tarball layout (no $top/list)" >&2; exit 1; }
    ( cd "$base/build" && env -u LDFLAGS "../src/$top/configure" "${options[@]}" ) \
        > "$base/configure.log" 2>&1 \
        || { echo "==> $name: configure failed -- see $base/configure.log" >&2; tail -20 "$base/configure.log" >&2; exit 1; }
    make -C "$base/build" -j"$jobs" > "$base/build.log" 2>&1 \
        || { echo "==> $name: the library did not build -- see $base/build.log" >&2; tail -30 "$base/build.log" >&2; exit 1; }
    make -C "$base/build" install DESTDIR="$stage" > "$base/install.log" 2>&1 \
        || { echo "==> $name: install failed -- see $base/install.log" >&2; tail -20 "$base/install.log" >&2; exit 1; }
    # With no test named, `check` builds the programs and runs none.
    make -C "$base/build/tests" -j"$jobs" check TESTS= > "$base/tests.log" 2>&1 \
        || { echo "==> $name: the test programs did not build -- see $base/tests.log" >&2; tail -20 "$base/tests.log" >&2; exit 1; }
    [[ -f "$stage/usr/lib/libpsl.a" && -f "$stage/usr/include/libpsl.h" ]] \
        || { echo "==> $name: the install left no library or header under $stage/usr" >&2; exit 1; }
    require_pic "$name" "$stage/usr/lib/libpsl.a"
    printf '%s' "$want_stamp" > "$stamp"
    ledger "$name $PSL_VER: BUILT (static, $(du -sh "$stage/usr/lib" | cut -f1) of libs at $stage/usr/lib)"
}

# curl, for WebKit's network process, by upstream's configure and Makefile: the
# library, the tool, and the three programs of upstream's suite that are
# compiled tests (tools/curl-testlist.py). Pouch has no eventfd2, and curl would
# wake its poll loop with it; without it curl takes a pipe. Nor has it accept4.
# Both are looked for in the archive, where a configure that
# found one again would still build.
build_curl() {
    build_zlib
    build_libpsl
    build_openssl
    local name=curl top="curl-$CURL_VER"
    local sysroot="$BUILD_DIR/sysroot"
    local base="$BUILD_DIR/pouch/$name"
    local src="$base/src/$top" stage="$base/stage"
    local psl="$BUILD_DIR/pouch/libpsl/stage/usr" ssl="$BUILD_DIR/pouch/openssl/stage/usr"
    local cc="$REPO_ROOT/tools/pouch-clang"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local jobs; jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"
    local own="$REPO_ROOT/usr/ports/curl/tests/curl-embed.c"
    need_source "$name" "$CURL_TARBALL" "$CURL_SHA256"

    local in_sums; in_sums="$(shasum -a 256 "$cc" "$own" "$sysroot/lib/libc.a" "$sysroot/lib/libz.a" "$psl/lib/libpsl.a" \
        "$ssl/lib/libssl.a" "$ssl/lib/libcrypto.a" | awk '{print $1}' | tr '\n' ' ')"
    # PKG_CONFIG=false: the build host's would name the build host's libraries.
    local -a found=( PKG_CONFIG=false ac_cv_func_eventfd=no ac_cv_func_accept4=no )
    local -a options=( --build="$(build_machine)" --host=aarch64-linux-musl --prefix=/usr "${CURL_OPTIONS[@]}"
        --with-openssl="$ssl" --with-zlib="$sysroot" --with-libpsl="$psl" CC="$cc" CFLAGS="-O2 -fPIC"
        AR="$LLVM_PREFIX/bin/llvm-ar" RANLIB="$LLVM_PREFIX/bin/llvm-ranlib" )
    local recipe; recipe="$(recipe_sum build_curl)" || exit 1
    local want_stamp="$CURL_SHA256 | $in_sums$recipe | ${found[*]} ${options[*]}"
    local stamp="$stage/.thylacine-config"
    if [[ -f "$stamp" && "$(cat "$stamp")" == "$want_stamp" && ! "$fork/build/bin/clang" -nt "$stamp" ]]; then
        ledger "$name: REUSED (cached + up-to-date)"
        return 0
    fi

    echo "==> building $name $CURL_VER (static, with upstream's compiled tests, -j$jobs)"
    rm -rf "$base"; mkdir -p "$base/src" "$base/build"
    tar -xf "$BUILD_DIR/cache/$CURL_TARBALL" -C "$base/src"
    [[ -f "$src/configure" && -f "$src/tests/data/test1" ]] \
        || { echo "==> $name: unexpected tarball layout (no $top/tests/data)" >&2; exit 1; }
    ( cd "$base/build" && env -u LDFLAGS "${found[@]}" "../src/$top/configure" "${options[@]}" ) \
        > "$base/configure.log" 2>&1 \
        || { echo "==> $name: configure failed -- see $base/configure.log" >&2; tail -20 "$base/configure.log" >&2; exit 1; }
    # What a configure that did not find something leaves out without a word.
    local has="$base/has" f
    "$base/build/curl-config" --protocols | tr '\n' ' ' > "$has"
    [[ "$(cat "$has")" == "FILE HTTP HTTPS " ]] \
        || { echo "==> $name: its protocols are not file, http and https: $(cat "$has")" >&2; exit 1; }
    "$base/build/curl-config" --features | tr '\n' ' ' > "$has"
    for f in AsynchDNS HSTS Largefile PSL SSL alt-svc libz threadsafe; do
        [[ " $(cat "$has")" == *" $f "* ]] \
            || { echo "==> $name: configured without $f: $(cat "$has")" >&2; exit 1; }
    done
    make -C "$base/build" -j"$jobs" > "$base/build.log" 2>&1 \
        || { echo "==> $name: did not build -- see $base/build.log" >&2; tail -30 "$base/build.log" >&2; exit 1; }
    make -C "$base/build" install DESTDIR="$stage" > "$base/install.log" 2>&1 \
        || { echo "==> $name: install failed -- see $base/install.log" >&2; tail -20 "$base/install.log" >&2; exit 1; }
    [[ -f "$stage/usr/lib/libcurl.a" && -f "$stage/usr/include/curl/curl.h" && -x "$stage/usr/bin/curl" ]] \
        || { echo "==> $name: the install left no library, header or tool under $stage/usr" >&2; exit 1; }
    require_pic "$name" "$stage/usr/lib/libcurl.a"
    "$LLVM_PREFIX/bin/llvm-nm" "$stage/usr/lib/libcurl.a" > "$base/symbols" 2>/dev/null
    grep -Eq '^ +U pipe2?$' "$base/symbols" \
        || { echo "==> $name: the library makes no pipe: how does it wake its poll loop?" >&2; exit 1; }
    if grep -E '^ +U (eventfd|accept4|socketpair|(send|recv)m?msg|pthread_cancel)$' "$base/symbols" >&2; then
        echo "==> $name: the library calls what Pouch does not answer (above)" >&2; exit 1
    fi
    # One at a time: each writes a source file of its own first.
    for f in unit:units tunit:tunits libtest:libtests certs:; do
        make -C "$base/build/tests/${f%%:*}" -j"$jobs" ${f#*:} >> "$base/tests.log" 2>&1 \
            || { echo "==> $name: tests/${f%%:*} did not build -- see $base/tests.log" >&2; tail -20 "$base/tests.log" >&2; exit 1; }
    done
    "$cc" -O2 -Wall -Wextra -Werror -I"$stage/usr/include" -I"$ssl/include" -o "$base/build/curl-embed" "$own" \
        "$stage/usr/lib/libcurl.a" "$psl/lib/libpsl.a" "$ssl/lib/libssl.a" "$ssl/lib/libcrypto.a" "$sysroot/lib/libz.a" \
        > "$base/own.log" 2>&1 \
        || { echo "==> $name: curl-embed did not build -- see $base/own.log" >&2; tail -20 "$base/own.log" >&2; exit 1; }
    printf '%s' "$want_stamp" > "$stamp"
    ledger "$name $CURL_VER: BUILT (static, $(du -sh "$stage/usr/lib" | cut -f1) of libs at $stage/usr/lib)"
}

build_lib_tests() {
    # Boosty B-3 (dec-2026-10-14-b3-test-bar): each browser library's compiled
    # upstream test programs, cross-built against the same static archives the
    # browser links, staged with the data they read for the pool's /var
    # (tools/interactive/ls-libs.exp runs them). Under build/pouch/ ON PURPOSE:
    # a sysroot rebuild wipes it, as it must every binary linked to the old libc.
    # Each half stages its own part of the stage and leaves the other's alone.
    lib_tests_icu
    lib_tests_muster
}

lib_tests_icu() {
    # ICU (B-3c): cintltst and intltest. QNX_TARGET=1 is upstream's switch for
    # a target whose tree is not the build host's: it compiles the data root in
    # as /var/icu_tests (source and build trees merged there), with no patch.
    # iotest needs icuio, which this ICU is built without.
    build_icu
    local base="$BUILD_DIR/pouch/icu"
    local src="$base/src/icu/source" cross="$base/cross"
    # build_icu skips, announced, without the LLVM fork; the chunk asked for
    # these tests by name, so that is an error here.
    [[ -f "$base/stage/lib/libicuuc.a" ]] \
        || { echo "==> lib tests: ICU is not built (see above) -- CHUNK_LIBTESTS needs it" >&2; exit 1; }
    local out="$BUILD_DIR/pouch/lib-tests"
    local stage="$out/stage"
    local icu_root="$stage/var/icu_tests"
    local jobs; jobs="$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)"

    if [[ -x "$icu_root/bin/intltest" && -x "$icu_root/bin/cintltst" \
          && ! "$base/stage/lib/libicuuc.a" -nt "$icu_root/bin/intltest" ]]; then
        ledger "lib tests: REUSED (ICU's tests newer than its archives)"
        return 0
    fi
    echo "==> building the library tests (ICU $ICU_VER: testdata, cintltst, intltest)"
    rm -rf "$stage/var/icu_tests" "$stage/var/testdata"; mkdir -p "$icu_root/bin" "$icu_root/test" "$icu_root/data/out" "$stage/var/testdata"
    local t
    for t in test/testdata test/cintltst test/intltest; do
        make -C "$cross/$t" -j"$jobs" QNX_TARGET=1 > "$out/${t//\//-}.log" 2>&1 \
            || { echo "==> lib tests: ICU $t failed -- see $out/${t//\//-}.log" >&2; exit 1; }
    done
    # Stripped into the pool (the unstripped pair stays in $cross for addr2line).
    for t in cintltst intltest; do
        "$LLVM_PREFIX/bin/llvm-strip" -o "$icu_root/bin/$t" "$cross/test/$t/$t" \
            || { echo "==> lib tests: llvm-strip $t failed" >&2; exit 1; }
    done
    # The source test data, with the build's out/ (the testdata package) merged in.
    cp -R "$src/test/testdata" "$icu_root/test/testdata"
    cp -R "$cross/test/testdata/out" "$icu_root/test/testdata/out"
    # The Unicode data files and StringPrep profiles the tests parse; the rest of
    # source/data is the prebuilt archive the build already consumed.
    cp -R "$src/data/unidata" "$src/data/sprep" "$icu_root/data/"
    # The unpacked common data (ICU_DATA for cintltst's by-path opens).
    cp -R "$cross/data/out/build" "$icu_root/data/out/build"
    cp -R "$src/../testdata/message2" "$stage/var/testdata/message2"
    echo "    lib tests: $(du -sh "$stage" | cut -f1) staged at $stage"
    ledger "lib tests: BUILT (ICU cintltst + intltest + data)"
}

# --- build_lib_tests, muster half (B-3d codecs, B-3e libxml2). Called after
# the ICU half, which must neither return early past it nor rm -rf the whole
# stage. Writes `writable`, the device directories the tests write into, which
# the runner layers a directory of its own over (ls-libs.exp). ---
lib_tests_muster() {
    build_libwebp           # libpng and libjpeg-turbo first
    build_libxml2
    build_fontconfig        # FreeType, HarfBuzz and FreeType's first pass first
    build_sqlite
    build_curl              # libpsl and OpenSSL first
    local meson; meson="$(meson_tool)" || exit 1
    local out="$BUILD_DIR/pouch/lib-tests"
    local stage="$out/stage"
    local lt="$stage/var/lib_tests"
    local muster="$USR_RS_BUILD/$USR_RS_TARGET/release/muster"
    [[ -x "$muster" ]] \
        || { echo "==> lib tests: $muster is not built (the Rust workspace; rustup target $USR_RS_TARGET)" >&2; exit 1; }
    rm -rf "$lt"; mkdir -p "$lt/bin"
    "$LLVM_PREFIX/bin/llvm-strip" -o "$lt/bin/muster" "$muster" \
        || { echo "==> lib tests: llvm-strip muster failed" >&2; exit 1; }
    # The manifest tool decides which tests the device cannot run: its rule is
    # checked before it is trusted.
    python3 "$REPO_ROOT/tools/test-libtests-manifest.py" > /dev/null \
        || { echo "==> lib tests: tools/test-libtests-manifest.py failed" >&2; exit 1; }
    LLVM_PREFIX="$LLVM_PREFIX" LLD_PREFIX="$LLD_PREFIX" python3 "$REPO_ROOT/tools/test-check-pic-archives.py" > /dev/null \
        || { echo "==> lib tests: tools/test-check-pic-archives.py failed" >&2; exit 1; }
    python3 "$REPO_ROOT/tools/test-sqlite-testlist.py" > /dev/null \
        || { echo "==> lib tests: tools/test-sqlite-testlist.py failed" >&2; exit 1; }
    python3 "$REPO_ROOT/tools/test-openssl-testlist.py" > /dev/null \
        || { echo "==> lib tests: tools/test-openssl-testlist.py failed" >&2; exit 1; }
    python3 "$REPO_ROOT/tools/test-curl-testlist.py" > /dev/null \
        || { echo "==> lib tests: tools/test-curl-testlist.py failed" >&2; exit 1; }
    python3 "$REPO_ROOT/tools/test-check-libtests-writes.py" > /dev/null \
        || { echo "==> lib tests: tools/test-check-libtests-writes.py failed" >&2; exit 1; }
    local lib lbase top dev json kind host devp d
    local -a extra skips
    : > "$out/writable"
    for lib in libpng libjpeg-turbo libwebp libxml2 freetype harfbuzz fontconfig sqlite openssl libpsl curl; do
        lbase="$BUILD_DIR/pouch/$lib"
        top="$(basename "$(find "$lbase/src" -mindepth 1 -maxdepth 1 -type d)")"
        dev="/var/lib_tests/$lib"
        json="$out/$lib.ctest.json"
        extra=()
        case "$lib" in
            libpng)   extra=( --png-template "$lbase/src/$top/scripts/cmake/test.cmake.in" ) ;;
        esac
        # HarfBuzz's Python tests check its source tree and NEWS on the build
        # host; dec-2026-10-14-b3-test-bar skips them by name. (A cross build
        # registers no check-symbols, check-static-inits or check-libstdc++:
        # src/meson.build wants the build host's own tools for those.)
        skips=()
        [[ "$lib" == harfbuzz ]] && skips=( --skip check-c-linkage-decls --skip check-externs
            --skip check-header-guards --skip check-includes --skip check-release-notes )
        if [[ "$lib" == freetype || "$lib" == harfbuzz || "$lib" == fontconfig ]]; then
            # What `meson test` builds before it runs (mtest.py rebuild_deps):
            # a target only a test depends on -- issue-1441's two fonts -- is
            # outside `all`, which is all meson_lib builds.
            ninja -C "$lbase/build" meson-test-prereq > "$out/$lib.prereq.log" 2>&1 \
                || { echo "==> lib tests: $lib's test prerequisites did not build -- see $out/$lib.prereq.log" >&2; tail -20 "$out/$lib.prereq.log" >&2; exit 1; }
            json="$out/$lib.meson.json"
            python3 "$meson" introspect --tests "$lbase/build" > "$json" \
                || { echo "==> lib tests: meson could not list $lib's tests" >&2; exit 1; }
            # fontconfig registers its pytest suite only on a build host that
            # has pytest (test/meson.build); dec-2026-10-14-b3-test-bar skips it.
            if [[ "$lib" == fontconfig ]] && python3 -c 'import json, sys; sys.exit(0 if any(t["name"] == "pytest" for t in json.load(open(sys.argv[1]))) else 1)' "$json"; then
                skips+=( --skip pytest )
            fi
            # test-d1f48f11 builds its fixture with symlink(), which this
            # system does not provide; its subject runs on every config load
            # through /etc/fonts/conf.d's links (ls-libs.exp checks them).
            [[ "$lib" == fontconfig ]] && skips+=( --not-run "test_d1f48f11=its fixture needs symlink(), which is ENOSYS (dec-2026-10-20-native-lstat-readlink); listed as not run by dec-2026-10-21-d1f48f11-not-run" )
            extra=( --meson "$json" --meson-build "$lbase/build" --meson-source "$lbase/src/$top" )
        elif [[ "$lib" == libwebp || "$lib" == libpsl ]]; then
            sed -e "s|@BUILD@|$lbase/build|g" -e "s|@SRC@|$lbase/src/$top|g" \
                "$REPO_ROOT/tools/libtests-${lib#lib}.json" > "$json"
        elif [[ "$lib" == sqlite ]]; then
            python3 "$REPO_ROOT/tools/sqlite-testlist.py" --src "$lbase/src/$top" \
                --build "$lbase/build" --out "$json" > "$out/$lib.list.log" 2>&1 \
                || { cat "$out/$lib.list.log" >&2; echo "==> lib tests: $lib's recipes could not be read" >&2; exit 1; }
            # A database in WAL mode that several processes open needs the -shm
            # file mapped shared by all of them.
            for d in crash01 multiwrite01; do
                skips+=( --not-run "mptest-$d-wal=several processes in WAL mode need a shared mapping of the -shm file, which this system has not (dec-2026-10-14-b3-sqlite-9p-locks)" )
            done
        elif [[ "$lib" == openssl ]]; then
            json="$out/$lib.steps.json"
            python3 "$REPO_ROOT/tools/openssl-testlist.py" steps --recording "$REPO_ROOT/usr/ports/openssl/tests" \
                --src "$lbase/src/$top" --build "$lbase/build" --pin "$OPENSSL_VER:$OPENSSL_SHA256" \
                --options "${OPENSSL_OPTIONS[*]}" --out "$json" > "$out/$lib.list.log" 2>&1 \
                || { cat "$out/$lib.list.log" >&2; echo "==> lib tests: $lib's recorded tests cannot be used" >&2; exit 1; }
            extra=( --steps "$json" --map "$REPO_ROOT/usr/ports/openssl/tests/data=$dev/data" )
        elif [[ "$lib" == curl ]]; then
            json="$out/$lib.steps.json"
            python3 "$REPO_ROOT/tools/curl-testlist.py" --src "$lbase/src/$top" --build "$lbase/build" \
                --hollow "$REPO_ROOT/usr/ports/curl/tests/hollow.txt" --device "$dev/build" --out "$json" > "$out/$lib.list.log" 2>&1 \
                || { cat "$out/$lib.list.log" >&2; echo "==> lib tests: $lib's test descriptions could not be read" >&2; exit 1; }
            extra=( --steps "$json" )
        else
            ( cd "$lbase/build" && ctest --show-only=json-v1 ) > "$json" \
                || { echo "==> lib tests: ctest could not list $lib's tests" >&2; exit 1; }
        fi
        # The build and source trees map side by side, so a path one test
        # names relative to its directory resolves the same on the device.
        [[ "${extra[0]:-}" == --meson || "${extra[0]:-}" == --steps ]] || extra=( --json "$json" ${extra[@]+"${extra[@]}"} )
        python3 "$REPO_ROOT/tools/libtests-manifest.py" --lib "$lib" \
            --map "$lbase/build=$dev/build" --map "$lbase/src=$dev/src" \
            --logs "/tmp/muster-$lib" ${extra[@]+"${extra[@]}"} ${skips[@]+"${skips[@]}"} \
            --out "$lt/$lib.manifest" --stage "$out/$lib.stage" \
            || { echo "==> lib tests: $lib's test list cannot run on the device (see above)" >&2; exit 1; }
        while read -r kind host devp; do
            mkdir -p "$stage$(dirname "$devp")"
            case "$kind" in
                exe)  "$LLVM_PREFIX/bin/llvm-strip" -o "$stage$devp" "$host" \
                          || { echo "==> lib tests: llvm-strip $host failed" >&2; exit 1; } ;;
                file) cp "$host" "$stage$devp" ;;
                link) ln -s "$host" "$stage$devp" ;;
                # A tar pipe merges: `cp -R dir existing-dir` would nest.
                tree) mkdir -p "$stage$devp"
                      ( cd "$host" && tar -cf - . ) | ( cd "$stage$devp" && tar -xf - ) \
                          || { echo "==> lib tests: $host did not stage" >&2; exit 1; } ;;
                *)    echo "==> lib tests: $out/$lib.stage: unknown kind $kind" >&2; exit 1 ;;
            esac
        done < "$out/$lib.stage"
        # The tests write their outputs into their build tree.
        mkdir -p "$stage$dev/build"
        echo "$dev/build" >> "$out/writable"
        if [[ "$lib" == libxml2 ]]; then
            # runtest, runsuite and runxmlconf walk these trees rather than
            # naming their files, and the last two write their logs at the
            # source top (not the tarball's stale runsuite.log, which the
            # logged-in user could not replace).
            # Merged by tar: the stage list already put some of these files
            # there, and `cp -R dir existing-dir` nests rather than merges.
            mkdir -p "$stage$dev/src/$top"
            for d in test result xmlconf; do
                ( cd "$lbase/src/$top" && tar -cf - "$d" ) | ( cd "$stage$dev/src/$top" && tar -xf - ) \
                    || { echo "==> lib tests: $lib's $d/ did not stage" >&2; exit 1; }
            done
            echo "$dev/src/$top" >> "$out/writable"
            # runtest names each output --out plus the input's base name with
            # nothing between them (runtest.c resultFilename), and CTest passes
            # the build tree with no trailing slash, so the outputs land beside
            # build/, as build<name>.res.
            echo "$dev" >> "$out/writable"
        fi
        if [[ "$lib" == fontconfig ]]; then
            # test-bz89617 and test-bz106632 read 4x6.pcf by a path compiled
            # in, relative to the build tree (the port's 0001), which the test
            # list does not carry.
            mkdir -p "$stage$dev/src/$top/test"
            cp "$lbase/src/$top/test/4x6.pcf" "$stage$dev/src/$top/test/4x6.pcf" \
                || { echo "==> lib tests: $lib's test/4x6.pcf did not stage" >&2; exit 1; }
        fi
        if [[ "$lib" == sqlite ]]; then
            # mptester's scripts --source others beside them, which the test
            # list does not carry.
            mkdir -p "$stage$dev/src/$top"
            ( cd "$lbase/src/$top" && tar -cf - mptest ) | ( cd "$stage$dev/src/$top" && tar -xf - ) \
                || { echo "==> lib tests: $lib's mptest/ did not stage" >&2; exit 1; }
        fi
        if [[ "$lib" == libpsl ]]; then
            # The programs hold their data's paths, relative to the build tree.
            mkdir -p "$stage$dev/src/$top"
            ( cd "$lbase/src/$top" && tar -cf - list/public_suffix_list.dat list/tests/tests.txt tests/psl.dafsa tests/psl_ascii.dafsa ) \
                | ( cd "$stage$dev/src/$top" && tar -xf - ) \
                || { echo "==> lib tests: $lib's lists did not stage" >&2; exit 1; }
        fi
        if [[ "$lib" == curl ]]; then
            # For ls-curl.exp: the tool, and the port's own program.
            for d in "$lbase/stage/usr/bin/curl" "$lbase/build/curl-embed"; do
                "$LLVM_PREFIX/bin/llvm-strip" -o "$lt/bin/$(basename "$d")" "$d" \
                    || { echo "==> lib tests: llvm-strip $d failed" >&2; exit 1; }
            done
        fi
        if [[ "$lib" == harfbuzz ]]; then
            # The thread tests read fonts and texts their source names
            # (test/threads/*.cc default_tests), run from the source top.
            for d in perf/fonts perf/texts test/subset/data/fonts; do
                mkdir -p "$stage$dev/src/$top/$d"
                ( cd "$lbase/src/$top/$d" && tar -cf - . ) | ( cd "$stage$dev/src/$top/$d" && tar -xf - ) \
                    || { echo "==> lib tests: $lib's $d/ did not stage" >&2; exit 1; }
            done
        fi
        grep -c '^test ' "$lt/$lib.manifest" > "$out/$lib.count"
    done
    python3 "$REPO_ROOT/tools/check-libtests-writes.py" --stage "$stage" --writable "$out/writable" "$lt"/*.manifest \
        || { echo "==> lib tests: a test makes something where no user may (above)" >&2; exit 1; }
    ledger "lib tests: muster lists STAGED (libpng $(cat "$out/libpng.count"), libjpeg-turbo $(cat "$out/libjpeg-turbo.count"), libwebp $(cat "$out/libwebp.count"), libxml2 $(cat "$out/libxml2.count"), freetype $(cat "$out/freetype.count"), harfbuzz $(cat "$out/harfbuzz.count"), fontconfig $(cat "$out/fontconfig.count"), sqlite $(cat "$out/sqlite.count"), openssl $(cat "$out/openssl.count"), libpsl $(cat "$out/libpsl.count"), curl $(cat "$out/curl.count") tests)"
    stage_font_runtime
}

# --- B-3g: what fontconfig reads on the device, from its install under its
# stage (prefix /usr): /etc/fonts (conf.d's relative links into conf.avail
# stay links), /usr/share/fontconfig/conf.avail, the DTD, the tools in
# /usr/bin, and /lib/font. Never var/: the system cache directory stays unmade
# (dec-2026-10-21-no-system-font-cache). /lib/font holds the vendored DejaVu
# Sans Condensed and IBM Plex Sans faces, and DejaVu Sans, Serif and Sans Mono
# from the pinned DejaVu release (dec-2026-10-21-fontconfig-layout-dejavu),
# which must be the one the vendored faces came from: they are compared first.
# Each family's licence goes beside its faces (DejaVu's is also in every
# face's name table; Plex's only by reference). Writes fonts.count and
# confd.count, which ls-libs.exp checks fc-list and fc-conflist against; each
# set is derived from its sources and the stage must match it name for name,
# so a stage that lost or gained an entry cannot agree with itself. Baked with
# the library tests and with the engine (pool_data_stage fonts). ---
stage_font_runtime() {
    local fc="$BUILD_DIR/pouch/fontconfig/stage"
    local out="$BUILD_DIR/pouch/fonts"
    local stage="$out/stage"
    local file="$BUILD_DIR/cache/$DEJAVU_TARBALL" dv="$BUILD_DIR/pouch/dejavu" have f
    local ttf="$dv/dejavu-fonts-ttf-$DEJAVU_VER/ttf"
    local -a faces=( DejaVuSans DejaVuSans-Bold DejaVuSans-Oblique DejaVuSans-BoldOblique
                     DejaVuSerif DejaVuSerif-Bold DejaVuSerif-Italic DejaVuSerif-BoldItalic
                     DejaVuSansMono DejaVuSansMono-Bold DejaVuSansMono-Oblique DejaVuSansMono-BoldOblique )
    [[ -f "$file" ]] \
        || { echo "==> fonts: $file is absent -- run 'tools/forage.sh cache.dejavu'" >&2; exit 1; }
    have="$(shasum -a 256 "$file" | awk '{print $1}')"
    [[ "$have" == "$DEJAVU_SHA256" ]] \
        || { echo "==> fonts: $DEJAVU_TARBALL sha256 mismatch (got $have, want $DEJAVU_SHA256)" >&2; exit 1; }
    rm -rf "$dv"; mkdir -p "$dv"
    tar -xjf "$file" -C "$dv" \
        || { echo "==> fonts: $DEJAVU_TARBALL did not unpack" >&2; exit 1; }
    for f in "$REPO_ROOT/third_party/dejavu-fonts/ttf"/*.ttf; do
        cmp -s "$f" "$ttf/$(basename "$f")" \
            || { echo "==> fonts: third_party/dejavu-fonts/ttf/$(basename "$f") is not DejaVu $DEJAVU_VER's" >&2; exit 1; }
    done
    for f in etc/fonts/fonts.conf usr/bin/fc-match usr/share/xml/fontconfig/fonts.dtd; do
        [[ -f "$fc/$f" ]] || { echo "==> fonts: fontconfig's install has no $f" >&2; exit 1; }
    done
    for f in dejavu-fonts ibm-plex; do
        compgen -G "$REPO_ROOT/third_party/$f/ttf/*.ttf" > /dev/null \
            || { echo "==> fonts: third_party/$f/ttf holds no face" >&2; exit 1; }
    done
    local want_faces want_confd meson
    want_faces="$( { for f in "$REPO_ROOT/third_party/dejavu-fonts/ttf"/*.ttf "$REPO_ROOT/third_party/ibm-plex/ttf"/*.ttf; do
                         basename "$f"; done; printf '%s.ttf\n' "${faces[@]}"; } | LC_ALL=C sort -u)"
    # conf.d's links as fontconfig's own build lists them: conf.d/meson.build's
    # conf_links, plus the link each of three options and a darwin host adds.
    meson="$(meson_tool)" || exit 1
    python3 "$meson" introspect --buildoptions --machines "$BUILD_DIR/pouch/fontconfig/build" > "$BUILD_DIR/pouch/fontconfig/introspect.json" \
        || { echo "==> fonts: meson introspect of fontconfig's build failed" >&2; exit 1; }
    # Not inside a $( ): bash 3.2, which macOS has, takes the quotes of such a here-document for its own.
    python3 - "$BUILD_DIR/pouch/fontconfig/src/fontconfig-$FC_VER/conf.d/meson.build" "$BUILD_DIR/pouch/fontconfig/introspect.json" \
        > "$BUILD_DIR/pouch/fontconfig/confd.want" <<'PY' || exit 1
import json, re, sys
m = re.search(r"^conf_links = \[\n(.*?)^\]", open(sys.argv[1]).read(), re.M | re.S)
if not m:
    sys.exit("==> fonts: " + sys.argv[1] + " has no conf_links list")
links = []
for line in m.group(1).split("\n"):
    entry = line.split("#", 1)[0].strip()
    if not entry:
        continue
    e = re.fullmatch(r"""(['"])([^'"]+\.conf)\1,?""", entry)
    if not e:
        sys.exit("==> fonts: conf_links holds a line this reader cannot parse: " + line.strip())
    links.append(e.group(2))
if not links:
    sys.exit("==> fonts: " + sys.argv[1] + "'s conf_links list is empty")
intro = json.load(open(sys.argv[2]))
opt = {o["name"]: o["value"] for o in intro["buildoptions"]}
if intro["machines"]["host"]["system"] == "darwin":
    links.append("05-macos.conf")
for name, fmt in (("default-hinting", "10-hinting-{}.conf"),
                  ("default-sub-pixel-rendering", "10-sub-pixel-{}.conf")):
    if opt[name] != "noinstall":
        links.append(fmt.format(opt[name]))
bitmap = {"yes": "yes-bitmaps", "no": "no-bitmaps-and-emoji",
          "no-except-emoji": "no-bitmaps-except-emoji"}
if opt["bitmap-conf"] in bitmap:
    links.append("70-" + bitmap[opt["bitmap-conf"]] + ".conf")
print("\n".join(sorted(set(links))))
PY
    want_confd="$(< "$BUILD_DIR/pouch/fontconfig/confd.want")"

    rm -rf "$stage/etc" "$stage/usr" "$stage/lib"
    mkdir -p "$stage/etc" "$stage/usr/share/xml" "$stage/usr/bin" "$stage/lib/font"
    ( cd "$fc/etc" && tar -cf - fonts ) | ( cd "$stage/etc" && tar -xf - ) \
        || { echo "==> fonts: /etc/fonts did not stage" >&2; exit 1; }
    ( cd "$fc/usr/share" && tar -cf - fontconfig ) | ( cd "$stage/usr/share" && tar -xf - ) \
        || { echo "==> fonts: /usr/share/fontconfig did not stage" >&2; exit 1; }
    ( cd "$fc/usr/share/xml" && tar -cf - fontconfig ) | ( cd "$stage/usr/share/xml" && tar -xf - ) \
        || { echo "==> fonts: /usr/share/xml/fontconfig did not stage" >&2; exit 1; }
    for f in "$fc/usr/bin"/fc-*; do
        "$LLVM_PREFIX/bin/llvm-strip" -o "$stage/usr/bin/$(basename "$f")" "$f" \
            || { echo "==> fonts: llvm-strip $f failed" >&2; exit 1; }
    done
    cp "$REPO_ROOT/third_party/dejavu-fonts/ttf"/*.ttf "$REPO_ROOT/third_party/ibm-plex/ttf"/*.ttf "$stage/lib/font/" \
        || { echo "==> fonts: the vendored faces did not stage" >&2; exit 1; }
    for f in "${faces[@]}"; do
        cp "$ttf/$f.ttf" "$stage/lib/font/" \
            || { echo "==> fonts: DejaVu $DEJAVU_VER has no ttf/$f.ttf" >&2; exit 1; }
    done
    cp "$REPO_ROOT/third_party/dejavu-fonts/LICENSE" "$stage/lib/font/DejaVu-LICENSE.txt" \
        && cp "$REPO_ROOT/third_party/ibm-plex/OFL.txt" "$stage/lib/font/IBMPlex-OFL.txt" \
        || { echo "==> fonts: the licences did not stage" >&2; exit 1; }

    # conf.d's links name conf.avail relative to /etc/fonts/conf.d, so the
    # same text resolves on the device; each one must resolve here too.
    local n=0
    for f in "$stage/etc/fonts/conf.d"/*.conf; do
        [[ -e "$f" || -L "$f" ]] || continue
        [[ -L "$f" && "$(readlink "$f")" == ../../../usr/share/fontconfig/conf.avail/* && -f "$f" ]] \
            || { echo "==> fonts: $f is not a link into /usr/share/fontconfig/conf.avail" >&2; exit 1; }
        n=$((n + 1))
    done
    [[ "$(cd "$stage/etc/fonts/conf.d" && ls | grep '\.conf$' | LC_ALL=C sort)" == "$want_confd" ]] \
        || { echo "==> fonts: /etc/fonts/conf.d is not the $(wc -l <<< "$want_confd" | tr -d ' ') links fontconfig $FC_VER's build lists" >&2; exit 1; }
    [[ "$(cd "$stage/lib/font" && ls | grep '\.ttf$' | LC_ALL=C sort)" == "$want_faces" ]] \
        || { echo "==> fonts: /lib/font is not the $(wc -l <<< "$want_faces" | tr -d ' ') faces the sources name" >&2; exit 1; }
    echo "$n" > "$out/confd.count"
    wc -l <<< "$want_faces" | tr -d ' ' > "$out/fonts.count"
    ledger "fonts: fontconfig $FC_VER's config, $(ls "$stage/usr/bin" | wc -l | tr -d ' ') tools and $(cat "$out/fonts.count") faces STAGED ($n conf.d links)"
}

build_font_runtime() {
    build_fontconfig
    stage_font_runtime
}

# The tree the pin plus the patch series builds, applied IN ORDER in a scratch
# index: the series is stacked, so a later patch may edit lines an earlier one
# added, and no patch can be asked about alone. Prints the tree id, or the first
# patch that does not apply with git's reason; returns nonzero on failure. A
# relative patch path is made absolute: `git -C` would resolve it in the checkout.
webkit_series_tree() {
    local wk="$1" pin="$2" pp tree err rc=0; shift 2
    local idx; idx="$(mktemp -d "${TMPDIR:-/tmp}/webkit-series.XXXXXX")" || return 1
    GIT_INDEX_FILE="$idx/index" git -C "$wk" read-tree "$pin" 2>/dev/null \
        || { echo "the pin $pin is not readable"; rm -rf "$idx"; return 1; }
    for pp; do
        [[ "$pp" == /* ]] || pp="$PWD/$pp"
        [[ -r "$pp" ]] || { echo "patch $pp is not readable"; rc=1; break; }
        err="$(GIT_INDEX_FILE="$idx/index" git -C "$wk" apply --cached "$pp" 2>&1 >/dev/null)" \
            || { echo "patch $(basename "$pp") does not apply on the pin plus the patches before it: ${err%%$'\n'*}"; rc=1; break; }
    done
    if (( rc == 0 )); then
        if tree="$(GIT_INDEX_FILE="$idx/index" git -C "$wk" write-tree 2>&1)"; then
            echo "$tree"
        else
            echo "the series index could not be written: ${tree%%$'\n'*}"; rc=1
        fi
    fi
    rm -rf "$idx"
    return $rc
}

webkit_checkout_ok() {
    # The checkout must be the PINNED tree with the port's patch series applied
    # and nothing else: HEAD's tree is exactly the tree the series builds on the
    # pin, and the working tree is clean. Prints the first failing reason;
    # returns nonzero.
    local wk="$1" port_dir="$2" pp want
    local -a series=()
    [[ -d "$wk/.git" && -f "$wk/Source/JavaScriptCore/CMakeLists.txt" ]] \
        || { echo "no checkout at $wk"; return 1; }
    git -C "$wk" merge-base --is-ancestor "$WEBKIT_PIN" HEAD 2>/dev/null \
        || { echo "HEAD does not descend from the pin $WEBKIT_PIN"; return 1; }
    [[ -z "$(git -C "$wk" status --porcelain --untracked-files=no)" ]] \
        || { echo "the checkout has uncommitted changes"; return 1; }
    for pp in "$port_dir"/patches/*.patch; do
        [[ -e "$pp" ]] && series+=("$pp")
    done
    want="$(webkit_series_tree "$wk" "$WEBKIT_PIN" "${series[@]}")" || { echo "$want"; return 1; }
    [[ "$want" == "$(git -C "$wk" rev-parse 'HEAD^{tree}')" ]] \
        || { echo "HEAD's tree is not the pin plus the patch series (a commit the series does not carry)"; return 1; }
    return 0
}

# SunSpider 1.0.2 (the fork's PerformanceTests, in the manifest's sparse cone),
# staged with its driver beside jsc so the bake carries /webkit/sunspider. 23 of its 26
# tests check their own result, so the benchmark is also a correctness run for
# those (date-format-tofte, date-format-xparb and string-validate-input check
# nothing).
stage_jsc_bench() {
    local src="$1/PerformanceTests/SunSpider/tests/sunspider-1.0.2" stage="$2"
    [[ -f "$src/LIST" ]] || { echo "==> jsc: SunSpider 1.0.2 is not in the checkout ($src)" \
        "-- run 'tools/forage.sh webkit' (the manifest's sparse cone names it)" >&2; exit 1; }
    rm -rf "${stage:?}/sunspider"
    mkdir -p "$stage/sunspider"
    cp "$src/LIST" "$src"/*.js "$stage/sunspider/"
}

# The driver is this tree's at every bake, also beside a program from another machine.
stage_jsc_runner() {
    local stage="$1" port_dir="$2" n
    cp "$port_dir/sunspider-run.js" "$stage/sunspider/run.js" && n="$(grep -c . "$stage/sunspider/LIST")" \
        && [[ "$(find "$stage/sunspider" -name '*.js' | wc -l | tr -d ' ')" == "$((n + 1))" ]] \
        || { echo "==> jsc: $stage/sunspider does not hold the tests of its LIST plus run.js" >&2; exit 1; }
}

# What every program that holds JavaScriptCore has to be, asked of the linked file with its
# symbols (jsc, and the engine's program): ends the build with a message otherwise. NAME OUT.
webkit_program_ok() {
    local name="$1" out="$2"
    # The shape the platform requires (I-12 by construction): a static ET_EXEC,
    # no PT_DYNAMIC, and NO segment both writable and executable.
    local ph; ph="$("$LLVM_PREFIX/bin/llvm-readelf" -lW "$out")"
    grep -q 'Elf file type is EXEC' <<< "$ph" \
        || { echo "==> $name: not an ET_EXEC" >&2; exit 1; }
    if grep -qE '^[[:space:]]*DYNAMIC[[:space:]]' <<< "$ph"; then echo "==> $name: has PT_DYNAMIC" >&2; exit 1; fi
    # readelf prints the flags as three columns ("R E", "RW ", "RWE").
    if grep -qE '^[[:space:]]*LOAD[[:space:]].*[[:space:]][R ]WE[[:space:]]+0x' <<< "$ph"; then
        echo "==> $name: a LOAD segment is both writable and executable (I-12)" >&2; exit 1
    fi
    [[ "$(grep -cE '^[[:space:]]*LOAD[[:space:]]' <<< "$ph")" -ge 2 ]] \
        || { echo "==> $name: readelf printed no LOAD segments -- the W+X check saw nothing" >&2; exit 1; }
    # A thread runs an ISB before it runs code written or patched on another CPU: where
    # it resumes the VM's code (patch 0004), where it takes a finished Wasm plan's stubs
    # (patch 0005), and where the FTL installs a compiler thread's code (upstream's).
    # No run can show one missing (BROWSER-DESIGN 7, B-2d and B-2e), so the built binary
    # is asked for each. A third field names a call the isb must precede: finalizeCreation
    # runs the module's start function itself, so a fence moved below that call would
    # still be present and no longer cover it. Address order stands in for program order,
    # and a layout that puts the call first fails closed.
    local isbsym isbname isbafter isbdis isbpos
    while read -r isbsym isbname isbafter; do
        isbdis="$("$LLVM_PREFIX/bin/llvm-objdump" -d --no-show-raw-insn \
            --disassemble-symbols="$isbsym" "$out")"
        [[ "$(grep -cE '^[[:space:]]*[0-9a-f]+:' <<< "$isbdis")" -ge 8 ]] \
            || { echo "==> $name: no $isbname to disassemble -- the ISB check saw nothing" >&2; exit 1; }
        grep -qE '^[[:space:]]*[0-9a-f]+:[[:space:]]+isb([[:space:]]|$)' <<< "$isbdis" \
            || { echo "==> $name: $isbname has no isb" >&2; exit 1; }
        [[ -z "$isbafter" ]] && continue
        isbpos="$(awk -v c="<$isbafter" '
            /^[[:space:]]*[0-9a-f]+:[[:space:]]+isb([[:space:]]|$)/ && !i { i = NR }
            /^[[:space:]]*[0-9a-f]+:[[:space:]]+bl[[:space:]]/ && index($0, c) && !b { b = NR }
            END { print (b == 0 ? "no such call" : (i < b ? "before" : "after it")) }' <<< "$isbdis")"
        [[ "$isbpos" == before ]] \
            || { echo "==> $name: $isbname: its isb is not before its call to $isbafter ($isbpos)" >&2; exit 1; }
    done <<'ISBSYMS'
_ZN3JSC14MachineThreads19unparkCurrentThreadEv MachineThreads::unparkCurrentThread(patch-0004)
_ZN3JSC4Wasm6Module11compileSyncERNS_2VMENS_10MemoryModeE Wasm::Module::compileSync(patch-0005)
_ZN3JSC21JSWebAssemblyInstance16finalizeCreationERNS_2VMEPNS_14JSGlobalObjectEON3WTF3RefINS_4Wasm11CalleeGroupENS5_12RawPtrTraitsIS8_EENS5_21DefaultRefDerefTraitsIS8_EEEENS7_12CreationModeE JSWebAssemblyInstance::finalizeCreation(patch-0005) _ZN3JSC23WebAssemblyModuleRecord17initializeExports
_ZN3JSC3FTL12JITFinalizer8finalizeEv FTL::JITFinalizer::finalize(upstream)
ISBSYMS
    # Wasm's BBQ and OMG publish code to threads that never stop, and patch 0006 makes
    # Wasm::resetInstructionCacheOnAllThreads issue SYS_ICACHE_SYNC_SPACE in place of
    # upstream's thread walk, whose suspension is fatal here. No run shows the walk's
    # absence until a BBQ install, so the binary is asked: the last write to x8 before
    # an svc #0 must put 128 there. A store or any other write to x8 fails closed.
    local syncdis
    syncdis="$("$LLVM_PREFIX/bin/llvm-objdump" -d --no-show-raw-insn \
        --disassemble-symbols=_ZN3JSC4Wasm33resetInstructionCacheOnAllThreadsEv "$out")"
    [[ "$(grep -cE '^[[:space:]]*[0-9a-f]+:' <<< "$syncdis")" -ge 3 ]] \
        || { echo "==> $name: no Wasm::resetInstructionCacheOnAllThreads to disassemble -- the sync check saw nothing" >&2; exit 1; }
    [[ "$(awk '
        /^[[:space:]]*[0-9a-f]+:[[:space:]]+[a-z][a-z0-9.]*[[:space:]]+[xw]8,/ {
            w8 = ($0 ~ /[[:space:]]mov[[:space:]]+[xw]8, #(0x80|128)([[:space:]]|$)/) }
        /^[[:space:]]*[0-9a-f]+:[[:space:]]+svc[[:space:]]+#0([[:space:]]|$)/ && w8 { ok = 1 }
        END { print (ok ? "yes" : "no") }' <<< "$syncdis")" == yes ]] \
        || { echo "==> $name: Wasm::resetInstructionCacheOnAllThreads issues no SYS_ICACHE_SYNC_SPACE (x8 = 128, then svc #0)" >&2; exit 1; }
}

# The compiler under FORK is the one that this tree's patches make: the commit that its clang++
# names holds the base with the series and nothing else. The C++ runtime is not in the compiler,
# which compiles it from the files that lie in FORK: a patch of the runtime asks for no other
# compiler, and those files are the series' too. Prints why not.
fork_compiler_ok() {
    local fork="$1" said commit base have want other
    [[ -z "${POUCH_CC:-}" || "$POUCH_CC" -ef "$fork/build/bin/clang" ]] && [[ -z "${POUCH_CXX:-}" || "$POUCH_CXX" -ef "$fork/build/bin/clang++" ]] \
        || { echo "POUCH_CC and POUCH_CXX name another one for the C++ runtime: ${POUCH_CC:-} ${POUCH_CXX:-}"; return 1; }
    said="$("$fork/build/bin/clang++" --version)" || { echo "its clang++ does not run"; return 1; }
    commit="$(sed -nE '1s/^clang version .* ([0-9a-f]{40})\)$/\1/p' <<< "$said")"
    [[ -n "$commit" ]] || { echo "its clang++ does not name the commit that it was built from"; return 1; }
    have="$(git -C "$fork" rev-parse -q --verify "${commit}^{tree}" 2>/dev/null)" \
        || { echo "it does not hold $commit, which its clang++ was built from"; return 1; }
    base="$(fork_llvm_base)" || { echo "tools/build-manifest.toml names no base"; return 1; }
    want="$(webkit_series_tree "$fork" "$base" "$REPO_ROOT"/usr/ports/llvm/patches/*.patch)" || { echo "$want"; return 1; }
    other="$(git -C "$fork" diff --name-only "$have" "$want" -- . "${RUNTIME_SOURCES[@]/#/:!}")" || { echo "$have and $want could not be compared"; return 1; }
    [[ -z "$other" ]] || { echo "its clang++ was built from $commit, which is not $base with usr/ports/llvm/patches: ${other%%$'\n'*}"; return 1; }
    other="$(git -C "$fork" diff --name-only "$want" -- "${RUNTIME_SOURCES[@]}")" || { echo "the C++ runtime's sources in it could not be compared"; return 1; }
    [[ -z "$other" ]] || { echo "the C++ runtime's sources in it are not $base with usr/ports/llvm/patches: ${other%%$'\n'*}"; return 1; }
}

fork_llvm_base() {
    awk '/^\[/ { on = ($0 == "[fork.llvm]") } on && $1 == "base" { gsub(/"/, "", $3); print $3; n++ } END { exit (n != 1) }' "$REPO_ROOT/tools/build-manifest.toml"
}

# webkit_build_dir DIR MADE -- the build directory of a program of the engine, which is made of MADE.
# Ninja asks for dates and commands: not for the compiler's bytes, and a library's header has the
# date that its tarball gave it, which is older than the objects of the header before it. So what was
# built with another compiler or other libraries goes. The engine's own files are left to ninja: git
# dates them when it writes them. CMake keeps every option it was ever told or chose by itself: both
# programs are configured with --fresh.
webkit_build_dir() {
    local bdir="$1" compiler with
    compiler="$(fork_compiler_sum)" && with="$(grep -Ev '^(webkit|port|arguments) ' <<< "$2")" \
        || { echo "==> webkit: what $bdir is built with could not be read" >&2; exit 1; }
    with="$with"$'\n'"by $compiler"
    if [[ -d "$bdir" && "$(cat "$bdir/.built-with" 2>/dev/null)" != "$with" ]]; then rm -rf "$bdir"; fi
    mkdir -p "$bdir"
    echo "$with" > "$bdir/.built-with"
}

build_jsc() {
    local sysroot="$BUILD_DIR/sysroot"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local wk="${WEBKITFORK:-$HOME/projects/webkit-thylacine}"
    local port_dir="$REPO_ROOT/usr/ports/webkit"
    local icu_stage="$BUILD_DIR/pouch/icu/stage"
    local bdir="$BUILD_DIR/pouch/jsc"
    local stage="$BUILD_DIR/webkit/stage"
    local strip="$LLVM_PREFIX/bin/llvm-strip"
    local jobs; jobs="$(webkit_jobs)"
    local made

    # This tree's program may come from another machine: then nothing it is made with is asked for.
    if [[ -z "${WEBKIT_FORCE:-}" ]] && webkit_staged jsc; then
        stage_jsc_runner "$stage" "$port_dir"
        ledger "jsc (JavaScriptCore, every tier built and on): REUSED (made of this tree's inputs)"
        return 0
    fi
    made="$(webkit_made_of jsc)" || exit 1
    if [[ ! -x "$fork/build/bin/clang++" ]]; then
        [[ ! -e "$stage/jsc" ]] \
            || { echo "==> jsc: no fork clang++ under $fork/build to build it again: take $stage/jsc out of the stage" >&2; exit 1; }
        echo "==> jsc: fork clang++ not found under $fork/build -- skipping (build the LLVM fork)"
        return 0
    fi
    local why
    why="$(fork_compiler_ok "$fork")" \
        || { echo "==> jsc: the compiler under $fork is not this tree's: $why" >&2; exit 1; }
    if ! why="$(webkit_checkout_ok "$wk" "$port_dir")"; then
        echo "==> jsc: WebKit source is not usable: $why" >&2
        echo "    run 'tools/forage.sh webkit' (pin: [source.webkit]; recipe: usr/ports/webkit/README.md)" >&2
        exit 1
    fi
    command -v unifdef >/dev/null 2>&1 \
        || { echo "==> jsc: host 'unifdef' not found (the sparse clone has no ThirdParty/unifdef)" >&2; exit 1; }
    need_cxx_sysroot
    build_icu
    [[ -f "$icu_stage/lib/libicuuc.a" ]] || { echo "==> jsc: no ICU under $icu_stage" >&2; exit 1; }

    local out="$bdir/bin/jsc"
    echo "==> building JavaScriptCore (WebKit $WEBKIT_PIN, PORT=JSCOnly, static, every tier built and on, -j$jobs)"
    mkdir -p "$stage"
    webkit_build_dir "$bdir" "$made"
    # Ninja's depfiles name the sysroot's headers too.
    cmake --fresh -S "$wk" -B "$bdir" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$REPO_ROOT/cmake/Toolchain-aarch64-pouch-cxx.cmake" \
        -DLLVMFORK="$fork/build" -DHOSTLLVM="$LLVM_PREFIX" \
        -DTHYLACINE_SYSROOT="$sysroot" -DTHYLACINE_EXTRA_ROOTS="$icu_stage" \
        -DTHYLACINE_EXTRA_INCLUDES="$REPO_ROOT/usr/lib/thylajit" \
        -DICU_ROOT="$icu_stage" -DCMAKE_BUILD_TYPE=Release \
        -DPORT=JSCOnly -DENABLE_STATIC_JSC=ON \
        -DENABLE_JIT=ON -DENABLE_DFG_JIT=ON -DENABLE_FTL_JIT=ON -DENABLE_C_LOOP=OFF \
        -DENABLE_WEBASSEMBLY_BBQJIT=ON -DENABLE_WEBASSEMBLY_OMGJIT=ON \
        -DENABLE_WEBASSEMBLY=ON -DUSE_SYSTEM_MALLOC=ON \
        -DENABLE_SAMPLING_PROFILER=OFF -DENABLE_REMOTE_INSPECTOR=OFF \
        -DDEVELOPER_MODE=OFF -DUSE_LIBBACKTRACE=OFF -DUSE_SYSTEM_UNIFDEF=ON \
        ${WEBKIT_CMAKE_ARGS:+$WEBKIT_CMAKE_ARGS} \
        > "$bdir/configure.log" 2>&1 \
        || { echo "==> jsc: cmake configure failed -- see $bdir/configure.log" >&2; tail -20 "$bdir/configure.log" >&2; exit 1; }
    rm -f "$out"   # libc.a is not a ninja input: force the relink
    ninja -C "$bdir" -j"$jobs" jsc > "$bdir/build.log" 2>&1 \
        || { echo "==> jsc: build failed -- see $bdir/build.log" >&2; tail -30 "$bdir/build.log" >&2; exit 1; }

    webkit_program_ok jsc "$out"
    rm -f "$stage/jsc.made-of"
    "$strip" -o "$stage/jsc" "$out"
    stage_jsc_bench "$wk" "$stage"
    stage_jsc_runner "$stage" "$port_dir"
    webkit_stage_record jsc "$made"
    echo "    jsc: $(wc -c < "$stage/jsc" | tr -d ' ') bytes stripped ($(wc -c < "$out" | tr -d ' ') with symbols; ET_EXEC, static, no W+X, every cross-CPU ISB present, the Wasm space sync)"
    ledger "jsc (JavaScriptCore, every tier built and on): BUILT -> $stage/jsc (baked at /webkit/jsc)"
}

# --- Boosty B-5: the browser engine. ---

# An EGL and a GLES for a system that has neither (usr/ports/webkit/nogl): WebKit's
# TextureMapper and Skia's GL half name their functions, and a static program wants every
# name. EGL answers that there is no display, which is what the engine asks first; a call
# to GLES ends the program and names itself.
build_nogl() {
    if sysroot_is_stale; then build_sysroot; fi
    local base="$BUILD_DIR/pouch/nogl" cc="$REPO_ROOT/tools/pouch-clang"
    local stage="$base/stage" gen="$REPO_ROOT/usr/ports/webkit/nogl/mknogl.py" f
    local headers; headers="$(files_sum third_party/khronos-headers)" || exit 1
    local recipe; recipe="$(recipe_sum build_nogl)" || exit 1
    local want_stamp; want_stamp="$headers $(shasum -a 256 "$gen" "$cc" | awk '{print $1}' | tr '\n' ' ')$recipe"
    if [[ -f "$stage/.thylacine-config" && "$(cat "$stage/.thylacine-config")" == "$want_stamp" ]]; then
        ledger "nogl: REUSED (cached + up-to-date)"
        return 0
    fi
    rm -rf "$base"; mkdir -p "$base" "$stage/usr/lib" "$stage/usr/include"
    for f in EGL GLES2 GLES3 KHR; do cp -R "$REPO_ROOT/third_party/khronos-headers/$f" "$stage/usr/include/" || exit 1; done
    python3 "$gen" "$stage/usr/include" "$base" || { echo "==> nogl: the headers could not be read" >&2; exit 1; }
    for f in egl:EGL gles:GLESv2; do
        "$cc" -std=c11 -O2 -Wall -Wextra -Werror -Wno-unused-parameter -I"$stage/usr/include" -c "$base/${f%:*}.c" -o "$base/${f%:*}.o" \
            && "$LLVM_PREFIX/bin/llvm-ar" crs "$stage/usr/lib/lib${f#*:}.a" "$base/${f%:*}.o" \
            || { echo "==> nogl: lib${f#*:} did not build" >&2; exit 1; }
    done
    printf '%s' "$want_stamp" > "$stage/.thylacine-config"
    ledger "nogl (Khronos' headers; an EGL without a display): BUILT"
}

# What /webkit/PROGRAM (boosty or jsc) is made of, one line each. The program is hours of
# work on a small machine and may come from another one, so its stage carries this and the bake
# compares: a program of another port, by another compiler, or over another C library, OpenSSL
# or curl than this tree's is no part of an image. The stage adds the program's own sum: the
# record of one program says nothing about another that was copied over it. No line may say
# anything of the machine: the C library in it was compiled by that machine's own clang, whose
# sum stands in the sysroot's record and not here.
webkit_made_of() {
    local fns pins base recipes port pouch compiler libraries lib
    local -a libs=() trees=() ours=( usr/ports/webkit/patches usr/lib/thylajit )
    case "$1" in
        jsc)       fns="build_icu webkit_build_dir build_jsc"
                   pins="$ICU_SHA256"
                   libs=( icu ) ;;
        boosty)    fns="cmake_lib meson_tool meson_lib build_zlib build_icu build_libpng build_libjpeg build_libwebp build_libxml2 build_freetype_nohb build_harfbuzz build_freetype build_fontconfig build_sqlite build_openssl build_libpsl build_curl build_nogl webkit_build_dir build_webkit"
                   pins="$ICU_SHA256 $PNG_SHA256 $JPEG_SHA256 $WEBP_SHA256 $XML_SHA256 $FT_SHA256 $HB_SHA256 $FC_SHA256 $SQLITE_SHA256 $OPENSSL_SHA256 $PSL_SHA256 $CURL_SHA256"
                   libs=( icu libpng libjpeg-turbo libwebp libxml2 freetype harfbuzz fontconfig sqlite openssl libpsl curl )
                   ours+=( usr/boosty usr/ports/sdl2/thylacine/thyla_tap.c usr/ports/sdl2/thylacine/thyla_tap.h )
                   trees=( usr/ports/webkit/nogl third_party/khronos-headers third_party/zlib ) ;;
        *)         echo "==> webkit_made_of: no program $1" >&2; exit 1 ;;
    esac
    fns="build_machine build_sysroot build_compiler_rt build_libcxx $fns"
    for lib in "${libs[@]}"; do
        [[ ! -d "$REPO_ROOT/usr/ports/$lib/patches" ]] || trees+=( "usr/ports/$lib/patches" )
    done
    recipes="$(recipe_text $fns)" || exit 1
    base="$(fork_llvm_base)" \
        && port="$(files_sum "${ours[@]}")" \
        && pouch="$(files_sum third_party/musl third_party/compiler-rt third_party/mesa-gl-headers usr/lib/pouch usr/lib/libt/include/thyla)" \
        && compiler="$(files_sum usr/ports/llvm/patches cmake/Toolchain-aarch64-pouch.cmake cmake/Toolchain-aarch64-pouch-cxx.cmake cmake/Platform tools/pouch-clang tools/pouch-ld)" \
        && libraries="$([[ ${#trees[@]} -eq 0 ]] || files_sum "${trees[@]}")" \
        || { echo "==> webkit: what $1 is made of could not be read" >&2; exit 1; }
    echo "webkit $WEBKIT_PIN"
    echo "port $port"
    echo "pouch $pouch"
    echo "compiler $(shasum -a 256 <<< "$base $compiler" | cut -c1-64)"
    echo "libraries $(shasum -a 256 <<< "$pins $libraries" | cut -c1-64)"
    echo "recipes $(shasum -a 256 <<< "$recipes" | cut -c1-64)"
    echo "switches $(sysroot_switches)"
    echo "arguments ${WEBKIT_CMAKE_ARGS:-none}"
}

# PROGRAM is in the stage now: what it is made of (MADE, asked before it was built), and which one it is.
webkit_stage_record() {
    local stage="$BUILD_DIR/webkit/stage"
    [[ "$(webkit_made_of "$1")" == "$2" ]] \
        || { echo "==> $1: the tree changed while it was built: build it again" >&2; exit 1; }
    { echo "$2"; echo "program $(shasum -a 256 "$stage/$1" | cut -c1-64)"; } > "$stage/$1.made-of"
}

# Is PROGRAM in the stage, and this tree's? Says what differs if it is another's.
webkit_staged() {
    local stage="$BUILD_DIR/webkit/stage" want
    [[ -f "$stage/$1" ]] || return 1
    want="$(webkit_made_of "$1")" || exit 1
    want="$want"$'\n'"program $(shasum -a 256 "$stage/$1" | cut -c1-64)"
    [[ "$(cat "$stage/$1.made-of" 2>/dev/null)" != "$want" ]] || return 0
    echo "==> webkit: $stage/$1 was made of something else than this tree:" >&2
    echo "$want" | diff - "$stage/$1.made-of" >&2 || true
    return 1
}

# The engine's program in the stage, if there is one, is this tree's: asked before a bake
# (a kernel build makes jsc, never the engine: `tools/build.sh webkit` does).
webkit_stage_fits() {
    local stage="$BUILD_DIR/webkit/stage"
    if [[ ! -e "$stage/boosty" ]]; then
        ledger "webkit (the engine): NOT STAGED -- 'tools/build.sh webkit' makes /webkit/boosty"
        return 0
    fi
    webkit_staged boosty \
        || { echo "    build it again ('tools/build.sh webkit'), or take it out of the stage" >&2; exit 1; }
    # Under this name it paints a page without a window (usr/boosty/main.cpp).
    ln -sfn boosty "$stage/pagepaint"
    # The shell's search list has a directory of each tree, and this one holds what a user starts.
    rm -rf "${stage:?}/bin"
    mkdir "$stage/bin"
    ln -s ../boosty "$stage/bin/boosty"
    # The pages it is tried on are no part of it: this tree's, at every bake.
    rm -rf "${stage:?}/tests"
    mkdir -p "$stage/tests"
    local page
    for page in "$REPO_ROOT"/usr/ports/webkit/tests/* "$REPO_ROOT"/usr/ports/webkit/tests/linux/{window,second}.html; do
        [[ ! -f "$page" ]] || cp "$page" "$stage/tests/"
    done
    # Empty places: the root of the network's process, and where the browser shows the user's
    # store under the name that it has in there (WebKit's Shared/thylacine/ProcessStart.h).
    rm -rf "${stage:?}/network" "${stage:?}/store"
    mkdir -p "$stage"/network/{net,etc/ssl/certs,tmp,webkit/store} "$stage/store"
    ledger "webkit (the engine): STAGED -> $stage/boosty (baked at /webkit/boosty)"
}

# WebCore, WebKit2 and the browser over them (usr/boosty), PORT=Thylacine: static archives all
# the way, one program for every role (docs/BROWSER-DESIGN.md 4.2). The one that paints a page
# without a window is a role too: the tests try the program that a user has.
build_webkit() {
    local sysroot="$BUILD_DIR/sysroot"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local wk="${WEBKITFORK:-$HOME/projects/webkit-thylacine}"
    local port_dir="$REPO_ROOT/usr/ports/webkit"
    local bdir="$BUILD_DIR/pouch/webkit" stage="$BUILD_DIR/webkit/stage"
    local jobs; jobs="$(webkit_jobs)"
    local tool why lib made roots=""

    made="$(webkit_made_of boosty)" || exit 1
    [[ -x "$fork/build/bin/clang++" ]] \
        || { echo "==> webkit: fork clang++ not found under $fork/build (build the LLVM fork)" >&2; exit 1; }
    why="$(fork_compiler_ok "$fork")" \
        || { echo "==> webkit: the compiler under $fork is not this tree's: $why" >&2; exit 1; }
    why="$(webkit_checkout_ok "$wk" "$port_dir")" \
        || { echo "==> webkit: the source is not usable: $why" >&2
             echo "    run 'tools/forage.sh engine' (recipe: usr/ports/webkit/README.md)" >&2; exit 1; }
    [[ -f "$wk/Source/WebKit/CMakeLists.txt" && -f "$wk/Source/ThirdParty/skia/CMakeLists.txt" ]] \
        || { echo "==> webkit: $wk holds JavaScriptCore's part only -- run 'tools/forage.sh engine'" >&2; exit 1; }
    for tool in unifdef gperf ruby perl; do
        command -v "$tool" >/dev/null 2>&1 || { echo "==> webkit: host '$tool' not found" >&2; exit 1; }
    done
    need_cxx_sysroot
    build_icu
    build_libwebp
    build_libxml2
    build_fontconfig
    build_sqlite
    build_curl
    build_nogl
    for lib in icu libpng libjpeg-turbo libwebp libxml2 freetype harfbuzz fontconfig sqlite openssl libpsl curl nogl; do
        [[ -d "$BUILD_DIR/pouch/$lib/stage" ]] || { echo "==> webkit: no $lib under $BUILD_DIR/pouch/$lib/stage" >&2; exit 1; }
        roots="$roots;$BUILD_DIR/pouch/$lib/stage"
    done

    echo "==> building WebKit $WEBKIT_PIN (PORT=Thylacine: WebCore, WebKit2, boosty; static, -j$jobs)"
    mkdir -p "$stage"
    webkit_build_dir "$bdir" "$made"
    # Half of the stages are installed under /usr, the others under /, and the platform file
    # names neither: without the prefix path cmake looks at the top of each root for no library.
    cmake --fresh -S "$wk" -B "$bdir" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$REPO_ROOT/cmake/Toolchain-aarch64-pouch-cxx.cmake" \
        -DLLVMFORK="$fork/build" -DHOSTLLVM="$LLVM_PREFIX" \
        -DTHYLACINE_SYSROOT="$sysroot" "-DTHYLACINE_EXTRA_ROOTS=${roots#;}" \
        -DTHYLACINE_EXTRA_INCLUDES="$REPO_ROOT/usr/lib/thylajit" \
        "-DCMAKE_PREFIX_PATH=/;/usr" -DICU_ROOT="$BUILD_DIR/pouch/icu/stage" -DCMAKE_BUILD_TYPE=Release \
        -DPORT=Thylacine -DDEVELOPER_MODE=OFF -DENABLE_WEBKIT=ON -DENABLE_TOOLS=ON \
        -DBOOSTY_DIR="$REPO_ROOT/usr/boosty" \
        ${WEBKIT_CMAKE_ARGS:+$WEBKIT_CMAKE_ARGS} \
        > "$bdir/configure.log" 2>&1 \
        || { echo "==> webkit: cmake configure failed -- see $bdir/configure.log" >&2; tail -20 "$bdir/configure.log" >&2; exit 1; }
    local out="$bdir/bin/boosty"
    rm -f "$out"   # libc.a is not a ninja input: force the relink
    ninja -C "$bdir" -j"$jobs" ${WEBKIT_KEEP_GOING:+-k 0} Boosty > "$bdir/build.log" 2>&1 \
        || { echo "==> webkit: build failed -- see $bdir/build.log" >&2; tail -30 "$bdir/build.log" >&2; exit 1; }
    webkit_program_ok webkit "$out"
    rm -f "$stage/boosty.made-of"
    "$LLVM_PREFIX/bin/llvm-strip" -o "$stage/boosty" "$out"
    webkit_stage_record boosty "$made"
    ledger "webkit (WebCore, WebKit2, PORT=Thylacine): BUILT -> $stage/boosty ($(wc -c < "$stage/boosty" | tr -d ' ') bytes stripped; baked at /webkit/boosty)"
}

build_clade() {
    # Clade CL-4 (docs/LLVM-DESIGN.md section 16) -- the DEVICE TOOLCHAIN: a static
    # aarch64-thylacine clang+lld multicall (bin/llvm), cross-built from the fork
    # with the fork's own host clang, linked through the CL-3 Thylacine ToolChain
    # against the pouch sysroot. The multicall dispatches clang/clang++/lld/ld.lld
    # (F3 GENERATE_DRIVER; verified CL-0). Baked to /clade (CL-4b) so `clang++ -O2`
    # compiles+links+runs on-device.
    #
    # Cross-build shape mirrors build_libcxx (fork clang + --target=aarch64-thylacine
    # + the pouch sysroot), extended to the LLVM project itself: AArch64-only, static
    # (kernel/elf.c requires ET_EXEC + 0 PT_DYNAMIC), the multicall driver. The fork's
    # own build/bin host tblgens are reused so the cross-build needs no nested NATIVE
    # host build.
    local sysroot="$BUILD_DIR/sysroot"
    local fork="${LLVMFORK:-$HOME/projects/llvm-thylacine}"
    local bdir="$BUILD_DIR/clade/llvm-build"
    local pouch_cc="${POUCH_CC:-$fork/build/bin/clang}"
    local pouch_cxx="${POUCH_CXX:-$fork/build/bin/clang++}"
    local host_tblgen="$fork/build/bin/llvm-tblgen"
    local host_clang_tblgen="$fork/build/bin/clang-tblgen"
    local readelf="$LLVM_PREFIX/bin/llvm-readelf"

    if [[ ! -f "$fork/llvm/CMakeLists.txt" ]]; then
        echo "==> clade (CL-4): LLVM fork not found at $fork -- skipping (set LLVMFORK)"
        return 0
    fi
    if [[ ! -x "$pouch_cc" || ! -x "$pouch_cxx" ]]; then
        echo "==> clade (CL-4): fork clang not built -- skipping the device toolchain"
        echo "    build it: ninja -C \"$fork/build\" clang clang-resource-headers llvm-tblgen clang-tblgen"
        return 0
    fi
    if [[ ! -x "$host_tblgen" || ! -x "$host_clang_tblgen" ]]; then
        echo "==> clade (CL-4): fork host tblgens missing -- build them:"
        echo "    ninja -C \"$fork/build\" llvm-tblgen clang-tblgen"
        return 0
    fi
    # The toolchain is C++ -- it links the pouch libc++ group.
    need_cxx_sysroot

    # The multicall is a multi-hour build: reuse it when newer than this recipe
    # AND the fork Support patch surface (Path.inc carries the CL-4 getMainExecutable
    # port). A fork edit or a recipe change forces a rebuild.
    #
    # BOTH artifacts gate the reuse (CL-6): clangd is a separate binary, not a
    # multicall member (it has no GENERATE_DRIVER -- LLVM-DESIGN section 16.5),
    # so a tree carrying only bin/llvm is a PARTIAL build that must not report
    # itself cached. That is the state every pre-CL-6 tree is in.
    local out="$bdir/bin/llvm"
    local outd="$bdir/bin/clangd"
    if [[ -x "$out" && -x "$outd" \
          && "$out" -nt "${BASH_SOURCE[0]}" \
          && "$out" -nt "$fork/llvm/lib/Support/Unix/Path.inc" \
          && "$outd" -nt "${BASH_SOURCE[0]}" \
          && "$outd" -nt "$fork/llvm/lib/Support/Unix/Path.inc" ]]; then
        # A killed ninja link leaves a fresh-mtime truncated ELF here, and
        # nothing downstream stats it before the guest build storm. -S walks
        # the section header table, which lld places at EOF, so it fails on
        # any short-truncation (-h reads only the first 64 bytes and passes
        # on a file 99% gone -- measured). NOT caught: a killed mmap writer
        # leaving a full-size file with unflushed middles; the guest storm
        # is the backstop for that class. A failure here falls through to
        # the (incremental) rebuild, which relinks fast.
        #
        # An absent readelf is the INSTRUMENT missing, not the subject
        # failing (round-10 F4): reading it as a failed verify would discard
        # a valid multi-hour artifact on exactly the host least able to
        # rebuild it. Skip the verify loudly and trust the mtime gate.
        if [[ ! -x "$readelf" ]]; then
            echo "==> clade: host llvm-readelf missing at $readelf -- structural verify SKIPPED"
            ledger "clade (clang+lld multicall + clangd): REUSED (cached + up-to-date; UNVERIFIED)"
            return 0
        fi
        if "$readelf" -S "$out" >/dev/null 2>&1 \
           && "$readelf" -S "$outd" >/dev/null 2>&1; then
            ledger "clade (clang+lld multicall + clangd): REUSED (cached + up-to-date)"
            return 0
        fi
        echo "==> clade: cached bin/llvm or bin/clangd fails ELF verify -- rebuilding"
    fi

    echo "==> building the device toolchain (clang+lld multicall, aarch64-thylacine)"
    echo "    NOTE: this is a LONG cross-build (hours; ~3 GiB build tree)."
    # Explicit sysroot includes (like the C++ prover): -nostdlibinc + c++/v1 then
    # the C include dir, so the sysroot owns every system header. _GNU_SOURCE for
    # musl's GNU surface, which LLVM assumes under __unix__.
    local cxxflags="-march=armv8-a -moutline-atomics -fno-pic -nostdlibinc -isystem $sysroot/include/c++/v1 -isystem $sysroot/include -D_GNU_SOURCE=1"
    local cflags="-march=armv8-a -moutline-atomics -fno-pic -nostdlibinc -isystem $sysroot/include -D_GNU_SOURCE=1"
    if [[ ! -f "$bdir/CMakeCache.txt" || "${BASH_SOURCE[0]}" -nt "$bdir/CMakeCache.txt" ]]; then
        # The reconfigure-from-scratch arm exists for stale local cmake
        # state -- but a PULLED tree also carries CMakeCache.txt, so a mere
        # recipe edit armed this rm against 185 MB of certified builder
        # artifacts, and it ate them twice in one day (JOURNAL run-11).
        # A structurally-valid multicall is never destroyed implicitly:
        # refuse loudly and require the explicit override.
        if [[ -x "$out" ]] && [[ ! -x "$readelf" || $("$readelf" -S "$out" >/dev/null 2>&1; echo $?) -eq 0 ]] \
           && [[ "${CLADE_FORCE_RECONFIGURE:-0}" != 1 ]]; then
            echo "==> clade: REFUSING to rm -rf $bdir -- it holds a structurally-valid bin/llvm" >&2
            echo "    (pulled builder artifacts; a recipe edit does not invalidate them)." >&2
            echo "    To rebuild locally from scratch: CLADE_FORCE_RECONFIGURE=1 tools/build.sh clade" >&2
            exit 1
        fi
        rm -rf "$bdir"
        mkdir -p "$bdir"
        local cmake_args=(
            -G Ninja -S "$fork/llvm" -B "$bdir"
            -DCMAKE_BUILD_TYPE=Release
            -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64
            -DCMAKE_C_COMPILER="$pouch_cc"
            -DCMAKE_CXX_COMPILER="$pouch_cxx"
            -DCMAKE_ASM_COMPILER="$pouch_cc"
            -DCMAKE_C_COMPILER_TARGET=aarch64-thylacine
            -DCMAKE_CXX_COMPILER_TARGET=aarch64-thylacine
            -DCMAKE_ASM_COMPILER_TARGET=aarch64-thylacine
            -DCMAKE_SYSROOT="$sysroot"
            -DCMAKE_C_FLAGS="$cflags"
            -DCMAKE_CXX_FLAGS="$cxxflags"
            -DCMAKE_ASM_FLAGS="-march=armv8-a"
            -DCMAKE_AR="$LLVM_PREFIX/bin/llvm-ar"
            -DCMAKE_RANLIB="$LLVM_PREFIX/bin/llvm-ranlib"
            -DCMAKE_NM="$LLVM_PREFIX/bin/llvm-nm"
            # Cross-build: reuse the fork's host tblgens (no nested NATIVE build).
            -DLLVM_USE_HOST_TOOLS=ON
            -DLLVM_TABLEGEN="$host_tblgen"
            -DCLANG_TABLEGEN="$host_clang_tblgen"
            -DLLVM_NATIVE_TOOL_DIR="$fork/build/bin"
            # The built binary RUNS on aarch64-thylacine + defaults codegen to it.
            -DLLVM_TARGETS_TO_BUILD=AArch64
            # RTTI is ON for Mesa/llvmpipe (CL-7a; LLVM-DESIGN section 16.19b).
            # Upstream LLVM defaults it OFF, and that default is unusable here: with
            # RTTI off Mesa's configure refuses outright -- measured, in its own
            # words, "LLVM was built without RTTI, so Mesa must also disable RTTI"
            # -- and its suggested escape (-Dcpp_rtti=false) then breaks gallivm's
            # ORC backend on a dynamic_cast over llvm::orc types. So the ORC path,
            # which is the seam CL-7k's DualMapMemoryMapper plugs into, CANNOT be
            # built against an RTTI-less LLVM. Every distro shipping llvmpipe sets
            # this. Cost: a slightly larger clang/clangd (typeinfo emission), which
            # is why it landed WITH the CL-7a rebuild + device re-gate rather than
            # as a drive-by that would desync this recipe from the baked pool.
            -DLLVM_ENABLE_RTTI=ON
            -DLLVM_DEFAULT_TARGET_TRIPLE=aarch64-unknown-thylacine
            -DLLVM_HOST_TRIPLE=aarch64-unknown-thylacine
            # clang;lld + the multicall driver (F3: lld is a member).
            # CL-6 adds clang-tools-extra for clangd -- which is NOT a multicall
            # member (no GENERATE_DRIVER; LLVM-DESIGN section 16.5) and links
            # against the same clang libs, so it rides this one cross-config
            # rather than a second tree.
            -DLLVM_ENABLE_PROJECTS="clang;lld;clang-tools-extra"
            -DLLVM_TOOL_LLVM_DRIVER_BUILD=ON
            # On-device driver defaults so `clang++ hello.cpp -o hello` just works,
            # retiring the mandatory --sysroot=/clade/sysroot. DEFAULT_SYSROOT is the
            # LOAD-BEARING one: it sets Driver::SysRoot, which the CL-3 Thylacine
            # ToolChain reads for the bare include/ + include/c++/v1 + lib search
            # (an explicit --sysroot still overrides it, so existing callers are
            # unaffected). The other four ALIGN with -- and are already hardcoded by
            # -- the CL-3 driver (ld.lld / libc++ / compiler-rt / -lunwind for the
            # aarch64-thylacine target), so they are belt-and-suspenders, mattering
            # only if a non-Thylacine target were ever selected. This is the DEVICE
            # clang; the host clang (clade-stage1.sh) must NEVER get an absolute
            # /clade/sysroot default -- /clade does not exist on the build host.
            -DDEFAULT_SYSROOT=/clade/sysroot
            -DCLANG_DEFAULT_LINKER=lld
            -DCLANG_DEFAULT_CXX_STDLIB=libc++
            -DCLANG_DEFAULT_RTLIB=compiler-rt
            -DCLANG_DEFAULT_UNWINDLIB=libunwind
            # clangd trim (CL-6). TIDY_CHECKS=OFF drops ALL_CLANG_TIDY_CHECKS --
            # a large slab of code the CL-6 gate (diagnostics/hover/definition)
            # does not use; clangd still links clangTidy/clangTidyUtils, which
            # its CMakeLists does unconditionally, so the core is intact.
            # DEXP is a developer index-explorer tool, not the server. REMOTE
            # needs gRPC (absent from the sysroot). MALLOC_TRIM is glibc-only
            # and we are musl -- inert either way, off so it is not a puzzle.
            -DCLANGD_TIDY_CHECKS=OFF
            -DCLANGD_BUILD_DEXP=OFF
            -DCLANGD_ENABLE_REMOTE=OFF
            -DCLANGD_BUILD_XPC=OFF
            -DCLANGD_MALLOC_TRIM=OFF
            # Static, non-PIE ET_EXEC.
            -DLLVM_BUILD_STATIC=ON
            -DBUILD_SHARED_LIBS=OFF
            -DLLVM_ENABLE_PIC=OFF
            -DLLVM_LINK_LLVM_DYLIB=OFF
            -DCLANG_LINK_CLANG_DYLIB=OFF
            -DLLVM_ENABLE_THREADS=ON
            # No optional deps (none in the sysroot; the host-header shadow gotcha).
            -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF
            -DLLVM_ENABLE_LIBXML2=OFF
            -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_CURL=OFF
            -DLLVM_ENABLE_HTTPLIB=OFF -DLLVM_ENABLE_LIBPFM=OFF
            -DLLVM_ENABLE_BINDINGS=OFF
            # Trim: no tests/examples/docs/benchmarks/analyzer.
            -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF
            -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF
            -DLLVM_BUILD_TOOLS=ON
            -DCLANG_INCLUDE_TESTS=OFF -DCLANG_INCLUDE_DOCS=OFF
            -DCLANG_ENABLE_STATIC_ANALYZER=OFF
        )
        cmake "${cmake_args[@]}"
    fi
    # Memory-aware -j: the worst LLVM TU peaks ~2.46 GiB RSS (CL-0), so clamp to
    # ~1 job per 3 GiB of host RAM to avoid OOM/thrash on a small-RAM host.
    # Override with CLADE_JOBS=N.
    local memgib jobs ncpu
    memgib=$(( $(sysctl -n hw.memsize 2>/dev/null || echo 8589934592) / 1073741824 ))
    ncpu=$(sysctl -n hw.ncpu 2>/dev/null || echo 4)
    jobs=$(( memgib / 3 )); [[ "$jobs" -lt 1 ]] && jobs=1
    [[ "$jobs" -gt "$ncpu" ]] && jobs="$ncpu"
    jobs="${CLADE_JOBS:-$jobs}"
    echo "    ninja -j$jobs (host RAM ${memgib} GiB, ncpu $ncpu)"
    ninja -C "$bdir" -j"$jobs" llvm clang-resource-headers clangd

    # Both binaries face the same kernel loader, so both get the same check.
    # Checking only the multicall would let a dynamically-linked clangd reach
    # the pool and fail at exec on-device, where the diagnosis is far away
    # from the cause.
    local art
    for art in "$out" "$outd"; do
        if [[ ! -x "$art" ]]; then
            echo "    clade: $art not produced" >&2
            exit 1
        fi
        case "$("$readelf" -h "$art")" in
            *"Type:"*EXEC*) ;;
            *) echo "    clade: $art not ET_EXEC -- kernel/elf.c would reject it" >&2; exit 1 ;;
        esac
        case "$("$readelf" -l "$art")" in
            *DYNAMIC*) echo "    clade: $art has PT_DYNAMIC -- kernel/elf.c would reject it" >&2; exit 1 ;;
        esac
    done
    ledger "clade (clang+lld multicall): BUILT ($(wc -c < "$out" | tr -d ' ') bytes, ET_EXEC static)"
    ledger "clade (clangd): BUILT ($(wc -c < "$outd" | tr -d ' ') bytes, ET_EXEC static)"
}

stage_clade() {
    # Clade CL-4b -- assemble build/clade/stage/, the /clade tree baked into the
    # pool (populate_stratum_pool `put`s it when THYLACINE_BAKE_CLADE=1). Inputs:
    # the cross-built multicall build/clade/llvm-build/bin/llvm (from build_clade,
    # or pulled from the GCP builder into that path) + its resource headers + the
    # pouch sysroot.
    #
    # Thylacine has no symlinks/hardlinks at v1.0, and the CL-4 getMainExecutable
    # port resolves argv[0] to a REAL file (getprogpath verifies existence), so the
    # multicall is COPIED under each dispatch name. The C++ gate needs exactly two:
    # clang++ (the entry, invoked absolute) + ld.lld (clang++ execs it by name).
    # CL-5 adds the third: a C-mode `clang`, which the build storm needs -- a
    # clang++ copy sets CCCIsCXX and would compile the storm's .c sources as C++.
    local xbuild="$BUILD_DIR/clade/llvm-build"
    local llvm_bin="$xbuild/bin/llvm"
    local clangd_bin="$xbuild/bin/clangd"
    local stage="$BUILD_DIR/clade/stage"
    local sysroot="$BUILD_DIR/sysroot"
    local strip="$LLVM_PREFIX/bin/llvm-strip"

    if [[ ! -f "$llvm_bin" ]]; then
        echo "==> clade stage: no multicall at $llvm_bin -- run build_clade or pull it from the builder"
        return 0
    fi
    local resdir; resdir="$(cd "$xbuild" 2>/dev/null && ls -d lib/clang/*/include 2>/dev/null | head -1)"
    if [[ -z "$resdir" || ! -d "$xbuild/$resdir" ]]; then
        echo "==> clade stage: resource headers (lib/clang/*/include) missing under $xbuild" >&2
        exit 1
    fi

    echo "==> clade stage: assembling $stage (clang++ + ld.lld + resource headers + sysroot)"
    rm -rf "$stage"
    mkdir -p "$stage/bin" "$stage/$(dirname "$resdir")"
    # Stripped copies under the dispatch names (argv[0]-dispatched multicall).
    local stripped="$BUILD_DIR/clade/.llvm.stripped"
    "$strip" -o "$stripped" "$llvm_bin" 2>/dev/null || cp "$llvm_bin" "$stripped"
    cp "$stripped" "$stage/bin/clang++"
    cp "$stripped" "$stage/bin/ld.lld"
    cp "$stripped" "$stage/bin/clang"
    chmod +x "$stage/bin/clang++" "$stage/bin/ld.lld" "$stage/bin/clang"
    rm -f "$stripped"
    # CL-6: clangd is its OWN binary (not a multicall dispatch name), so it is
    # copied once under its own name -- no argv[0] games. Optional: a tree
    # built before CL-6 has only the multicall, and the C++ toolchain must
    # still stage from it. nora treats a missing /clade/bin/clangd as "no
    # language server" (lsp_host.rs), so the image degrades rather than breaks.
    if [[ -f "$clangd_bin" ]]; then
        "$strip" -o "$stage/bin/clangd" "$clangd_bin" 2>/dev/null || cp "$clangd_bin" "$stage/bin/clangd"
        chmod +x "$stage/bin/clangd"
    else
        echo "    clade stage: no clangd at $clangd_bin -- staging without it (CL-6 C/C++ IDE off)"
    fi
    # Resource headers (stddef.h/stdint.h/... at InstalledDir/../lib/clang/N/include).
    cp -R "$xbuild/$resdir" "$stage/$(dirname "$resdir")/"
    # Clade CL-7b: llvmpipe's prover, staged alongside the toolchain because it
    # is the same arc's payload and rides the same /clade bake -- a separate
    # tree would need its own pool plumbing for one file. Cross-built on the
    # GCP builder (Mesa + LLVM archives are ~200 MB of inputs that do not live
    # here), pulled to build/clade/gl/ and staged stripped. Optional: a tree
    # without it stages fine and joey's gl_probe() skips.
    # Stripped HERE rather than on the way down from the builder: the comment
    # above claimed "staged stripped" while the code only copied, so the
    # property held solely because whoever fetched the binary remembered to
    # strip it first. That is a property resting on a habit -- and the fetched
    # artifact is 142 MB unstripped against 68 MB stripped, so forgetting
    # silently doubles what the pool carries. Same shape as clang/clangd above,
    # and the same fall-back-to-copy if llvm-strip is absent.
    # Absence is announced rather than silent, for the same reason clangd's is
    # above: joey's gl_gate() skips when the binary is missing, so a GL half
    # that quietly failed to arrive looks exactly like a boot that never had
    # one -- green, and proving nothing. This line is where that difference
    # becomes visible, and it is the only place that knows it.
    if [[ -f "$BUILD_DIR/clade/gl/osmesa-prove" ]]; then
        "$strip" -o "$stage/bin/osmesa-prove" "$BUILD_DIR/clade/gl/osmesa-prove" 2>/dev/null \
            || cp "$BUILD_DIR/clade/gl/osmesa-prove" "$stage/bin/osmesa-prove"
        chmod +x "$stage/bin/osmesa-prove"
    else
        echo "    clade stage: no osmesa-prove at $BUILD_DIR/clade/gl/ -- staging without it (CL-7b GL gate will skip)"
    fi
    # Warp-3: the triangle-on-the-GPU gate binary, on the same optional +
    # announced terms. It only ever PASSES on a virgl host (thyla-pi); on
    # a 2D box it SKIPs itself, so staging it everywhere costs nothing
    # but the bytes.
    if [[ -f "$BUILD_DIR/clade/gl/virgl-prove" ]]; then
        "$strip" -o "$stage/bin/virgl-prove" "$BUILD_DIR/clade/gl/virgl-prove" 2>/dev/null \
            || cp "$BUILD_DIR/clade/gl/virgl-prove" "$stage/bin/virgl-prove"
        chmod +x "$stage/bin/virgl-prove"
    else
        echo "    clade stage: no virgl-prove at $BUILD_DIR/clade/gl/ -- staging without it (the Warp-3 gate will skip)"
    fi
    # Clade CL-7 step 2 (#138): the SDL GL prover, for the same reasons and on
    # the same terms as osmesa-prove above -- built by build_sdl2 against the
    # fetched GL archives, too big for the ramfs, optional, and ANNOUNCED when
    # absent so a GL half that failed to arrive cannot be mistaken for a boot
    # that never had one.
    if [[ -f "$BUILD_DIR/clade/gl/gl-sdl-prove" ]]; then
        "$strip" -o "$stage/bin/gl-sdl-prove" "$BUILD_DIR/clade/gl/gl-sdl-prove" 2>/dev/null \
            || cp "$BUILD_DIR/clade/gl/gl-sdl-prove" "$stage/bin/gl-sdl-prove"
        chmod +x "$stage/bin/gl-sdl-prove"
    else
        echo "    clade stage: no gl-sdl-prove at $BUILD_DIR/clade/gl/ -- staging without it (#138 SDL-GL gate will skip)"
    fi
    # LLVM-DESIGN section 9 step 3: GLQuake, the GL acceptance gate. Same
    # terms again -- linked against the fetched archives, ~145 MB, optional,
    # announced when absent. Its data comes from /quake, which the SOFTWARE
    # tyr-quake already bakes, so nothing extra is staged here.
    if [[ -f "$BUILD_DIR/clade/gl/tyr-glquake" ]]; then
        "$strip" -o "$stage/bin/tyr-glquake" "$BUILD_DIR/clade/gl/tyr-glquake" 2>/dev/null \
            || cp "$BUILD_DIR/clade/gl/tyr-glquake" "$stage/bin/tyr-glquake"
        chmod +x "$stage/bin/tyr-glquake"
    else
        echo "    clade stage: no tyr-glquake at $BUILD_DIR/clade/gl/ -- staging without it (GL Quake gate will skip)"
    fi
    # The pouch sysroot -- clang++'s --sysroot=/clade/sysroot on-device.
    mkdir -p "$stage/sysroot"
    cp -R "$sysroot/lib" "$stage/sysroot/lib"
    cp -R "$sysroot/include" "$stage/sysroot/include"
    # The C++ runtime trio is a BUILDER artifact riding with the toolchain,
    # NOT pouch-sysroot content -- the pouch sysroot never builds it, so the
    # cp -R above cannot supply it. Before #156 it survived only as overlay
    # residue in $sysroot/lib, and a sysroot regeneration followed by a
    # restage laundered the last local copies out of both trees (the GL/C++
    # link then fails on -lc++abi). Canonical local home: the pulled
    # llvm-build tree, which restaging never regenerates from local content.
    local cxxrt="$BUILD_DIR/clade/llvm-build/cxx-rt"
    local cxxa
    for cxxa in libc++.a libc++abi.a libunwind.a; do
        # #156 recovery on a partial (fetch-only) clade tree: cxx-rt is a builder
        # artifact the fetch does not pull, but build_libcxx has just produced the
        # identical trio in the local stage2 sysroot -- the exact source this gap's
        # message names below. Fill from there rather than refuse, so a mac clade
        # stage (fetched llvm-build + local sysroot) is reproducible without a
        # builder round-trip.
        if [[ ! -f "$cxxrt/$cxxa" && -f "$sysroot/lib/$cxxa" ]]; then
            mkdir -p "$cxxrt"
            cp "$sysroot/lib/$cxxa" "$cxxrt/$cxxa"
            echo "    clade stage: filled cxx-rt/$cxxa from the local stage2 sysroot (#156)"
        fi
        if [[ ! -f "$cxxrt/$cxxa" ]]; then
            echo "==> stage_clade: $cxxrt/$cxxa is MISSING -- the GL/C++ link" >&2
            echo "    will fail on -l${cxxa#lib}. Pull it from the builder's" >&2
            echo "    stage2 sysroot (fetch-set gap, #156); refusing to stage" >&2
            echo "    a toolchain that cannot link its own language." >&2
            exit 1
        fi
        cp "$cxxrt/$cxxa" "$stage/sysroot/lib/$cxxa"
    done
    echo "    clade stage: $(du -sh "$stage" | cut -f1) -- bin: $(ls "$stage/bin" | tr '\n' ' ')"
}

stage_storm() {
    # Clade CL-5 (docs/LLVM-DESIGN.md section 12, the CL-5 row) -- assemble
    # build/storm/stage/, the /storm tree baked into the pool alongside /clade.
    # This is the BUILD STORM's payload: a real project's real sources plus a
    # generated Makefile, so the device toolchain can be driven by GNU make
    # under -jN exactly as a developer would drive it.
    #
    # The project is GNU make itself. Three reasons it beats a fresh vendored
    # tree (zlib was the charter's first sketch):
    #   1. It is ALREADY Thylacine-configured -- usr/ports/gnumake/config.h is
    #      the hand-derived autoconf output, so the storm needs no ./configure
    #      (Thylacine has no POSIX shell, so a configure script cannot run).
    #   2. The build is SELF-REFERENTIAL: /bin/make (cross-built on the host)
    #      builds a new make from source, and the result is an executable we
    #      can RUN. "It completed" is a weak proof; "the artifact it produced
    #      runs and reports its own version" is a strong one.
    #   3. Zero new vendoring, and the object census is shared with
    #      build_gnumake, so the storm builds exactly what the host build does.
    #
    # Recipes are SHELL-FREE by construction (CL-1c-2's F4 seam: Thylacine has
    # no /bin/sh, so make must take its no-shell fast path). GNU make's
    # metachar set is "#;\"*?[]&|<>(){}$`^~!" (src/job.c sh_chars_sh) -- note
    # the double quote, which is why LIBDIR/INCLUDEDIR/LOCALEDIR move from
    # -D'"..."' flags into a generated -include header instead.
    local sysroot="$BUILD_DIR/sysroot"
    local stage="$BUILD_DIR/storm/stage"
    local mk="$stage/gnumake"

    prepare_gnumake_src "$mk"

    # The three path macros the host cross-build passes as -DFOO='"..."'.
    # A quoted -D would drag every recipe onto the (nonexistent) shell.
    cat > "$mk/src/storm-defs.h" <<'EOF'
/* Generated by tools/build.sh stage_storm (Clade CL-5).
 * The host cross-build passes these as -DLIBDIR='"/usr/lib"' etc; a quoted
 * -D contains a double quote, which is in GNU make's shell-metachar set and
 * would force every recipe onto a shell Thylacine does not have. Same
 * values, delivered via -include. */
#ifndef LIBDIR
#define LIBDIR "/usr/lib"
#endif
#ifndef INCLUDEDIR
#define INCLUDEDIR "/usr/include"
#endif
#ifndef LOCALEDIR
#define LOCALEDIR "/usr/share/locale"
#endif
EOF

    # Generate the Makefile. Absolute on-device paths throughout (CL-1c-2:
    # Thylacine has no cwd-relative recipe resolution in make's spawn path).
    local mkf="$stage/Makefile"
    {
        echo "# Generated by tools/build.sh stage_storm (Clade CL-5) -- do not edit."
        echo "# The on-device build storm: GNU make 4.4.1 builds itself with the"
        echo "# device clang, under \`make -jN\`. Every recipe is shell-free."
        echo
        echo "CC = /clade/bin/clang"
        echo "S  = /storm/gnumake/src"
        echo "L  = /storm/gnumake/lib"
        echo "O  = /storm/out"
        echo "CFLAGS = -march=armv8-a -moutline-atomics -nostdlibinc \\"
        echo "         -isystem /clade/sysroot/include \\"
        echo "         -D_GNU_SOURCE=1 -DHAVE_CONFIG_H \\"
        echo "         -include /storm/gnumake/src/storm-defs.h \\"
        echo "         -I/storm/gnumake/src -I/storm/gnumake/lib \\"
        echo "         -std=gnu11 -O2 -fno-pic -fno-stack-protector"
        echo "LDFLAGS = --sysroot=/clade/sysroot"
        echo
        # Conservative header dependency: every object depends on every header
        # in the tree. That is what a hand-written Makefile without a depfile
        # generator does, it is always CORRECT (over-approximate, never stale),
        # and it makes make do real dependency work -- ~35 x 40 stats, which
        # exercises the FS path as well as the compiler.
        printf 'HDRS ='
        local h
        for h in "$mk/src"/*.h; do printf ' $(S)/%s' "$(basename "$h")"; done
        for h in "$mk/lib"/*.h; do printf ' $(L)/%s' "$(basename "$h")"; done
        printf '\n\n'

        local objs=() f
        for f in "${GNUMAKE_SRC_OBJS[@]}"; do objs+=( "\$(O)/src_$f.o" ); done
        for f in "${GNUMAKE_LIB_OBJS[@]}"; do objs+=( "\$(O)/lib_$f.o" ); done

        echo "OBJS = ${objs[*]}"
        echo
        echo "all: \$(O)/make"
        echo
        for f in "${GNUMAKE_SRC_OBJS[@]}"; do
            echo "\$(O)/src_$f.o: \$(S)/$f.c \$(HDRS)"
            printf '\t$(CC) $(CFLAGS) -c $(S)/%s.c -o $(O)/src_%s.o\n' "$f" "$f"
        done
        for f in "${GNUMAKE_LIB_OBJS[@]}"; do
            echo "\$(O)/lib_$f.o: \$(L)/$f.c \$(HDRS)"
            printf '\t$(CC) $(CFLAGS) -c $(L)/%s.c -o $(O)/lib_%s.o\n' "$f" "$f"
        done
        echo
        echo "\$(O)/make: \$(OBJS)"
        printf '\t$(CC) $(LDFLAGS) -o $(O)/make $(OBJS)\n'
    } > "$mkf"

    local nobj=$(( ${#GNUMAKE_SRC_OBJS[@]} + ${#GNUMAKE_LIB_OBJS[@]} ))
    echo "==> storm stage: $stage -- GNU make 4.4.1, $nobj objects ($(du -sh "$stage" | cut -f1))"
}

build_disk() {
    # P4-Ic5b2 / P4-Ic7: deterministic raw disk image backing QEMU's
    # virtio-blk-device.
    #
    # Layout (mirrored verbatim in tools/mkdisk.py + the userspace
    # verifier in usr/virtio-blk-rw/src/main.rs):
    #   - sector 0  : bytes [0..16) = "THYLACINE-DISK-1" + zeros.
    #                 P4-Ic5b2's virtio-blk-probe verifies sector 0.
    #   - sector k>0: bytes [0..512) = pattern_a(k), the per-sector
    #                 LCG-A stream. P4-Ic7's virtio-blk-rw verifies a
    #                 prefix of sectors and writes a distinct pattern_b
    #                 to a non-overlapping region.
    #
    # Only pattern_A is mirrored here -- it is BAKED into the image, so it must
    # stay deterministic. pattern_B is NOT: since #87 the verifier freshens its
    # seed per boot with a CNTVCT-derived nonce, so a previous boot's residue
    # cannot satisfy its write->readback check. Do not "restore" a pattern_B
    # mirror into mkdisk.py -- that would re-disarm the write proof.
    #
    # Size (via THYLACINE_DISK_SIZE, default 16M):
    #   - 16M default = ample multi-sector range without slowing
    #     `tools/test.sh` (mkdisk.py runtime <500ms).
    #   - Stress (ROADMAP §6.2 exit criterion = read 1 GiB + write 1 GiB
    #     + verify bit-exact): THYLACINE_DISK_SIZE=1G tools/build.sh kernel
    #     + THYLACINE_DISK_SIZE=1G BOOT_TIMEOUT=120 tools/test.sh.
    #     mkdisk.py runtime ~30s for 1 GiB.
    local disk="$BUILD_DIR/disk.img"
    local size_spec="${THYLACINE_DISK_SIZE:-16M}"
    # Parse units (M = MiB, G = GiB). Bytes-only if no suffix.
    local size_bytes
    case "$size_spec" in
        *M) size_bytes=$(( ${size_spec%M} * 1024 * 1024 )) ;;
        *G) size_bytes=$(( ${size_spec%G} * 1024 * 1024 * 1024 )) ;;
        *K) size_bytes=$(( ${size_spec%K} * 1024 )) ;;
        *)  size_bytes="$size_spec" ;;
    esac
    echo "==> Building disk image: $disk (THYLACINE_DISK_SIZE=$size_spec → $size_bytes bytes)"
    mkdir -p "$BUILD_DIR"
    python3 "$REPO_ROOT/tools/mkdisk.py" "$disk" "$size_bytes"
    local actual_size
    actual_size="$(wc -c < "$disk" | tr -d ' ')"
    if [[ "$actual_size" != "$size_bytes" ]]; then
        echo "    ERROR: size mismatch (wanted $size_bytes, got $actual_size)" >&2
        exit 1
    fi
    local readback
    readback="$(head -c 16 "$disk")"
    if [[ "$readback" != "THYLACINE-DISK-1" ]]; then
        echo "    ERROR: block 0 signature mismatch (got '$readback')" >&2
        exit 1
    fi
    echo "    block 0 signature: '$readback' (16 bytes)"
    echo "    size: $actual_size bytes"
    ledger "disk.img: REBUILT"
}

build_all() {
    # `all` is an ALIAS for `kernel`: build_kernel pulls in userspace +
    # pouch-progs + stratumd + pool-fixture + ramfs + disk internally (and
    # auto-rebuilds the pouch sysroot if a patch is newer than libc.a). The
    # end-of-run SUMMARY reports exactly what was (re)built vs reused.
    build_kernel
}

build_quake_host() {
    # Task #52 (ls-gfx-mp): a HOST-native (macOS/arm64) tyr-quake from the
    # same pruned-pristine vendored tree, run `-dedicated` as the multiplayer
    # peer the guest connects to over slirp. Explicit-target ONLY (never part
    # of `all` -- it needs brew sdl2 host-side; the mp scenario SKIPs when
    # build/quake/host/tyr-quake is absent, so the suite stays green on hosts
    # without it).
    local hq_src="$BUILD_DIR/quake/host-src"
    local hq_bin="$BUILD_DIR/quake/host"
    local tq_vendor="$REPO_ROOT/third_party/tyrquake"
    if ! command -v sdl2-config >/dev/null 2>&1; then
        echo "==> quake-host: sdl2-config not found (brew install sdl2)" >&2
        exit 1
    fi
    rm -rf "$hq_src"
    mkdir -p "$hq_src" "$hq_bin"
    cp -R "$tq_vendor/." "$hq_src/"
    # The pruned icons/ + the upstream-GENERATED icon header: satisfy the
    # Makefile's rule graph (a backdated png prerequisite + a fresh stub
    # header) instead of bypassing it -- the build_tyrquake stub, host-shaped.
    mkdir -p "$hq_src/icons" "$hq_src/build/include"
    touch -t 200001010000 "$hq_src/icons/tyrquake-1024x1024.png"
    printf 'static const unsigned char MagickImage[] = { 0 };\n' \
        > "$hq_src/build/include/tyrquake_icon_128.h"
    # The Makefile's darwin branch hardcodes /Library/Frameworks/SDL2; feed
    # it brew's sdl2-config instead.
    make -C "$hq_src" -j"$(sysctl -n hw.ncpu 2>/dev/null || echo 4)" \
        bin/tyr-quake \
        SDL_CFLAGS="$(sdl2-config --cflags) -DDISABLE_ICON" \
        SDL_LFLAGS="$(sdl2-config --libs)" > "$hq_src/build-host.log" 2>&1 \
        || { tail -20 "$hq_src/build-host.log" >&2; exit 1; }
    cp "$hq_src/bin/tyr-quake" "$hq_bin/tyr-quake"
    echo "==> quake-host: $hq_bin/tyr-quake ($(file -b "$hq_bin/tyr-quake" | cut -d, -f1-2))"
}

clean() {
    echo "==> Removing $BUILD_DIR"
    rm -rf "$BUILD_DIR"
}

# The patch series is validated BEFORE any target runs, because `patch` cannot
# be trusted to complain: a hunk header that promises fewer new lines than the
# body holds makes it apply the first d and DISCARD the rest -- silently,
# exit 0, no .rej. A patch that "applied cleanly" and is missing its last line
# is indistinguishable from a correct one until something downstream notices,
# and downstream may never notice if the dropped line was a guard rather than a
# definition.
#
# Here rather than beside each `patch` loop because there are several of them
# (sysroot, sdl2, tyrquake, the llvm/mesa ports) and the #101 lesson is to
# verify at ONE chokepoint instead of copying a check into every caller.
# ~50 ms for 281 hunks, so it is unconditional. Found by having the mechanism
# eat a function definition out of the tyrquake port patch.
python3 "$REPO_ROOT/tools/check-patch-hunks.py" \
    || { echo "==> patch-hunk check FAILED -- a hunk would apply INCOMPLETE" >&2
         exit 1; }

# The SYS_SPAWN_FULL_ARGV argument block crosses the syscall boundary as raw
# bytes, and every userspace copy of struct sys_spawn_args pins itself to a
# literal size, not to the kernel: a copy left behind when the kernel grows
# passes its own assert while the kernel reads past it (#100, and the go fork
# again at the birth hold). Every copy -- libt, libthyla-rs, the pouch patch,
# the go fork when present -- is compared with the kernel header field by
# field, before any target, since each target builds a different copy. The
# check proves it can fail before it passes. Sub-second, fatal, no skip switch.
GOFORK="$GOFORK" python3 "$REPO_ROOT/tools/check-spawn-args-mirrors.py" \
    || { echo "==> spawn-args mirror check FAILED -- a copy of struct" >&2
         echo "    sys_spawn_args does not match kernel/include/thylacine/syscall.h" >&2
         exit 1; }

# Every member of a flag word (proc_flags, the spawn words, the walk-create
# mode word, the 9P attach flags, the mount flags) must own its bits. A flag's
# _Static_assert names the flags its author knew, so two branches can take the
# same free bit and both compile -- it happened in proc_flags, at bit 22. This
# check derives each set from its header instead, and proves it can fail before
# it passes. Sub-second, fatal, no skip switch.
python3 "$REPO_ROOT/tools/check-flag-words.py" \
    || { echo "==> flag-word check FAILED -- two defines share a bit of one flag" >&2
         echo "    word, or the check could not verify itself (see above)" >&2
         exit 1; }

# What says of an image that it does not name its builder is shown one that does, and so is the
# way that each file takes into the pool, before a build rests on either.
[[ "$target" == clean ]] || { python3 "$REPO_ROOT/tools/check-builder-paths.py" --self-test \
        && python3 "$REPO_ROOT/tools/people-image.py" --self-test && python3 "$REPO_ROOT/tools/test-builder-paths.py"; } \
    || { echo "==> the look at what goes into an image FAILED its own test (above)" >&2; exit 1; }

# The free-space floor, before any target writes; `clean` frees space.
[[ "$target" == clean ]] || disk_floor_check "target '$target'"

# A target that always builds stratumd refuses a source that is not Stratum's tree
# here, before the kernel and userspace steps run (and before a sysroot rebuild can
# empty build/pouch) for a build that cannot finish. `pool` refuses on its own path,
# which PRESERVE skips.
case "$target" in
    kernel|all|stratumd) stratum_src_ok "$(stratum_src_dir)" build.sh || exit 1 ;;
esac

# The memory-protection bits cross the syscall boundary as raw values, and each
# userspace mirror pins its own literals rather than deriving them: a bit added
# kernel-side without its mirror leaves the two sides silently disagreeing. This
# tree has already had two branches' flag _Static_asserts each miss the other's
# bit, which is why the check DERIVES both sides from the headers instead of
# matching a name list -- a guard pinned to a name is re-pointed by hand and goes
# stale; a derived one cannot. --expect-unmirrored pins today's deliberate
# absences (the VMA_PROT_RW and VMA_PROT_RX composites in both mirrors, and
# BURROW_PROT_EXEC in libthyla-rs) so a NEW absence fails instead of quietly
# joining them. Sub-second, fatal, no skip switch.
python3 "$REPO_ROOT/tools/check-prot-mirror.py" --expect-unmirrored 5 \
    || { echo "==> prot-mirror check FAILED -- a kernel prot bit and its" >&2
         echo "    userspace mirror disagree, or a new kernel bit has no mirror" >&2
         exit 1; }

# The host boundary checkers: each tools/test-<name>.py compiles the code it
# names from this tree, tools/host-tests/<name>.c beside it with mocked owners,
# and runs it under ASan and UBSan at -O0 and -O2; the native ones also pin
# the syscall numbers in every mirror and the phenotype's collision asserts.
# Nothing ran them until 2026-10-19, so a renumbered mirror could drift with
# every build green. Runs the named drivers in parallel, each into a fresh
# <root>/<name>; --musl hands the Pouch drivers the patched musl tree. The
# mutant legs, which prove each checker still refuses its defect, run in
# tools/test-host-boundaries.sh.
host_boundary_check() {
    local root="$1"; shift
    local musl=""
    if [[ "${1:-}" == --musl ]]; then musl="$2"; shift 2; fi
    (( $# )) || { echo "==> host boundary check: no checker named for $root" >&2; return 1; }
    rm -rf "$root"; mkdir -p "$root"
    # macOS scans each new executable once, one at a time: measured with a trivial binary, 2 ms for
    # the same binary, 159 ms for a fresh copy, 4.4 s with 27 at once and 9.4 s for fresh links, all
    # before its first instruction. Every leg links fresh binaries, and a stall that long eats a
    # fixture's own run timeout, so more drivers at once buy nothing and turn the gate red.
    local jobs_max=8
    local name i usage args rc=0 pids=() names=()
    for name in "$@"; do
        while [[ "$(jobs -rp | wc -l)" -ge "$jobs_max" ]]; do sleep 0.2; done
        # The two conventions the tree's checkers use, told apart by the driver's own
        # usage: a --logs directory, or a positional output and a compiler.
        usage="$(COLUMNS=10000 python3 "$REPO_ROOT/tools/test-$name.py" --help | head -n 1)"
        if [[ "$usage" == *"--logs "* ]]; then
            args=(--logs "$root/$name")
            [[ "$usage" == *"--sanitize"* ]] && args+=(--sanitize)
            python3 "$REPO_ROOT/tools/test-$name.py" "${args[@]}" > "$root/$name.log" 2>&1 &
        elif [[ -n "$musl" ]]; then
            python3 "$REPO_ROOT/tools/test-$name.py" "$musl" "$root/$name" \
                --cc "$LLVM_PREFIX/bin/clang" > "$root/$name.log" 2>&1 &
        else
            python3 "$REPO_ROOT/tools/test-$name.py" "$root/$name" \
                --cc "$LLVM_PREFIX/bin/clang" > "$root/$name.log" 2>&1 &
        fi
        pids+=("$!"); names+=("$name")
    done
    for i in "${!pids[@]}"; do
        if ! wait "${pids[$i]}"; then
            echo "==> host boundary check FAILED: tools/test-${names[$i]}.py" >&2
            echo "    (log: $root/${names[$i]}.log)" >&2
            tail -n 20 "$root/${names[$i]}.log" >&2
            rc=1
        fi
    done
    return "$rc"
}

# The checkers are derived as tools/test-host-boundaries.sh derives them: every
# tools/host-tests/<name>.c, with its driver, and the ones whose usage names a
# musl tree are Pouch's. A hand list of names here could miss a new checker
# with every build green.
HOST_BOUNDARY_NATIVE=() HOST_BOUNDARY_POUCH=()
host_boundary_sets() {
    local src name usage
    for src in "$REPO_ROOT"/tools/host-tests/*.c; do
        name="$(basename "$src" .c)"
        [[ -f "$REPO_ROOT/tools/test-$name.py" ]] \
            || { echo "==> host boundary: tools/host-tests/$name.c has no driver tools/test-$name.py" >&2; return 1; }
        usage="$(COLUMNS=10000 python3 "$REPO_ROOT/tools/test-$name.py" --help)" \
            || { echo "==> host boundary: tools/test-$name.py --help failed" >&2; return 1; }
        usage="${usage%%$'\n'*}"
        if [[ " $usage " == *" musl "* ]]; then
            HOST_BOUNDARY_POUCH+=("$name")
        else
            HOST_BOUNDARY_NATIVE+=("$name")
        fi
    done
}

# The native checkers need only this tree, so they run before any target. The
# Pouch ones need the patched musl tree, so build_sysroot runs them. Fatal, no
# skip switch.
if [[ "$target" != clean ]]; then
    host_boundary_sets || exit 1
    host_boundary_check "$BUILD_DIR/host-boundaries/native" \
        ${HOST_BOUNDARY_NATIVE[@]+"${HOST_BOUNDARY_NATIVE[@]}"} || exit 1
fi

case "$target" in
    kernel)      build_kernel      ;;
    kernel-image) build_kernel_image ;;
    ramfs)       build_ramfs       ;;
    sysroot)     build_sysroot     ;;
    pouch-progs) build_pouch_progs ;;
    rust-progs)  build_rust_progs  ;;
    sdl2)        build_sdl2        ;;
    tyrquake)    build_tyrquake    ;;
    vkquake)     build_vkquake     ;;
    dosbox-x)    build_dosbox_x    ;;
    gnumake)     build_gnumake     ;;
    libcxx)      build_libcxx      ;;
    icu)         build_icu         ;;
    lib-tests)   build_lib_tests   ;;
    codecs)      build_libwebp     ;;
    libxml2)     build_libxml2     ;;
    fonts)       build_fontconfig  ;;
    sqlite)      build_sqlite      ;;
    openssl)     build_openssl     ;;
    curl)        build_curl        ;;
    jsc)         build_jsc         ;;
    webkit)      build_webkit      ;;
    quake-host)  build_quake_host  ;;
    clade)       build_clade       ;;
    stage-clade) stage_clade       ;;
    stage-storm) stage_storm       ;;
    stratumd)    build_stratumd    ;;
    userspace)   build_userspace   ;;
    disk)        build_disk        ;;
    # The keyfile is a ramfs input: build_ramfs bakes build/fixtures/system.key
    # into the cpio at bin/system.key. Re-baking the pool regenerates that key
    # (libsodium-random per run), so the ramfs MUST be rebuilt too -- otherwise
    # the VM mounts the FRESH pool with the STALE ramfs key, stratumd derives the
    # wrong metadata key, and the first btree-node AEAD tag verify fails with
    # STM_EBADTAG ("stratumd: run failed (rc=-201)" at mount). That stale-key
    # mismatch masqueraded as a content-sensitive "AEGIS-256 corruption" for ~a
    # year; coupling the ramfs rebuild to the pool re-bake is the fix. See
    # docs/DEBUGGING-PLAYBOOK.md.
    pool)        build_stratum_pool_fixture; build_ramfs ;;
    # GOOS=thylacine Stage 1: rebuild the Go boot probe + re-bake the ramfs so the
    # new binary lands in the cpio without a full kernel rebuild.
    go-probes)   build_go_probes; build_ramfs ;;
    all)         build_all         ;;
    clean)       clean             ;;
    *)
        echo "Unknown target: $target" >&2
        echo "Valid: kernel, kernel-image, ramfs, sysroot, pouch-progs, rust-progs, sdl2, tyrquake, vkquake, dosbox-x, gnumake, libcxx, icu, lib-tests, codecs, libxml2, fonts, sqlite, openssl, curl, jsc, webkit, stratumd, userspace, disk, pool, go-probes, all, clean" >&2
        exit 1
        ;;
esac
# `clean` took the .part with build/.
if [[ -f "$record.part" ]]; then mv -f "$record.part" "$record"; fi

# --- build summary ------------------------------------------------------------
# Print EXACTLY what this invocation (re)built / reused / preserved, so a session
# reading the tail of the build output knows the resulting state without having
# to re-derive each target's internal chain. (`clean` adds nothing -> no block.)
if [[ -n "$BUILD_LEDGER" ]]; then
    echo ""
    echo "==> [build.sh] SUMMARY for target '$target' (build_type=$build_type):"
    printf '%s' "$BUILD_LEDGER"
    echo "==> [build.sh] note: a pouch ABI/patch change auto-triggers a sysroot REBUILT above"
    echo "    (any patch newer than libc.a); 'tools/build.sh clean' forces a full from-scratch rebuild."
fi
