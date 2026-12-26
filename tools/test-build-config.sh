#!/usr/bin/env bash
# tools/test-build-config.sh -- unit test for the build configurator core.
#
# DISCRIMINATION (per CLAUDE.md / the control discipline): the load-bearing tests
# below FAIL WITHOUT the fix they witness --
#   T-dev-orthogonal:  the "accounts, no tests" shape impossible in the old
#                      --production/--dev bundles (finding #1, the orthogonality).
#   T-implies:         bc_resolve must auto-raise DEV_ACCOUNTS when BOOT_PROBES=y;
#                      delete the implies rule in bc_resolve and this test fails.
#   T-precedence:      a fragment must override a preset, and --set must override
#                      a fragment; break the call-order/last-writer-wins and it fails.
#   T-export:          the map from clean symbols onto build.sh's heterogeneous
#                      knobs (incl. the TICKLESS->no_tickless INVERSION and the
#                      DEV_ACCOUNTS CMake def); a wrong mapping fails here.
#   T-emit-honored:    build/.config must record an honoured legacy env var;
#                      drop bc__export_env's write-back and it fails.
#   T-reads:           a switch that nothing reads is no switch (CHUNK_QUAKE and
#                      CHUNK_ALPINE were two: an image that said no had both).
#   T-show-writes-nothing: --show-config and a failed build leave build/.config
#                      as the last good build wrote it.
set -u
REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"
export BC_DIR_CONFIGS="configs"
# shellcheck disable=SC1091
. tools/build-config.sh

fail=0
ok()   { printf '  ok   %s\n' "$1"; }
bad()  { printf '  FAIL %s\n' "$1"; fail=1; }
eq()   { if [[ "$2" == "$3" ]]; then ok "$1 ($2)"; else bad "$1: want '$3', got '$2'"; fi; }

echo "== defaults =="
bc_reset
eq "default TESTS"        "$(bc_get TESTS)"        "n"
eq "default DEV_ACCOUNTS" "$(bc_get DEV_ACCOUNTS)" "y"
eq "default BUILD_TYPE"   "$(bc_get BUILD_TYPE)"   "debug"
eq "default CHUNK_DOSBOX"  "$(bc_get CHUNK_DOSBOX)"  "y"
eq "default CHUNK_DUKE3D"  "$(bc_get CHUNK_DUKE3D)"  "y"
eq "default CHUNK_TOMBRAIDER" "$(bc_get CHUNK_TOMBRAIDER)" "y"
eq "default DOSBOX_CPU_PRESET" "$(bc_get DOSBOX_CPU_PRESET)" "pentium"
eq "default CHUNK_WEBKIT (slow + foraged -> off)" "$(bc_get CHUNK_WEBKIT)" "n"
eq "default CHUNK_LIBTESTS (slow + foraged -> off)" "$(bc_get CHUNK_LIBTESTS)" "n"

echo "== preset: production =="
bc_reset; bc_apply_preset production
eq "prod BUILD_TYPE"    "$(bc_get BUILD_TYPE)"    "release"
eq "prod TESTS"         "$(bc_get TESTS)"         "n"
eq "prod DEV_ACCOUNTS"  "$(bc_get DEV_ACCOUNTS)"  "y"

echo "== preset: default (bare-build backward-compat: tests+probes ON) =="
bc_reset; bc_apply_preset default
eq "default preset TESTS"        "$(bc_get TESTS)"        "y"
eq "default preset BOOT_PROBES"  "$(bc_get BOOT_PROBES)"  "y"
eq "default preset DEV_ACCOUNTS" "$(bc_get DEV_ACCOUNTS)" "y"

echo "== T-dev-orthogonal: accounts WITHOUT tests (finding #1) =="
bc_reset; bc_apply_preset dev
eq "dev DEV_ACCOUNTS"   "$(bc_get DEV_ACCOUNTS)"  "y"
eq "dev BOOT_PROBES"    "$(bc_get BOOT_PROBES)"   "n"
eq "dev TESTS"          "$(bc_get TESTS)"         "n"

