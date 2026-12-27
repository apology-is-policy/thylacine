# tools/build-config.sh -- the Thylacine build configurator core.
#
# The single typed config artifact + orthogonal axes + preset/fragment merge that
# replaces build.sh's overlapping flag-bundles and scattered THYLACINE_* env vars.
# Design: docs/BUILD-CONFIG-DESIGN.md (Buildroot/Kconfig-lite). Sourced by build.sh;
# also read by tools/configure.sh (the wizard), tools/test-build-config.sh, and
# tools/test-configure.sh.
#
# bash 3.2 SAFE (macOS /usr/bin/env bash is 3.2.57): no associative arrays, no
# mapfile, no ${var,,}. The schema is parallel INDEXED arrays; config values are
# held in per-symbol CFG_<NAME> variables (printf -v + ${!indirect}).
#
# Precedence is call ORDER (last writer wins), which build.sh drives as:
#   bc_reset            # built-in defaults
#   bc_apply_preset X   # < a preset file
#   bc_apply_fragment Y # < fragment overlays, in order
#   bc_set K=V          # < explicit CLI
#   bc_resolve          # implies-constraints + final validation
#   bc_export           # map resolved symbols onto build.sh's knobs

# --- the schema (parallel indexed arrays) ------------------------------------
BC_GROUP=(); BC_NAME=(); BC_TYPE=(); BC_DEFAULT=(); BC_MAP=(); BC_DESC=(); BC_HELP=()

# bc_def GROUP NAME TYPE DEFAULT MAP DESC HELP
#   TYPE  = bool | choice:<a,b,...> | string
#   MAP   = how bc_export threads the symbol into build.sh:
#           var:<name>       -> shell var, y/n -> ON/OFF (bool) or raw (string/choice)
#           varinv:<name>    -> shell var, y/n -> OFF/ON  (inverted bool)
#           buildtype:<name> -> shell var, debug/release -> Debug/Release
#           sanitize:<name>  -> shell var, none -> "" else the value
#           def:<NAME>       -> a -DNAME=ON/OFF CMake define (via extra_cmake_args)
#           env:<NAME>       -> exported env var, y/n -> 1/0 (bool) or raw (string)
bc_def() {
    BC_GROUP+=("$1"); BC_NAME+=("$2"); BC_TYPE+=("$3"); BC_DEFAULT+=("$4")
    BC_MAP+=("$5"); BC_DESC+=("$6"); BC_HELP+=("$7")
}

# compile-shape ---------------------------------------------------------------
bc_def compile BUILD_TYPE "choice:debug,release" debug "buildtype:build_type" \
  "Kernel build type" \
  "debug keeps assertions + symbols (the dev default); release is -O2 with assertions off. Debug is what you want unless you are measuring performance."
bc_def compile TESTS bool n "var:kernel_tests" \
  "In-kernel test suite" \
  "Compiles and runs the kernel's built-in unit tests at boot (KERNEL_TESTS). On for CI; off for a normal image -- it just adds boot time otherwise."
bc_def compile BOOT_PROBES bool n "var:boot_probes" \
  "Boot-test probe ladder" \
  "joey's boot-time self-test E2Es (login, recover, on-device toolchain, ...). On for CI/regression; off for a normal image. Requires DEV_ACCOUNTS (the probes log in), so turning this on turns that on too."
bc_def compile DEV_ACCOUNTS bool y "var:dev_accounts" \
  "Bake a dev login account" \
  "Provisions the daily-use login accounts (michael + cora) at first boot so a lean image is loginnable -- without it, --production has no accounts and you cannot log in (the finding-#1 fix; before this axis, accounts rode BOOT_PROBES). The full michael/susan/cora/wheel fixture set is created only when the boot-probe ladder (BOOT_PROBES) also runs. Turn OFF only for a bare image an installer/first-boot flow will provision."
bc_def compile FIRST_START bool n "var:first_start" \
  "No owner yet: ask at the first start" \
  "The image has no account, no system identity and no recovery phrase. Its first start asks for a name and a passphrase and makes the owner (docs/FIRST-START.md). For an image that others copy: it takes no accounts, no tests and no development levers with it (--config production --set DEV_ACCOUNTS=n)."
