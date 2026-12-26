#!/usr/bin/env bash
# tools/configure.sh -- the Thylacine build wizard (guided profile creation).
#
# A host-side, interactive, LINEAR Q&A for a newcomer who knows nothing about
# Thylacine: pick a base, then walk every option grouped, each with its name +
# description + what-it-enables help, and write a named profile you then build
# with `tools/build.sh --config <name>`. Design: docs/BUILD-CONFIG-DESIGN.md 4.6.
#
# This is pure ergonomics OVER the schema + presets in tools/build-config.sh --
# it drives bc_reset/bc_apply_preset/bc_set_one/bc_resolve/bc_emit_config and
# introduces NO config semantics of its own. Named the plain `configure` on
# purpose (4.6): the standard-name-wins discipline, since the audience does not
# know the project's identity.
#
# bash 3.2 SAFE (macOS /usr/bin/env bash is 3.2.57): no associative arrays, no
# mapfile, no ${var,,}. NOT `set -e` -- interactive read-loops + the schema's
# conditional bc_* returns make it a footgun; reads guard EOF explicitly.
set -uo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GOFORK="${GOFORK:-$HOME/projects/go-thylacine}"

# The wizard reads the schema + presets from the same core build.sh uses.
# Overridable so tools/test-configure.sh can isolate reads AND writes to a temp
# dir and never touch the real configs/ (its default is the real one).
BC_DIR_CONFIGS="${BC_DIR_CONFIGS:-$REPO_ROOT/configs}"
# shellcheck disable=SC1090
. "$REPO_ROOT/tools/build-config.sh"

usage() {
    cat <<'EOF'
tools/configure.sh -- guided Thylacine build-profile creation.

  configure.sh                     interactive: pick a base, walk every option,
                                   name + write configs/<name>.config
  configure.sh --from <preset>     seed from a preset, then walk interactively
  configure.sh --edit <name>       revisit an existing configs/<name>.config
  configure.sh --defaults <name>   non-interactive: accept the seed as-is, write
                                   configs/<name>.config (combine with --from)
  configure.sh --name <name>       preset the profile name (interactive default)
  configure.sh --help

Presets: production | people | dev | everything | custom (custom = defaults, walk all).
The written profile builds with: tools/build.sh --config <name>
EOF
}

# --- human labels over the schema's terse group keys ------------------------
wz_group_title() {
    case "$1" in
        compile) echo "Compile-time shape -- what the kernel IS" ;;
        bake)    echo "Bake content -- what ships IN the image" ;;
        display) echo "Display -- which UI boots, and how it looks" ;;
        pool)    echo "Pool / disk control" ;;
        *)       echo "$1" ;;
    esac
}

wz_type_hint() {
    case "$1" in
        bool)     echo "y/n" ;;
        choice:*) printf '%s' "${1#choice:}" | tr ',' '/' ;;
        string)   echo "text" ;;
        *)        echo "$1" ;;
    esac
}

# --- live constraints (4.6 step 3) ------------------------------------------
# There are two. BOOT_PROBES=y implies DEV_ACCOUNTS=y (the boot-test ladder
# authenticates the dev accounts, so it cannot run without them), and FIRST_START=y
# goes with nothing that BC_NOT_FOR_PEOPLE names and with no sanitizer: what is asked before
# it pins it, and it pins what is asked after it. Mirrors the
# authoritative enforcement in bc_resolve -- the wizard announces + pins it live
# so the newcomer sees WHY, rather than being silently overridden at resolve.
wz_forced_value() {
    case "$1" in
        DEV_ACCOUNTS) [[ "$(bc_get BOOT_PROBES)" == y ]] && echo y ;;
        FIRST_START)  [[ "$(bc_get DEV_ACCOUNTS)$(bc_get BOOT_PROBES)$(bc_get TESTS)" != nnn ]] && echo n ;;
        SANITIZE)     [[ "$(bc_get FIRST_START)" == y ]] && echo none ;;
        *) [[ "$(bc_get FIRST_START)" == y && " $BC_NOT_FOR_PEOPLE " == *" $1 "* ]] && echo n ;;
    esac
    return 0
}
wz_forced_reason() {
    case "$1" in
        DEV_ACCOUNTS) echo "BOOT_PROBES=y requires it" ;;
        FIRST_START)  echo "y needs DEV_ACCOUNTS=n, BOOT_PROBES=n and TESTS=n" ;;
        *)            echo "FIRST_START=y goes without it" ;;
    esac
}
wz_after_set() {
    # Announce the implication whenever BOOT_PROBES is SELECTED y -- not only when
    # DEV_ACCOUNTS happened to be off (its default is y, so the guarded form would
    # stay silent in a from-defaults walk, hiding the constraint the newcomer needs
    # to see). The pin at the DEV_ACCOUNTS prompt reinforces it; bc_resolve is the
    # authoritative enforcer either way.
    if [[ "$1" == BOOT_PROBES && "$(bc_get BOOT_PROBES)" == y ]]; then
        [[ "$(bc_get DEV_ACCOUNTS)" == n ]] && bc__set_raw DEV_ACCOUNTS y
        printf '    -> enables DEV_ACCOUNTS (the boot-test ladder logs in; required).\n'
    fi
}