echo "== T-precedence: fragment overrides preset, --set overrides fragment =="
bc_reset; bc_apply_preset dev
eq "dev BUILD_TYPE (pre)" "$(bc_get BUILD_TYPE)"   "debug"
bc_apply_fragment release
eq "frag BUILD_TYPE override" "$(bc_get BUILD_TYPE)" "release"
bc_set BUILD_TYPE=debug
eq "cli BUILD_TYPE override" "$(bc_get BUILD_TYPE)" "debug"

echo "== T-retired: a profile naming KASLR or HARDENING_FULL still loads =="
# Every image has KASLR and the hardening flags, so the two symbols were retired
# (operator vote 2026-10-27). A profile the wizard wrote before still names them:
# it must load, name each one, and apply the line after them -- not abort.
tmp="$(mktemp)"; printf 'KASLR=y\nHARDENING_FULL=y\nBUILD_TYPE=release\n' > "$tmp"
bc_reset; bc_load_file "$tmp" 2> "$tmp.err"; rc=$?
eq "stale profile loads" "$rc" "0"
eq "stale profile: the line after the retired ones applies" "$(bc_get BUILD_TYPE)" "release"
if grep -q "unknown symbol 'KASLR'" "$tmp.err" && grep -q "unknown symbol 'HARDENING_FULL'" "$tmp.err"; then
    ok "stale profile: each retired symbol is named"; else bad "stale profile: each retired symbol is named"; fi
# ... and the file holding it, so the operator knows which profile to edit.
if grep -q -F "$tmp: ignoring 'KASLR=y'" "$tmp.err"; then
    ok "stale profile: the file and its line are named"; else bad "stale profile: the file and its line are named"; fi