bc_def compile SANITIZE "choice:none,ubsan" none "sanitize:sanitize" \
  "Kernel sanitizer" \
  "ubsan = UndefinedBehaviorSanitizer (trapping); builds into a separate dir so it never clobbers the normal kernel. none for everything else."
bc_def compile TICKLESS bool y "varinv:no_tickless" \
  "Tickless idle" \
  "NO_HZ_IDLE: an idle CPU sleeps without a periodic timer tick. Leave on. Off forces the old 1 kHz-always tick and is a diagnostic-only baseline."
bc_def compile PRIVATE_ASYNC_QUAL bool n "var:private_async_qual" \
  "Private async qualification kernel" \
  "Routes the reserved private Loom service ABI (setup PRIVATE_SERVICE, register ops 2..9, ENTER, poll) to the kernel's private stack so its native clients can be qualified (docs/ASYNC-SERVICE-ABI.md, Qualification bridge). NOT a release default and in no preset: off, every private route returns EOPNOTSUPP. Builds into its own kernel dir so it never replaces the image it is not."
bc_def compile READINESS_QUAL bool n "env:THYLACINE_READINESS_QUALIFICATION" \
  "Native readiness qualification probe (development only)" \
  "Builds kaua-term-probe with its readiness-qualification Cargo feature, the fixture tools/interactive/readiness-qualification.exp and service-readiness-failure.exp boot (run them with THYLACINE_READINESS_QUALIFICATION=1 as well). The feature turns on libthyla-rs's poll-worker-test hooks, and Cargo unifies that across the workspace, so every binary in the image carries them: NOT a release default and in no preset."
bc_def compile TEST_LEVERS bool y "env:THYLACINE_TEST_LEVERS" \
  "Display-stack test levers (test-mode)" \
  "The test-mode Cargo feature of tapestryd (the determinism verbs and the probe-screen pixel oracle), halcyond (the #wedge verb rule) and lictor (the broker's test requests). On in every preset but production: the gate scenarios drive these levers. Off (production) builds those three crates without it; build.sh then checks each binary by content and fails the build if the strip did not take (BUILD-CONFIG-DESIGN.md 4.2, vote 136)."

# bake-content ----------------------------------------------------------------
bc_def bake CHUNK_GOROOT bool y "env:THYLACINE_BAKE_GOROOT" \
  "Go runtime (/goroot)" \
  "Bakes a trimmed Go GOROOT (~167 MB) so 'go build' works on-device. Needs the go-thylacine fork staged; if it is absent the chunk is skipped (run 'forage')."
bc_def bake CHUNK_CLADE bool n "env:THYLACINE_BAKE_CLADE" \
  "Clade toolchain (/clade + /storm)" \
  "The on-device LLVM/Clang/lld toolchain (~1.3 GB, a slow first build) -- compile C and C++ ON Thylacine. Also stages /storm. Needs a staged build/clade; absent -> skipped (run 'forage')."
bc_def bake CHUNK_CHASE_W2 bool n "env:THYLACINE_CHASE_W2" \
  "Chase-W2 bench marker (/chase-w2)" \
  "A marker that gates joey's heavy on-device compile benchmark. Dev/bench only."
bc_def bake CHUNK_ALPINE bool y "env:THYLACINE_BAKE_ALPINE" \
  "Alpine bundle (VIVARIUM)" \
  "An Alpine minirootfs + busybox bundle for the VIVARIUM Linux-binary phenotype. Needs the two cache inputs (alpine rootfs + busybox apk); the manifest/forage step resolves their paths."
bc_def bake CHUNK_GITNET bool n "env:THYLACINE_BAKE_GITNET" \
  "Network-git bundle (VIVARIUM, https)" \
  "The net-granted git-over-https bundle: clone/fetch a repo over HTTPS (verified TLS) under the Linux phenotype, via git-remote-https + libcurl. Needs the static-curl + static-git tarballs; absent -> skipped (run 'forage'). Net-granted + non-hermetic, so off by default; the B3 gate vehicle (see docs/GIT-ON-THYLACINE.md milestone B/B2)."