# --- chunk-input flagging (4.6 step 4) --------------------------------------
# If an ON bake chunk's input is absent on this host, say so and name the remedy
# BEFORE the build fails on it. The forage collector is the ratified remedy
# (section 5.3, next lane); the concrete manual fallback works today. Non-fatal.
wz_chunk_absent() {   # NAME -> 0 (input absent) / 1 (present or no external input)
    case "$1" in
        CHUNK_GOROOT) [[ -x "$GOFORK/bin/go" ]] && return 1 || return 0 ;;
        CHUNK_CLADE)  [[ -d "$REPO_ROOT/build/clade/stage/bin" ]] && return 1 || return 0 ;;
        CHUNK_ALPINE)
            local t b
            t="$(ls "$REPO_ROOT/build/cache"/alpine-minirootfs-*-aarch64.tar.gz 2>/dev/null | head -1)"
            b="$(ls "$REPO_ROOT/build/cache"/busybox-static-*.apk 2>/dev/null | head -1)"
            [[ -n "$t" && -n "$b" ]] && return 1 || return 0 ;;
        *) return 1 ;;
    esac
}
wz_chunk_remedy() {
    case "$1" in
        CHUNK_GOROOT) echo "tools/forage.sh go       (or set GOFORK=/path/to/go-thylacine)" ;;
        CHUNK_CLADE)  echo "tools/forage.sh clade    (or tools/clade-keep-build.sh)" ;;
        CHUNK_ALPINE) echo "tools/forage.sh alpine   (drop the minirootfs + busybox-static apk in build/cache/)" ;;
    esac
}
wz_flag_absent_chunks() {   # -> prints warnings, returns 0 always
    local i n any=0
    for i in "${!BC_NAME[@]}"; do
        n="${BC_NAME[$i]}"
        [[ "${BC_GROUP[$i]}" == bake ]] || continue
        [[ "$(bc_get "$n")" == y ]] || continue
        if wz_chunk_absent "$n"; then
            if [[ "$any" == 0 ]]; then
                printf '\n! Some selected chunks need inputs that are ABSENT on this host:\n'; any=1
            fi
            printf '    %-16s remedy: %s\n' "$n" "$(wz_chunk_remedy "$n")"
        fi
    done
    [[ "$any" == 1 ]] && printf '    (or turn the chunk off: --set %s=n)\n' "CHUNK_X"
    return 0
}

# --- the interactive pieces --------------------------------------------------
wz_pick_preset() {
    printf '\nStart from which base?\n'
    printf '  [1] production   lean, hardened, release, loginnable (the v1.0 shape)\n'
    printf '  [2] dev          debug, loginnable, Go runtime, no tests\n'
    printf '  [3] everything   every bake chunk on, no boot tests\n'
    printf '  [4] custom       start from defaults and walk every option\n'
    printf '  [5] people       what the Mac app gives away: no owner yet, no tests, a closed list\n'
    local ans
    while true; do
        printf 'Base [1]: '; ans=""; IFS= read -r ans || true
        [[ -z "$ans" ]] && ans=1
        case "$ans" in
            1|production) bc_apply_preset production; return ;;
            2|dev)        bc_apply_preset dev;        return ;;
            3|everything) bc_apply_preset everything; return ;;
            4|custom)     bc_reset;                   return ;;
            5|people)     bc_apply_preset people;     return ;;
            *)            printf '  -- pick 1-5.\n' ;;
        esac
    done
}