rm -f "$tmp" "$tmp.err"
# Every shipped preset and fragment loads without a warning: a key the schema
# no longer has would be dropped on every build that names the file.
for cfg in "$BC_DIR_CONFIGS"/*.config "$BC_DIR_CONFIGS"/fragments/*.config; do
    bc_reset; w="$(bc_load_file "$cfg" 2>&1 >/dev/null)"
    eq "${cfg#"$BC_DIR_CONFIGS"/} loads without a warning" "$w" ""
done

# An export stays in the environment of this test, and wins over the next preset.
forget() { local m; for m in "${BC_MAP[@]}"; do [[ "$m" != env:* ]] || unset "${m#env:}"; done; }

echo "== T-pool-size: a size in M or G, up to 1024G, and nothing else =="
eval "$(sed -n '/^pool_size_mb() {/,/^}/p' "$REPO_ROOT/tools/build.sh")"
for with in 64G:65536 3072M:3072 1M:1 1024G:1048576; do
    eq "pool size ${with%%:*}" "$(pool_size_mb "${with%%:*}" 2>&1)" "${with#*:}"
done
for with in "" 0G 064G 64 64g 64GB 1T -1G 1.5G 1025G 9999999G "64G M"; do
    if said="$(pool_size_mb "$with" 2>/dev/null)"; then bad "pool size '$with' is taken for $said"; else ok "pool size '$with' is refused"; fi
done

echo "== T-implies: BOOT_PROBES=y auto-raises DEV_ACCOUNTS =="
bc_reset; bc_set BOOT_PROBES=y; bc_set DEV_ACCOUNTS=n
eq "pre-resolve DEV_ACCOUNTS" "$(bc_get DEV_ACCOUNTS)" "n"
bc_resolve 2>/dev/null
eq "post-resolve DEV_ACCOUNTS" "$(bc_get DEV_ACCOUNTS)" "y"

echo "== T-excludes: FIRST_START=y is refused with anything that is not for people, and takes no other value =="
eq "default FIRST_START" "$(bc_reset; bc_get FIRST_START)" "n"
for_people() { local n; bc_reset; bc_set FIRST_START=y; for n in $BC_NOT_FOR_PEOPLE; do bc_set "$n=n"; done; }
for with in DEV_ACCOUNTS BOOT_PROBES TESTS TEST_LEVERS READINESS_QUAL PRIVATE_ASYNC_QUAL HALCYON_CONSOLE HALCYON_INTERACTION_QUALIFICATION CHUNK_GITNET \
            CHUNK_GITWF CHUNK_ALPINE CHUNK_QUAKE CHUNK_DUKE3D CHUNK_TOMBRAIDER CHUNK_CLADE CHUNK_CHASE_W2 CHUNK_WEBKIT CHUNK_LIBTESTS CHUNK_AURORA_CFG; do
    for_people; bc_set "$with=y"
    said="$(bc_resolve 2>&1)" && bad "FIRST_START=y passes with $with" || case "$said" in
        *" $with=n too"*|*" $with=n "*) ok "refused with $with, which it names" ;;
        *) bad "refused with $with, but it says: $said" ;;
    esac
done
for_people
bc_set SANITIZE=ubsan
said="$(bc_resolve 2>&1)" && bad "FIRST_START=y passes with a sanitizer's kernel" || case "$said" in
    *" it needs SANITIZE=none too"*) ok "refused with a sanitizer's kernel" ;;
    *) bad "refused with a sanitizer's kernel, but it says: $said" ;;
esac
for_people
if bc_resolve 2>/dev/null; then ok "alone it passes"; else bad "FIRST_START=y is refused alone"; fi
first_start=""; bc_export
eq "export first_start" "$first_start" "ON"
# The environment is heard behind bc_resolve, and wins: what it turns back on is refused there.
for with in THYLACINE_HALCYON:HALCYON_CONSOLE THYLACINE_TEST_LEVERS:TEST_LEVERS THYLACINE_BAKE_GITNET:CHUNK_GITNET THYLACINE_BAKE_DUKE3D:CHUNK_DUKE3D; do
    for_people; bc_resolve
    said="$(export "${with%%:*}=1"; bc_export 2>&1)" && bad "FIRST_START=y passes with ${with%%:*}=1 in the environment" || case "$said" in
        *" ${with#*:}=n too"*) ok "refused with ${with%%:*}=1 in the environment" ;;
        *) bad "refused with ${with%%:*}=1, but it says: $said" ;;
    esac
done
# The preset is that image, whole: it needs no other word, and every switch that is not for people is written out in it.
bc_reset; bc_apply_preset people
if bc_resolve 2>/dev/null; then ok "the preset people passes"; else bad "the preset people is refused: $(bc_not_for_people)"; fi
eq "the preset people: FIRST_START" "$(bc_get FIRST_START)" "y"
eq "the preset people: what a person sees after the login" "$(bc_get HALCYON_SESSION)" "y"
eq "the preset people: POOL_SIZE" "$(bc_get POOL_SIZE)" "64G"
for n in $BC_NOT_FOR_PEOPLE; do
    if grep -qx "$n=n" "$BC_DIR_CONFIGS/people.config"; then ok "the preset people says $n=n"; else bad "the preset people does not say $n=n"; fi
done
said_of() { local f; f="$(mktemp)"; echo x > "$f"; bc_say_whom "$f"; cut -d' ' -f1 "$f.for" | head -1; rm -f "$f" "$f.for"; }
for_people
eq "what is made says that it is for people" "$(said_of)" "people"
bc__set_raw HALCYON_CONSOLE y
eq "and with a switch on that it is not" "$(said_of)" "developer"
for_people; bc__set_raw SANITIZE ubsan
eq "nor with a sanitizer's kernel" "$(said_of)" "developer"
bc_reset
eq "and so without FIRST_START" "$(said_of)" "developer"
# And what it is made of. A tree that is another by then than when the build began is no commit's.
tree="$(mktemp -d)"; mkdir "$tree/tools"; cp tools/source-commit.sh "$tree/tools/"
made() { ( REPO_ROOT="$1"; BC_SOURCES="${2:-}"; stratum_src_dir() { echo "$tree/none"; }; bc_sources | tr '\n' ' ' ); }
eq "a copy names no commit" "$(made "$tree")" "thylacine none stratum none "
( cd "$tree" && git init -q . && git add . && git -c user.name=n -c user.email=n@example.org commit -qm one ) > /dev/null 2>&1
head="$(git -C "$tree" rev-parse HEAD)"
eq "a tree names its commit" "$(made "$tree" "thylacine $head")" "thylacine $head stratum none "
eq "one that has moved since names none" "$(made "$tree" "thylacine ${head//[0-9]/a}")" "thylacine $head-dirty stratum none "
rm -rf "${tree:?}"

echo "== T-needs: CHUNK_DOSBOX=n LOWERS the games (never raises the emulator back) =="
bc_reset; bc_set CHUNK_DOSBOX=n
eq "pre-resolve CHUNK_DUKE3D"     "$(bc_get CHUNK_DUKE3D)"     "y"
bc_resolve 2>/dev/null
eq "post-resolve CHUNK_DOSBOX stays n" "$(bc_get CHUNK_DOSBOX)" "n"
eq "post-resolve CHUNK_DUKE3D"     "$(bc_get CHUNK_DUKE3D)"     "n"
eq "post-resolve CHUNK_TOMBRAIDER" "$(bc_get CHUNK_TOMBRAIDER)" "n"
bc_reset; bc_set CHUNK_DOSBOX=y; bc_resolve 2>/dev/null    # the control: emulator on -> untouched
eq "control: DOSBOX=y keeps CHUNK_DUKE3D" "$(bc_get CHUNK_DUKE3D)" "y"

echo "== validation: bad value + unknown symbol rejected =="
bc_reset
if bc_set TESTS=maybe 2>/dev/null; then bad "bad value accepted"; else ok "bad value rejected"; fi
if bc_set DOSBOX_CPU_PRESET=turbo 2>/dev/null; then bad "bad preset accepted"; else ok "bad preset (turbo) rejected"; fi
if bc_set DOSBOX_CPU_PRESET=486 2>/dev/null; then ok "preset 486 accepted"; else bad "preset 486 rejected"; fi
if bc_set_one BOGUS y 2>/dev/null; then bad "unknown symbol accepted"; else ok "unknown symbol rejected"; fi

echo "== T-export: symbols -> build.sh knobs (incl. TICKLESS inversion + DEV_ACCOUNTS) =="
build_type=""; kernel_tests=""; boot_probes=""
sanitize="__unset__"; no_tickless=""; dev_accounts=""; private_async_qual=""; extra_cmake_args=()
unset THYLACINE_BAKE_GOROOT THYLACINE_BAKE_CLADE THYLACINE_BAKE_DOSBOX THYLACINE_BAKE_DUKE3D THYLACINE_BAKE_TOMBRAIDER THYLACINE_DOSBOX_CPU_PRESET THYLACINE_BAKE_WEBKIT THYLACINE_BAKE_QUAKE THYLACINE_BAKE_ALPINE 2>/dev/null || true
bc_reset; bc_apply_preset production; bc_resolve 2>/dev/null; bc_export
eq "export THYLACINE_BAKE_WEBKIT (n -> 0)" "${THYLACINE_BAKE_WEBKIT:-}" "0"
eq "export build_type"    "$build_type"    "Release"
eq "export kernel_tests"  "$kernel_tests"  "OFF"
eq "export boot_probes"   "$boot_probes"   "OFF"
eq "export sanitize (none->empty)" "$sanitize" ""
eq "export no_tickless (TICKLESS=y -> OFF)" "$no_tickless" "OFF"
eq "export dev_accounts (DEV_ACCOUNTS=y -> ON)" "$dev_accounts" "ON"
eq "export private_async_qual (n by default -> OFF)" "$private_async_qual" "OFF"
eq "export THYLACINE_BAKE_GOROOT" "${THYLACINE_BAKE_GOROOT:-}" "1"
eq "export THYLACINE_BAKE_CLADE"  "${THYLACINE_BAKE_CLADE:-}"  "0"
eq "export THYLACINE_BAKE_DOSBOX (y -> 1)" "${THYLACINE_BAKE_DOSBOX:-}" "1"
eq "export THYLACINE_BAKE_TOMBRAIDER (y -> 1)" "${THYLACINE_BAKE_TOMBRAIDER:-}" "1"
eq "export THYLACINE_DOSBOX_CPU_PRESET (choice -> raw)" "${THYLACINE_DOSBOX_CPU_PRESET:-}" "pentium"
eq "export THYLACINE_BAKE_QUAKE (y -> 1)" "${THYLACINE_BAKE_QUAKE:-}" "1"
eq "export THYLACINE_BAKE_ALPINE (y -> 1)" "${THYLACINE_BAKE_ALPINE:-}" "1"
unset THYLACINE_BAKE_QUAKE THYLACINE_BAKE_ALPINE
bc_reset; bc_apply_preset production; bc_set CHUNK_QUAKE=n; bc_set CHUNK_ALPINE=n; bc_resolve 2>/dev/null; bc_export
eq "export THYLACINE_BAKE_QUAKE (n -> 0)" "${THYLACINE_BAKE_QUAKE:-}" "0"
eq "export THYLACINE_BAKE_ALPINE (n -> 0)" "${THYLACINE_BAKE_ALPINE:-}" "0"
unset THYLACINE_BAKE_QUAKE THYLACINE_BAKE_ALPINE

echo "== T-reads: something in tools/ reads each variable that a symbol exports =="
for i in "${!BC_NAME[@]}"; do
    [[ "${BC_MAP[$i]}" == env:* ]] || continue
    v="${BC_MAP[$i]#env:}"
    readers="$(grep -lE '\$\{?'"$v"'([^A-Z0-9_]|$)|environ.*'"$v"'([^A-Z0-9_]|$)' tools/*.sh tools/*.py 2>/dev/null \
        | grep -vE '^tools/(build-config|configure|test-[a-z-]*)\.sh$' | tr '\n' ' ')"
    if [[ -n "$readers" ]]; then ok "$v is read ($readers)"; else bad "nobody reads $v (${BC_NAME[$i]})"; fi
done

echo "== T-honor-env: a pre-set legacy env var is honored (D-b transition shim) =="
export THYLACINE_BAKE_CLADE=1                       # production sets CLADE=n (-> 0)
bc_reset; bc_apply_preset production; bc_export
eq "honor pre-set THYLACINE_BAKE_CLADE" "${THYLACINE_BAKE_CLADE:-}" "1"
unset THYLACINE_BAKE_CLADE

echo "== T-emit-honored: build/.config records the honoured value, not the one it overrode =="
# Fails without bc__export_env's write-back: the shim honoured the var while the
# record kept the preset's n (a CLADE=1 bake once wrote 'CHUNK_CLADE = n').
emitted() { sed -n "s/^$1 *= *\([^ ]*\).*/\1/p" "$2"; }
tmp="$(mktemp)"
export THYLACINE_BAKE_CLADE=1
bc_reset; bc_apply_preset production; bc_resolve 2>/dev/null; bc_export; bc_emit_config "$tmp"
eq "emit an honoured bool (1 -> y)" "$(emitted CHUNK_CLADE "$tmp")" "y"
export THYLACINE_BAKE_CLADE=yes
bc_reset; bc_apply_preset production; bc_resolve 2>/dev/null; bc_export; bc_emit_config "$tmp"
eq "emit a malformed honoured value as itself" "$(emitted CHUNK_CLADE "$tmp")" "yes"
unset THYLACINE_BAKE_CLADE
bc_reset; bc_apply_preset production; bc_resolve 2>/dev/null; bc_export; bc_emit_config "$tmp"
eq "emit with no var set (control): the preset's n" "$(emitted CHUNK_CLADE "$tmp")" "n"
unset THYLACINE_BAKE_CLADE
rm -f "$tmp"