bc_def bake CHUNK_GITWF bool n "env:THYLACINE_BAKE_GITWF" \
  "Git-workflow gate bundle (VIVARIUM, C1)" \
  "The HERMETIC non-interactive git-workflow verify bundle (branch/checkout/diff/status/merge/rebase/reset/stash/worktree/gc; no net). Needs the static-git tarball; absent -> skipped (run 'forage'). Off by default; the C1 self-hosting-floor gate vehicle."
bc_def bake CHUNK_QUAKE bool y "env:THYLACINE_BAKE_QUAKE" \
  "Quake (tyrquake, /quake)" \
  "Bakes the tyrquake port + the shareware pak (fetched from the network). A demo/fun chunk; the build runs the tyrquake stage when this is on."
bc_def bake CHUNK_DOSBOX bool y "env:THYLACINE_BAKE_DOSBOX" \
  "DOSBox-X (x86 PC emulator, /bin/dosbox-x)" \
  "Bakes the DOSBox-X port (~17.6 MB static): DOS programs and games via the CAP_JIT dynarec (I-42), incl. software 3dfx/Glide. Vendored in-repo (third_party/dosbox-x) -- nothing to forage; an absent LLVM C++ fork skips it gracefully. Also bakes the system default config at /lib/dosbox-x/dosbox-x.conf (autolock + dynrec + the DOSBOX_CPU_PRESET cycle count). Off -> the two games below are lowered too."
bc_def bake CHUNK_DUKE3D bool y "env:THYLACINE_BAKE_DUKE3D" \
  "Duke Nukem 3D shareware (/duke3d)" \
  "Fetches Apogee's v1.3d shareware (3dduke13.zip from archive.org, sha256-pinned) at build time and bakes the complete released file set + a ready-to-play per-game config to /duke3d (~12 MB). Needs CHUNK_DOSBOX (lowered to n without it). Play: cp -r /duke3d ~/duke3d; cd ~/duke3d; dosbox-x."
bc_def bake CHUNK_TOMBRAIDER bool y "env:THYLACINE_BAKE_TOMBRAIDER" \
  "Tomb Raider 3dfx demo (/tombraider)" \
  "Fetches the 1996 Tomb Raider 3dfx DOS demo (tomb3dem.zip from archive.org, sha256-pinned) at build time and bakes it + a per-game config to /tombraider (~5 MB) -- the software Voodoo/Glide showcase. Needs CHUNK_DOSBOX (lowered to n without it). Play: cp -r /tombraider ~/tombraider; cd ~/tombraider; dosbox-x."
bc_def bake DOSBOX_CPU_PRESET "choice:xt,286,386,486,pentium,pentium2" pentium "env:THYLACINE_DOSBOX_CPU_PRESET" \
  "DOSBox-X default CPU speed preset" \
  "The emulated CPU class the baked system config (/lib/dosbox-x/dosbox-x.conf) pins as the default fixed cycle count: xt=500, 286=3000, 386=12000, 486=45000, pentium=60000, pentium2=200000 cycles/ms. A plain 'dosbox-x' launch runs at this speed; the shipped games carry their own per-game config (Pentium class); any launch overrides with -set \"cpu cycles=fixed N\". pentium suits most 1994-97 titles. Ignored when CHUNK_DOSBOX=n."
bc_def bake CHUNK_WEBKIT bool n "env:THYLACINE_BAKE_WEBKIT" \
  "JavaScriptCore (Boosty B-0, /webkit/jsc)" \
  "Builds ICU 78.3 and WebKit's JSCOnly port (static; the LLInt and IPInt interpreters plus the Baseline, DFG, FTL, regexp and Wasm BBQ/OMG JITs, which run when jsc holds CAP_JIT) and bakes the stripped shell at /webkit/jsc with SunSpider at /webkit/sunspider. SLOW: ~40 min cold on an 8-core/8-GiB host, and a sysroot rebuild wipes it. Needs the sparse WebKit checkout + the ICU tarball -- run 'tools/forage.sh webkit'; an absent input is an ERROR here, not a skip, because the chunk was asked for. The ls-jsc gate needs this chunk."