# --- the theme picker ---------------------------------------------------------
# The list is DISCOVERED at run time and never hard-coded here, for the same
# reason the schema types HALCYON_THEME as a free string: the pool bake installs
# whatever `*.toml` is in the directory, so a list written into this file would
# refuse a theme the bake would happily take. Drop a file in, it appears here.
# Overridable for the same reason BC_DIR_CONFIGS is: so tools/test-configure.sh
# can point the discovery at a temp dir and prove it READS one, rather than
# proving only that today's real directory happens to contain what it expects.
WZ_DIR_THEMES="${WZ_DIR_THEMES:-$REPO_ROOT/usr/lib/halcyon/themes}"
wz_theme_dir() { printf '%s' "$WZ_DIR_THEMES"; }

# One bare name per line (basename minus .toml), or nothing if the dir is empty.
# TEMPLATE.toml is the authoring skeleton, not a theme: its values are
# placeholders, so offering it would offer an image nobody designed.
wz_theme_names() {
    local f b
    for f in "$(wz_theme_dir)"/*.toml; do
        [[ -e "$f" ]] || continue          # the literal glob when nothing matches
        b="${f##*/}"; b="${b%.toml}"
        [[ "$b" == TEMPLATE ]] && continue
        printf '%s\n' "$b"
    done
}

# The profile a theme file was DESIGNED for, read off its own [meta]: an
# Instrument theme declares `profile = "instrument-v1"`; a file with no such
# line is in the legacy schema. Read from the file rather than listed here for
# the reason the names are: a list in this script would go stale the day a
# theme is added.
wz_theme_schema() {
    local f="$(wz_theme_dir)/$1.toml"
    [[ -f "$f" ]] || { printf 'unknown'; return 0; }
    if grep -q '^[[:space:]]*profile[[:space:]]*=[[:space:]]*"instrument-v1"' "$f" 2>/dev/null; then
        printf 'instrument'
    else
        printf 'legacy'
    fi
}

# Say so when the chosen theme and the chosen profile are different schemas.
# It is not an error -- the loader projects one onto the other -- but it is the
# pairing that produces a UI nobody drew, and the operator should pick it on
# purpose rather than discover it at boot.
wz_note_theme_pairing() {
    local theme profile schema
    theme="$(bc_get HALCYON_THEME)"; profile="$(bc_get HALCYON_PROFILE)"
    [[ -n "$theme" ]] || return 0
    schema="$(wz_theme_schema "$theme")"
    [[ "$schema" == unknown || "$schema" == "$profile" ]] && return 0
    printf '    ! theme %s is a %s-schema theme but HALCYON_PROFILE=%s: it will be\n' "$theme" "$schema" "$profile"
    printf '      PROJECTED onto the %s UI (it works; it is not what its author drew).\n' "$profile"
}

# A theme's own [meta] name, so the menu reads "aero -- Frutiger Aero" rather
# than making the operator open the file to find out what it is.
wz_theme_label() {
    local f="$(wz_theme_dir)/$1.toml" line
    [[ -f "$f" ]] || return 0
    line="$(grep -m1 '^[[:space:]]*name[[:space:]]*=' "$f" 2>/dev/null)" || return 0
    case "$line" in *'"'*) line="${line#*\"}"; line="${line%%\"*}" ;; *) line="" ;; esac
    printf '%s' "$line"
}