echo "== T-show-writes-nothing: --show-config prints the config, never the record =="
# Fails while --show-config emits: it once rewrote the record of the image in
# build/ with a config no image was built from. A copy of the tree, so the real
# build/ is never at stake.
shtmp="$(mktemp -d)"
mkdir -p "$shtmp/tools" "$shtmp/build"
# Every file build.sh sources before it resolves the config comes too: a
# missing one kills the copy before --show-config, and both checks below read
# as failures of the thing they test.
cp tools/build.sh tools/build-config.sh tools/stratum-src.sh "$shtmp/tools/"
cp -R configs "$shtmp/configs"
printf 'the record of the last build\n' > "$shtmp/build/.config"
show_out="$("$shtmp/tools/build.sh" --config production --show-config 2>&1)"
eq "show leaves build/.config as the last build wrote it" "$(cat "$shtmp/build/.config")" "the record of the last build"
if grep -q '^CHUNK_CLADE ' <<<"$show_out"; then ok "show still prints the resolved config"; else bad "show still prints the resolved config"; fi
# A build that fails after resolving its config (the copy lacks the checkers the
# dispatch runs first) must leave the record too; the .part proves it got that far.
"$shtmp/tools/build.sh" nonesuch --config production >/dev/null 2>&1 && bad "the copied build failed" || ok "the copied build failed"
if [[ -f "$shtmp/build/.config.part" ]]; then ok "the failed build resolved its config (.config.part)"; else bad "the failed build resolved its config (.config.part)"; fi
eq "a failed build leaves build/.config as the last build wrote it" "$(cat "$shtmp/build/.config")" "the record of the last build"
rm -rf "${shtmp:?}"