bc_def bake CHUNK_LIBTESTS bool n "env:THYLACINE_BAKE_LIBS" \
  "Browser library tests (Boosty B-3, /var/icu_tests, /var/lib_tests)" \
  "Builds the browser libraries' compiled upstream test programs against the same static archives the browser links, and bakes them with their data: ICU's cintltst and intltest at /var/icu_tests (and intltest's MessageFormat 2 data at /var/testdata); libpng, libjpeg-turbo, libwebp, libxml2 (with the W3C XML conformance suite), FreeType, HarfBuzz, fontconfig, SQLite and OpenSSL with their test programs, inputs and test lists at /var/lib_tests, run there by muster. ~450 MiB staged, so the pool grows by 1 GiB; ~15 min cold for ICU. Needs the tarballs -- run 'tools/forage.sh webkit', 'tools/forage.sh codecs', 'tools/forage.sh libxml2', 'tools/forage.sh fonts', 'tools/forage.sh sqlite' and 'tools/forage.sh openssl'. The ls-libs gate needs this chunk."
bc_def bake CHUNK_AURORA_CFG bool n "env:THYLACINE_AURORA_CFG4" \
  "Aurora config-4 payload" \
  "An opt-in Aurora renderer config-4 payload."

# display --------------------------------------------------------------------
# The Halcyon axes. Two SEPARATE levers, and the difference decides what a user
# actually sees: SESSION is the per-user Halcyon environment after login (the
# forward path); CONSOLE replaces aurora as the pre-login system renderer and is
# marked "being retired" in build.sh's own bake comment. PROFILE picks WHICH
# Halcyon they draw -- the geometry, the chrome and the type map -- and THEME
# only colours it. A theme alone never selects the Instrument UI: an Instrument
# theme baked without PROFILE=instrument is projected onto the legacy bezel
# layout, which is the "new colours on the old UI" hybrid this option exists to
# make impossible to reach by accident.
bc_def display HALCYON_SESSION bool n "env:THYLACINE_HALCYON_SESSION" \
  "Halcyon session (per-user environment)" \
  "After login, spawn halcyond --session as the user instead of ut on /dev/cons -- the tiled Halcyon environment with its welcome, tag bars and status bar. aurora stays the pre-login console renderer. This is the forward path and the one that means 'Halcyon as the UI'. Off = the proven ut path (fail-safe): login just runs the shell."
bc_def display HALCYON_CONSOLE bool n "env:THYLACINE_HALCYON" \
  "Halcyon as the pre-login console renderer" \
  "Bakes /lib/halcyon/renderer=halcyond so joey boots halcyond instead of aurora for the SYSTEM console. Distinct from the session lever above, and build.sh marks it 'being retired'. NOTE it is not a pure renderer swap: it also bakes a wedge-test rule into /lib/beacon/verbs (the #wedge lever the gate needs), so it is a DEV/TEST shape, not a shipping one. Off = aurora, which every interactive scenario but ls-halcyon assumes."
bc_def display HALCYON_PROFILE "choice:instrument,legacy" instrument "env:THYLACINE_HALCYON_PROFILE" \
  "Halcyon profile (which UI Halcyon draws)" \
  "Bakes /lib/halcyon/profile, the one word tapestryd and halcyond read to pick the painters, the geometry and the type map. instrument = the current Halcyon UI (rails, tracks, headers, the theme picker; docs/HALCYON-INSTRUMENT.md) and the default. legacy = the earlier Daylight bezel UI, kept because the pre-Instrument gate scenarios assert its literals -- configs/ci.config pins it for that reason. A user's own \$HOME/lib/halcyon/profile outranks the baked word. Needs a Halcyon renderer (SESSION or CONSOLE) to be visible."