# Prompt for HALCYON_THEME as a numbered menu over the discovered files, with 0
# = the built-in. Accepts a number OR a bare name (a name that is not on disk is
# WARNED about, not refused -- the schema's type is string, and a profile may
# legitimately name a theme that gets added later; wz_flag_absent_chunks sets
# the same precedent for absent bake inputs).
wz_ask_theme() {
    local cur="$1" ans i lbl count=0
    local names=()
    while IFS= read -r n; do [[ -n "$n" ]] && names+=("$n"); done <<EOF
$(wz_theme_names)
EOF
    count="${#names[@]}"
    printf '    0) (built-in -- the profile'"'"'s own compiled-in theme; no file baked)\n'
    for ((i = 0; i < count; i++)); do
        lbl="$(wz_theme_label "${names[$i]}")"
        if [[ -n "$lbl" ]]; then
            printf '    %d) %-12s [%-10s] -- %s\n' "$((i + 1))" "${names[$i]}" "$(wz_theme_schema "${names[$i]}")" "$lbl"
        else
            printf '    %d) %-12s [%-10s]\n' "$((i + 1))" "${names[$i]}" "$(wz_theme_schema "${names[$i]}")"
        fi
    done
    [[ "$count" == 0 ]] && printf '    (no *.toml found in %s)\n' "$(wz_theme_dir)"
    while true; do
        printf '  HALCYON_THEME [%s] (number or name, ? help): ' "${cur:-built-in}"
        ans=""; IFS= read -r ans || true
        [[ -z "$ans" ]] && return 0
        if [[ "$ans" == '?' ]]; then
            printf '\n    %s\n\n' "$(wz_help_of HALCYON_THEME)"; continue
        fi
        case "$ans" in
            0)  bc_set_one HALCYON_THEME "" >/dev/null; return 0 ;;
            [1-9]|[1-9][0-9])
                if (( ans <= count )); then
                    bc_set_one HALCYON_THEME "${names[$((ans - 1))]}" >/dev/null
                    wz_note_theme_pairing; return 0
                fi
                printf '    -- no such entry; pick 0..%d, or type a name.\n' "$count"; continue ;;
        esac
        if bc_set_one HALCYON_THEME "$ans"; then
            [[ -f "$(wz_theme_dir)/$ans.toml" ]] \
                || printf '    ! no %s.toml in %s yet -- the build will refuse until it exists.\n' \
                          "$ans" "$(wz_theme_dir)"
            wz_note_theme_pairing
            return 0
        fi
        printf '    -- not a valid theme name.\n'
    done
}

# The help text for a symbol, by name (the walk has it by index; the theme
# picker does not).
wz_help_of() {
    local i
    for i in "${!BC_NAME[@]}"; do
        [[ "${BC_NAME[$i]}" == "$1" ]] && { printf '%s' "${BC_HELP[$i]}"; return 0; }
    done
}

wz_walk() {
    local i n type grp last="" cur ans forced
    printf '\nEnter = keep the [default].  Type a value to change it.  ? = full help.\n'
    for i in "${!BC_NAME[@]}"; do
        n="${BC_NAME[$i]}"; type="${BC_TYPE[$i]}"; grp="${BC_GROUP[$i]}"
        if [[ "$grp" != "$last" ]]; then
            printf '\n==== %s ====\n' "$(wz_group_title "$grp")"; last="$grp"
        fi
        forced="$(wz_forced_value "$n")"
        if [[ -n "$forced" ]]; then
            bc__set_raw "$n" "$forced"
            printf '\n  %s = %s  (pinned: %s)\n' "$n" "$forced" "$(wz_forced_reason "$n")"
            continue
        fi
        cur="$(bc_get "$n")"
        printf '\n  %s -- %s\n' "$n" "${BC_DESC[$i]}"
        printf '    %s\n' "${BC_HELP[$i]}"
        if [[ "$n" == HALCYON_THEME ]]; then wz_ask_theme "$cur"; continue; fi
        while true; do
            printf '  %s [%s] (%s, ? help): ' "$n" "$cur" "$(wz_type_hint "$type")"
            ans=""; IFS= read -r ans || true
            [[ -z "$ans" ]] && break
            if [[ "$ans" == '?' ]]; then printf '\n    %s\n\n' "${BC_HELP[$i]}"; continue; fi
            if bc_set_one "$n" "$ans"; then wz_after_set "$n"; break; fi
            printf '    -- not valid for %s; try again.\n' "$type"
        done
    done
}

wz_summary() {
    local i n grp last="" val def mark
    printf '\n=== your profile ===\n'
    for i in "${!BC_NAME[@]}"; do
        n="${BC_NAME[$i]}"; grp="${BC_GROUP[$i]}"; val="$(bc_get "$n")"; def="${BC_DEFAULT[$i]}"
        if [[ "$grp" != "$last" ]]; then printf '\n  [%s]\n' "$(wz_group_title "$grp")"; last="$grp"; fi
        mark=" "; [[ "$val" != "$def" ]] && mark="*"
        printf '   %s %-16s %s\n' "$mark" "$n" "$val"
    done
    printf '\n  (* = changed from the built-in default)\n'
}