echo "== emit: build/.config is written + grouped =="
tmp="$(mktemp)"; bc_reset; bc_apply_preset dev; bc_resolve 2>/dev/null; bc_emit_config "$tmp"
if grep -q '^DEV_ACCOUNTS' "$tmp" && grep -q '# \[compile\]' "$tmp"; then ok "emit shape"; else bad "emit shape"; fi
rm -f "$tmp"

echo "== T-display: the Halcyon axes (theme + the two levers) =="
# T-display-theme: HALCYON_THEME is a free STRING, not an enumerated choice --
# the pool bake takes every *.toml in usr/lib/halcyon/themes/, so a hard-coded
# list here would refuse a theme the bake would happily install.
bc_reset
bc_set_one HALCYON_THEME nightjar >/dev/null
eq "theme accepts a name"        "$(bc_get HALCYON_THEME)" "nightjar"
bc_set_one HALCYON_THEME some-new-theme-nobody-listed >/dev/null
eq "theme accepts an UNLISTED name" "$(bc_get HALCYON_THEME)" "some-new-theme-nobody-listed"
bc_reset
eq "theme default is empty (built-in Daylight)" "$(bc_get HALCYON_THEME)" ""

# T-display-export: the three symbols reach build.sh's env knobs. A bool maps
# to 1/0 and the string passes through raw; a wrong map fails here.
# The env must be CLEARED FIRST, and that is not tidiness: bc__export_env
# deliberately does not clobber an already-set var (the D-b transition shim),
# so an earlier bc_export in this very file leaves these set and the export
# below would silently no-op. A shared fixture generates its own bugs.
unset THYLACINE_HALCYON_THEME THYLACINE_HALCYON_SESSION THYLACINE_HALCYON
bc_reset
bc_set_one HALCYON_THEME nightjar >/dev/null
bc_set_one HALCYON_SESSION y >/dev/null
bc_export
eq "export THEME"   "${THYLACINE_HALCYON_THEME:-}"   "nightjar"
eq "export SESSION" "${THYLACINE_HALCYON_SESSION:-}" "1"
eq "export CONSOLE (untouched control)" "${THYLACINE_HALCYON:-}" "0"
unset THYLACINE_HALCYON_THEME THYLACINE_HALCYON_SESSION THYLACINE_HALCYON