bc_def display HALCYON_THEME string "" "env:THYLACINE_HALCYON_THEME" \
  "Halcyon theme" \
  "Name of a theme in usr/lib/halcyon/themes/ (without .toml) to bake as /lib/halcyon/theme.toml. Empty = the PROFILE's own compiled-in theme. A theme file declares the profile it was designed for (profile = \"instrument-v1\" in its [meta]; none = the legacy schema); one baked under the other profile is PROJECTED onto it rather than refused, so it works but is not what its author drew -- the wizard tags each file with its schema so the pairing is a choice. The TYPE here is a free string rather than a choice on purpose -- the bake installs whatever *.toml is in that directory, so an enumerated list would refuse a theme the bake would take. The WIZARD reads the directory at run time and offers the real files as a numbered menu, so dropping a .toml in is all it takes to make it selectable. Needs a Halcyon renderer (either lever above) to be visible; on a pure-aurora image the file is baked and simply unread."

bc_def display HALCYON_INTERACTION_QUALIFICATION bool n "env:THYLACINE_INTERACTION_QUALIFICATION" \
  "Halcyon interaction qualification (development only)" \
  "Opt in to the native HIN1 clipboard adapter and expanded session service pool. Remains off pending HI1-R24 capacity and failure qualification; this does not deliver the modal terminal or Nora clients. Normal builds expose only the existing media routes."

# pool-control ----------------------------------------------------------------
bc_def pool DISK_SIZE string 16M "env:THYLACINE_DISK_SIZE" \
  "Scratch disk size" \
  "Size of the scratch disk.img (NOT the Stratum pool). Default 16M; rarely changed."
bc_def pool POOL_SIZE string "" "env:THYLACINE_POOL_SIZE" \
  "Pool size" \
  "How large the Stratum pool is, as 64G or 3072M. Empty = as large as the bake needs, with room for a gate's run. It cannot grow later, and it takes on this machine only what is written to it."
bc_def pool MKFS_SEED string "" "env:THYLACINE_MKFS_SEED" \
  "mkfs RNG seed" \
  "Pin the pool mkfs RNG seed to make pool.img reproducible. Empty = a fresh random seed each pool bake (which also re-keys ramfs -- keep the paired set together)."
bc_def pool MKFS_CIPHER "choice:aegis256,xchacha20-siv" aegis256 "env:THYLACINE_MKFS_CIPHER" \
  "Pool cipher" \
  "What seals the pool, for its whole life. aegis256 wants a processor with AES instructions and is very slow without them (a Pi 400: 7 MiB/s against 130); xchacha20-siv is for those (--with pi). A preserved pool keeps the cipher it was made with."
bc_def pool MKFS_PRESERVE bool n "env:THYLACINE_MKFS_PRESERVE" \
  "Preserve pool content" \
  "Skip re-populating the pool: reuse the existing pool.img and system.img with their keys. Fast rebuilds when only the kernel/userspace changed, not the pool corpus."

# --- schema access -----------------------------------------------------------
bc_count() { printf '%s' "${#BC_NAME[@]}"; }

# bc_index_of NAME -> echoes the index, or nothing + returns 1 if unknown.
bc_index_of() {
    local want="$1" i
    for i in "${!BC_NAME[@]}"; do
        if [[ "${BC_NAME[$i]}" == "$want" ]]; then printf '%s' "$i"; return 0; fi
    done
    return 1
}

# --- config values (per-symbol CFG_<NAME> variables) -------------------------
bc_get() { local _n="CFG_$1"; printf '%s' "${!_n-}"; }
bc__set_raw() { printf -v "CFG_$1" '%s' "$2"; }

# bc_validate TYPE VALUE -> 0 if VALUE is legal for TYPE, else 1.
bc_validate() {
    local type="$1" val="$2"
    case "$type" in
        bool) [[ "$val" == y || "$val" == n ]] ;;
        string) return 0 ;;
        choice:*)
            local opts="${type#choice:}" o
            local IFS=,
            for o in $opts; do [[ "$val" == "$o" ]] && return 0; done
            return 1 ;;
        *) return 1 ;;
    esac
}