# wz_write NAME [interactive] -> emit configs/NAME.config + print the build command.
wz_write() {
    local name="$1" interactive="${2:-0}" path
    name="$(printf '%s' "$name" | tr -cd 'A-Za-z0-9_-')"
    [[ -n "$name" ]] || name="custom"
    path="$BC_DIR_CONFIGS/$name.config"
    if [[ -e "$path" ]]; then
        case "$name" in
            production|dev|everything|default|ci|people)
                printf '! configs/%s.config is a SHIPPED preset -- overwriting it.\n' "$name" >&2 ;;
        esac
        if [[ "$interactive" == 1 ]]; then
            local ow=""
            printf 'configs/%s.config exists. Overwrite? [y/N]: ' "$name"; IFS= read -r ow || true
            case "$ow" in y|Y|yes) ;; *) printf 'Aborted; nothing written.\n'; return 1 ;; esac
        fi
    fi
    bc_emit_config "$path"
    printf '\nWrote configs/%s.config\n' "$name"
    printf 'Build it with:\n    tools/build.sh --config %s\n' "$name"
}

# --- argument parsing --------------------------------------------------------
from_preset=""; edit_name=""; accept_defaults=0; out_name=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --from=*)     from_preset="${1#--from=}"; shift ;;
        --from)       from_preset="${2:-}"; shift 2 ;;
        --edit=*)     edit_name="${1#--edit=}"; shift ;;
        --edit)       edit_name="${2:-}"; shift 2 ;;
        --defaults)   accept_defaults=1; shift ;;
        --name=*)     out_name="${1#--name=}"; shift ;;
        --name)       out_name="${2:-}"; shift 2 ;;
        --help|-h)    usage; exit 0 ;;
        -*)           echo "configure: unknown option: $1" >&2; usage >&2; exit 2 ;;
        *)            [[ -z "$out_name" ]] && out_name="$1" || { echo "configure: unexpected argument: $1" >&2; exit 2; }; shift ;;
    esac
done

# --- seed --------------------------------------------------------------------
bc_reset
if [[ -n "$edit_name" ]]; then
    if ! bc_load_file "$BC_DIR_CONFIGS/$edit_name.config"; then
        echo "configure: no such profile to edit: $BC_DIR_CONFIGS/$edit_name.config" >&2; exit 2
    fi
    [[ -z "$out_name" ]] && out_name="$edit_name"
elif [[ -n "$from_preset" ]]; then
    if ! bc_apply_preset "$from_preset"; then
        echo "configure: no such preset: $from_preset" >&2; exit 2
    fi
fi

# --- non-interactive (--defaults): accept the seed, resolve, write -----------
if [[ "$accept_defaults" == 1 ]]; then
    if [[ -z "$out_name" ]]; then
        echo "configure: --defaults needs a profile name (positional or --name X)" >&2; exit 2
    fi
    bc_resolve || { echo "configure: the seed resolved to an invalid config" >&2; exit 1; }
    wz_flag_absent_chunks
    wz_note_theme_pairing
    wz_write "$out_name" 0
    exit 0
fi

# --- interactive -------------------------------------------------------------
printf '=== Thylacine build configurator ===\n'
printf 'Answer a few questions; I write a build profile you then feed to build.sh.\n'
# If no seed flag was given, let the newcomer pick a base first (step 1).
if [[ -z "$from_preset" && -z "$edit_name" ]]; then
    wz_pick_preset
else
    printf '\nStarting from %s.\n' "${edit_name:+profile $edit_name}${from_preset:+preset $from_preset}"
fi
wz_walk
bc_resolve || { echo "configure: resolved to an invalid config (should not happen)" >&2; exit 1; }
wz_summary
wz_flag_absent_chunks
# Again at the end: the profile may have been changed AFTER the theme was
# picked, and the pairing is a property of the two together.
wz_note_theme_pairing
printf '\nWrite this profile? [Y/n]: '; confirm=""; IFS= read -r confirm || true
case "$confirm" in n|N|no) printf 'Aborted; nothing written.\n'; exit 0 ;; esac
printf 'Save as profile name [%s]: ' "${out_name:-custom}"; nm=""; IFS= read -r nm || true
[[ -z "$nm" ]] && nm="${out_name:-custom}"
wz_write "$nm" 1