# T-display-default: HALCYON IS THE DEFAULT UI (operator-directed 2026-09-09).
# A bare build.sh applies the `default` preset, so this is what a user gets.
# The CONSOLE lever must stay OFF -- it also bakes a wedge-test verb rule.
bc_reset; bc_apply_preset default
eq "default profile: session ON"  "$(bc_get HALCYON_SESSION)" "y"
eq "default profile: console OFF" "$(bc_get HALCYON_CONSOLE)" "n"

# T-display-ci: the gate image must NOT get the session lever -- 35 interactive
# scenarios log in and then drive a shell, and the lever replaces `ut` on
# /dev/cons. Pinned EXPLICITLY so a future default.config edit cannot drag the
# gate fleet along with it.
bc_reset; bc_apply_preset ci
eq "ci profile: session OFF" "$(bc_get HALCYON_SESSION)" "n"

# T-display-profile: WHICH Halcyon is drawn is a config option (2026-09-21). It
# used to be an env lever the schema did not know, so a config could select an
# Instrument THEME and still get the legacy UI -- new colours on old bezels.
# The schema default is `instrument` so a profile written before the option
# existed (it names no HALCYON_PROFILE) builds the current UI, not the old one.
bc_reset
eq "profile schema default is instrument" "$(bc_get HALCYON_PROFILE)" "instrument"
bc_reset; bc_apply_preset default
eq "default profile: the Instrument UI"   "$(bc_get HALCYON_PROFILE)" "instrument"
# The gate fleet's pre-Instrument scenarios assert the legacy literals.
bc_reset; bc_apply_preset ci
eq "ci profile: the legacy UI (pinned)"   "$(bc_get HALCYON_PROFILE)" "legacy"
# A choice, not a string: a misspelt profile must fail HERE, not bake a word
# the loader refuses one tier down at every boot.
bc_reset
if bc_set_one HALCYON_PROFILE instrumnet >/dev/null 2>&1; then
    eq "a misspelt profile is refused" "accepted" "refused"