# bc_set_one NAME VALUE -> validate against the schema, then set. Warns + returns
# 1 on an unknown symbol or an illegal value (the caller decides fatality).
bc_set_one() {
    local name="$1" val="$2" idx
    if ! idx="$(bc_index_of "$name")"; then
        echo "build-config: unknown symbol '$name'" >&2; return 1
    fi
    if ! bc_validate "${BC_TYPE[$idx]}" "$val"; then
        echo "build-config: '$val' is not valid for $name (${BC_TYPE[$idx]})" >&2; return 1
    fi
    bc__set_raw "$name" "$val"
}

# bc_set KEY=VALUE (the CLI --set form).
bc_set() {
    local kv="$1"
    [[ "$kv" == *=* ]] || { echo "build-config: --set expects KEY=VALUE, got '$kv'" >&2; return 1; }
    bc_set_one "${kv%%=*}" "${kv#*=}"
}

# bc_reset -> every symbol to its schema default.
bc_reset() {
    local i
    for i in "${!BC_NAME[@]}"; do bc__set_raw "${BC_NAME[$i]}" "${BC_DEFAULT[$i]}"; done
}

# bc_load_file PATH -> apply KEY=value lines (comments + blanks ignored). Unknown
# symbols / bad values warn but do not abort the file (forward-compat), matching
# Kconfig's tolerance of a superset .config.
bc_load_file() {
    local path="$1" line key val
    [[ -f "$path" ]] || { echo "build-config: no such config file: $path" >&2; return 1; }
    while IFS= read -r line || [[ -n "$line" ]]; do
        line="${line%%#*}"                       # strip trailing comment
        line="${line#"${line%%[![:space:]]*}"}"  # ltrim
        line="${line%"${line##*[![:space:]]}"}"  # rtrim
        [[ -z "$line" ]] && continue
        [[ "$line" == *=* ]] || { echo "build-config: $path: ignoring '$line' (no =)" >&2; continue; }
        key="${line%%=*}"; val="${line#*=}"
        key="${key%"${key##*[![:space:]]}"}"     # rtrim key
        val="${val#"${val%%[![:space:]]*}"}"     # ltrim val
        bc_set_one "$key" "$val" || echo "build-config: $path: ignoring '$line'" >&2
    done < "$path"
}

BC_DIR_CONFIGS="${BC_DIR_CONFIGS:-configs}"
bc_apply_preset()   { bc_load_file "$BC_DIR_CONFIGS/$1.config"; }
bc_apply_fragment() { bc_load_file "$BC_DIR_CONFIGS/fragments/$1.config"; }

# bc_resolve -> enforce the constraints, then a final validate. Three kinds:
#   implies  (BOOT_PROBES implies DEV_ACCOUNTS): the boot-test ladder authenticates
#            the dev accounts, so it cannot run without them. Auto-RAISE + warn
#            (never silently produce an image whose CI probes would deadlock on a
#            missing login).
#   needs    (CHUNK_DUKE3D / CHUNK_TOMBRAIDER need CHUNK_DOSBOX): game data is
#            useless without the emulator that runs it. Auto-LOWER the game + warn
#            -- the games default ON, so raising the emulator back would silently
#            undo an explicit CHUNK_DOSBOX=n (a 17.6 MB opt-out); lowering the
#            dependents keeps the user's decision and drops only what it implies.
#   excludes (FIRST_START and what BC_NOT_FOR_PEOPLE names): REFUSED, returns 1.
#
# What an image for people must not have: an account whose password is in this repository, what
# tests or drives the system from inside, an interface that is nobody's to use, and a console
# renderer that leaves the serial line on, over which the recovery phrase would go out. The
# git-net bundle can carry the builder's own access token (THYLACINE_GITNET_PAT). Nor what the list
# of its contents leaves out (vote M139, tools/people-image.list): the games' data, which is others'
# work, the containers and libraries of the gates, and the large payloads that nobody has voted in.
BC_NOT_FOR_PEOPLE="DEV_ACCOUNTS BOOT_PROBES TESTS TEST_LEVERS READINESS_QUAL PRIVATE_ASYNC_QUAL HALCYON_CONSOLE HALCYON_INTERACTION_QUALIFICATION CHUNK_GITNET CHUNK_GITWF CHUNK_ALPINE CHUNK_QUAKE CHUNK_DUKE3D CHUNK_TOMBRAIDER CHUNK_CLADE CHUNK_CHASE_W2 CHUNK_WEBKIT CHUNK_LIBTESTS CHUNK_AURORA_CFG"
# And a sanitizer's kernel: with the tests in it that one has fewer random bits in its base (ARCH 6.2).
bc_not_for_people() {
    local n
    for n in $BC_NOT_FOR_PEOPLE; do
        [[ "$(bc_get "$n")" == n ]] || printf ' %s=n' "$n"
    done
    [[ "$(bc_get SANITIZE)" == none ]] || printf ' SANITIZE=none'
}
# Never lowered or raised for the caller: either way round the image would be another one than was
# asked for, and one with published passwords must not pass for one without.
bc_people_ok() {
    local not
    not="$(bc_not_for_people)"
    if [[ "$(bc_get FIRST_START)" == y && -n "$not" ]]; then
        echo "build-config: FIRST_START=y makes an image for people: it needs$not too (--config people has them)" >&2
        return 1
    fi
}
# Say beside a finished FILE whom it is for, of which bytes that is said, and what it is made of: macrunner/pack-guest.py
# gives people only what says so itself, since the last build here need not have made it.
bc_say_whom() {
    local whom=developer
    [[ "$(bc_get FIRST_START)" == y && -z "$(bc_not_for_people)" ]] && whom=people
    { printf '%s %s\n' "$whom" "$(shasum -a 256 < "$1" | cut -d' ' -f1)"; bc_sources; } > "$1.for"
}
# The commit of this tree and of Stratum's, a line for each, "none" for a copy. BC_SOURCES is what this said when the
# build began.
bc_sources() {
    local name tree was now
    for name in thylacine stratum; do
        tree="${REPO_ROOT:-}"
        [[ "$name" == thylacine ]] || tree="$(stratum_src_dir 2>/dev/null)" || tree=""
        was="$(printf '%s\n' "${BC_SOURCES:-}" | sed -n "s/^$name //p")"
        now=""
        [[ -z "$tree" ]] || now="$("$REPO_ROOT/tools/source-commit.sh" "$tree" ${was:+"$was"})"
        printf '%s %s\n' "$name" "${now:-none}"
    done
}
bc_resolve() {
    if [[ "$(bc_get BOOT_PROBES)" == y && "$(bc_get DEV_ACCOUNTS)" == n ]]; then
        echo "build-config: BOOT_PROBES=y requires DEV_ACCOUNTS -- raising DEV_ACCOUNTS=y" >&2
        bc__set_raw DEV_ACCOUNTS y
    fi
    bc_people_ok || return 1
    local g
    if [[ "$(bc_get CHUNK_DOSBOX)" == n ]]; then
        for g in CHUNK_DUKE3D CHUNK_TOMBRAIDER; do
            if [[ "$(bc_get "$g")" == y ]]; then
                echo "build-config: $g=y needs CHUNK_DOSBOX (the emulator that runs it) -- lowering $g=n" >&2
                bc__set_raw "$g" n
            fi
        done
    fi
    local i n v
    for i in "${!BC_NAME[@]}"; do
        n="${BC_NAME[$i]}"; v="$(bc_get "$n")"
        bc_validate "${BC_TYPE[$i]}" "$v" || { echo "build-config: resolved $n='$v' is invalid" >&2; return 1; }
    done
}

# bc_emit_config PATH -> write the resolved KEY=value artifact (build/.config): the
# one-line-per-symbol answer to "what is this image?", grouped + commented.
bc_emit_config() {
    local path="$1" i grp last_grp="" name
    { echo "# Thylacine build config -- generated; edit via tools/configure.sh or --set."
      echo "# See docs/BUILD-CONFIG-DESIGN.md."
      for i in "${!BC_NAME[@]}"; do
          grp="${BC_GROUP[$i]}"; name="${BC_NAME[$i]}"
          if [[ "$grp" != "$last_grp" ]]; then echo; echo "# [$grp]"; last_grp="$grp"; fi
          printf '%-16s = %-8s # %s\n' "$name" "$(bc_get "$name")" "${BC_DESC[$i]}"
      done
    } > "$path"
}

# bc_export -> thread every resolved symbol onto build.sh's existing knobs. Sets the
# shell vars build.sh's kernel stage reads, appends the DEV_ACCOUNTS CMake define to
# extra_cmake_args, and exports the bake env vars the later stages read. This is the
# ONE translation point from the clean config model to the heterogeneous as-built
# knobs. Call from build.sh after bc_resolve.
bc_export() {
    local i name map kind target val
    for i in "${!BC_NAME[@]}"; do
        name="${BC_NAME[$i]}"; map="${BC_MAP[$i]}"; val="$(bc_get "$name")"
        kind="${map%%:*}"; target="${map#*:}"
        case "$kind" in
            var)       printf -v "$target" '%s' "$(bc__onoff "$val")" ;;
            varinv)    printf -v "$target" '%s' "$(bc__onoff_inv "$val")" ;;
            buildtype) printf -v "$target" '%s' "$([[ "$val" == release ]] && echo Release || echo Debug)" ;;
            sanitize)  printf -v "$target" '%s' "$([[ "$val" == none ]] && echo "" || echo "$val")" ;;
            def)       extra_cmake_args+=("-D${target}=$(bc__onoff "$val")") ;;
            env)       bc__export_env "$target" "$(bc__envval "$val")" "$name" "${BC_TYPE[$i]}" ;;
        esac
    done
    # A variable that the caller had set has turned its symbol back.
    bc_people_ok
}
# y/n bools map to build.sh's ON/OFF shell/CMake convention; everything else is raw.
bc__onoff()     { case "$1" in y) echo ON ;; n) echo OFF ;; *) echo "$1" ;; esac; }
bc__onoff_inv() { case "$1" in y) echo OFF ;; n) echo ON ;; *) echo "$1" ;; esac; }
# env bake vars use 1/0 for bools; a string (DISK_SIZE, MKFS_SEED) passes through.
bc__envval()    { case "$1" in y) echo 1 ;; n) echo 0 ;; *) echo "$1" ;; esac; }
# D-b transition shim: if the caller already set a legacy THYLACINE_* env var, HONOR
# it (do not clobber); otherwise export the config's value. So build-everything.sh's
# pre-set THYLACINE_BAKE_* (e.g. its clade-staged detection) still wins during the
# transition. An honoured value is also written back to SYM, because build/.config
# must name what the later stages read, not the value they ignored.
# eval-based existence test for bash 3.2 (no ${!name+x} composition).
bc__export_env() {
    local name="$1" cfgval="$2" sym="$3" type="$4" isset cur
    eval "isset=\"\${$name+set}\""
    if [[ "$isset" == set ]]; then
        eval "cur=\"\$$name\""
        bc__set_raw "$sym" "$(bc__envval_back "$type" "$cur")"
    else
        eval "export $name=\"\$cfgval\""
    fi
}
# The inverse of bc__envval for a recorded value: a bool reads 1/0 back as y/n; any
# other value is kept raw, so a caller's malformed setting shows as itself.
bc__envval_back() {
    if [[ "$1" == bool ]]; then
        case "$2" in 1) echo y ;; 0) echo n ;; *) echo "$2" ;; esac
    else
        echo "$2"
    fi
}
# --sanitize=undefined is the legacy spelling of ubsan (both -> the schema's ubsan).
bc__san_alias() { case "$1" in undefined) echo ubsan ;; *) echo "$1" ;; esac; }

# bc_show -> print the resolved config to stdout (the --show-config form).
bc_show() {
    local i name
    for i in "${!BC_NAME[@]}"; do name="${BC_NAME[$i]}"; printf '%-16s %s\n' "$name" "$(bc_get "$name")"; done
}