else
    eq "a misspelt profile is refused" "refused" "refused"
fi
eq "a refused profile changes nothing" "$(bc_get HALCYON_PROFILE)" "instrument"
unset THYLACINE_HALCYON_PROFILE
bc_reset; bc_set_one HALCYON_PROFILE legacy >/dev/null; bc_export
eq "export PROFILE (choice -> raw)" "${THYLACINE_HALCYON_PROFILE:-}" "legacy"
# The caller's env still wins (bc__export_env never clobbers): this is how an
# Instrument gate overrides the ci profile's pin.
THYLACINE_HALCYON_PROFILE=instrument; export THYLACINE_HALCYON_PROFILE
bc_reset; bc_apply_preset ci; bc_export
eq "a caller-set PROFILE outranks the ci pin" "${THYLACINE_HALCYON_PROFILE:-}" "instrument"
unset THYLACINE_HALCYON_PROFILE

echo "== T-pool-cipher: the image names it; the pi fragment asks for the one without AES =="
unset THYLACINE_MKFS_CIPHER
for mc_preset in "$BC_DIR_CONFIGS"/*.config; do
    mc_name="$(basename "$mc_preset" .config)"
    bc_reset; bc_apply_preset "$mc_name"
    eq "$mc_name pool cipher" "$(bc_get MKFS_CIPHER)" "aegis256"
done
bc_reset; bc_apply_preset ci; bc_apply_fragment pi; bc_export
eq "export MKFS_CIPHER (ci with pi)" "${THYLACINE_MKFS_CIPHER:-}" "xchacha20-siv"
unset THYLACINE_MKFS_CIPHER
bc_reset
if bc_set_one MKFS_CIPHER auto >/dev/null 2>&1; then
    eq "a cipher left to the build machine is refused" "accepted" "refused"
else
    eq "a cipher left to the build machine is refused" "refused" "refused"
fi

# Explicitly nondefault: a release preset must not expose the new endpoint.
unset THYLACINE_INTERACTION_QUALIFICATION
bc_reset; bc_apply_preset production; bc_export
eq "production interaction qualification OFF" "${THYLACINE_INTERACTION_QUALIFICATION:-}" "0"
unset THYLACINE_INTERACTION_QUALIFICATION
bc_reset; bc_apply_preset default
eq "default interaction qualification OFF" "$(bc_get HALCYON_INTERACTION_QUALIFICATION)" "n"
bc_set HALCYON_INTERACTION_QUALIFICATION=y; bc_export
eq "explicit interaction qualification export" "${THYLACINE_INTERACTION_QUALIFICATION:-}" "1"
unset THYLACINE_INTERACTION_QUALIFICATION

# The private-async qualification kernel is in no preset: every one leaves it n,
# and only an explicit set turns the kernel knob ON.
for paq_preset in "$BC_DIR_CONFIGS"/*.config; do
    paq_name="$(basename "$paq_preset" .config)"
    bc_reset; bc_apply_preset "$paq_name"; bc_resolve 2>/dev/null
    eq "preset $paq_name leaves private async qualification n" "$(bc_get PRIVATE_ASYNC_QUAL)" "n"
done
bc_reset; bc_apply_preset default; bc_set PRIVATE_ASYNC_QUAL=y; bc_resolve 2>/dev/null
private_async_qual=""; bc_export
eq "explicit private async qualification -> ON" "$private_async_qual" "ON"

# The readiness probe's feature puts test hooks in every binary: in no preset, and
# exported only when set.
for rq_preset in "$BC_DIR_CONFIGS"/*.config; do
    rq_name="$(basename "$rq_preset" .config)"
    unset THYLACINE_READINESS_QUALIFICATION
    forget; bc_reset; bc_apply_preset "$rq_name"; bc_resolve 2>/dev/null; bc_export
    eq "preset $rq_name leaves readiness qualification n" "$(bc_get READINESS_QUAL)" "n"
    eq "preset $rq_name exports readiness qualification 0" "${THYLACINE_READINESS_QUALIFICATION:-}" "0"
done
unset THYLACINE_READINESS_QUALIFICATION
bc_reset; bc_apply_preset default; bc_set READINESS_QUAL=y; bc_export
eq "explicit readiness qualification export" "${THYLACINE_READINESS_QUALIFICATION:-}" "1"
unset THYLACINE_READINESS_QUALIFICATION

# The test levers (vote 136): stripped by the presets production and people only, and
# exported both ways (build.sh keys the strip on the exported value).
for tl_preset in "$BC_DIR_CONFIGS"/*.config; do
    tl_name="$(basename "$tl_preset" .config)"
    forget; bc_reset; bc_apply_preset "$tl_name"; bc_resolve 2>/dev/null; bc_export
    if [[ "$tl_name" == production || "$tl_name" == people ]]; then want_tl=n want_env=0; else want_tl=y want_env=1; fi
    eq "preset $tl_name leaves test levers $want_tl" "$(bc_get TEST_LEVERS)" "$want_tl"
    eq "preset $tl_name exports test levers $want_env" "${THYLACINE_TEST_LEVERS:-}" "$want_env"
done
unset THYLACINE_TEST_LEVERS
bc_reset; bc_apply_preset ci; bc_set TEST_LEVERS=n; bc_export
eq "explicit test levers n export" "${THYLACINE_TEST_LEVERS:-}" "0"
unset THYLACINE_TEST_LEVERS

echo
if [[ "$fail" == 0 ]]; then echo "ALL PASS"; exit 0; else echo "FAILURES"; exit 1; fi
