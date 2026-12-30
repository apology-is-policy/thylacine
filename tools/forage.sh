#!/usr/bin/env bash
# tools/forage.sh -- the build-input collector (an animal foraging for scattered
# provisions). Reads tools/build-manifest.toml and gathers what it can: clones
# the sibling forks at their pinned commits, downloads + sha256-verifies the
# manual-drop cache inputs, and pulls the remotely-built Clade artifacts. What it
# cannot do automatically it prints as an instruction. Design: BUILD-CONFIG-DESIGN.md
# section 5.
#
#   forage.sh                 report the status of every input
#   forage.sh <target>        gather one: go|ambush|stratum|gopls|llvm|mesa|webkit|icu|codecs|libxml2|fonts|sqlite|openssl|
#                             alpine|busybox|static-curl|static-git|quake|duke3d|tombraider|
#                             clade|clade-gl
#   forage.sh all             gather everything that can be gathered automatically
#   FORAGE_DRY=1 forage.sh …   print what it WOULD do; touch nothing (git/net/gcp)
#
# bash 3.2 safe. MANIFEST is overridable (fixture isolation for tools/test-forage.sh).
set -uo pipefail

# FORAGE_ROOT overrides the repo root the REPO_ROOT-relative inputs (build/cache,
# build/clade) resolve under -- so tools/test-forage.sh can isolate probes +
# downloads to a temp dir. Its default is the real repo. MANIFEST is likewise
# overridable (a fixture manifest).
# Made absolute either way: the patch paths built from it are handed to `git -C`,
# which resolves a relative path against the checkout, not here.
REPO_ROOT="$(cd "${FORAGE_ROOT:-$(dirname "$0")/..}" && pwd)" || exit 1
MANIFEST="${MANIFEST:-$REPO_ROOT/tools/build-manifest.toml}"
DRY="${FORAGE_DRY:-0}"

usage() { sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'; }

# --- the TOML-subset reader (controlled subset; see the manifest header) ------
# manifest_get "section.name" "key" -> the value, quotes stripped; empty if absent.
manifest_get() {
    awk -v sec="$1" -v key="$2" '
        /^[[:space:]]*#/ { next }
        /^[[:space:]]*\[/ {
            s=$0; sub(/^[[:space:]]*\[/,"",s); sub(/\][[:space:]]*$/,"",s); gsub(/[[:space:]]/,"",s); cur=s; next
        }
        cur==sec {
            if (match($0, "^[[:space:]]*" key "[[:space:]]*=")) {
                v=$0; sub("^[[:space:]]*" key "[[:space:]]*=[[:space:]]*","",v)
                sub(/[[:space:]]+$/,"",v)
                if (v ~ /^".*"$/) { sub(/^"/,"",v); sub(/"$/,"",v) }
                print v; exit
            }
        }
    ' "$MANIFEST"
}
# manifest_sections "prefix." -> each full section name under that prefix, in order.
manifest_sections() {
    awk -v pre="$1" '
        /^[[:space:]]*\[/ { s=$0; sub(/^[[:space:]]*\[/,"",s); sub(/\][[:space:]]*$/,"",s); gsub(/[[:space:]]/,"",s); if (index(s,pre)==1) print s }
    ' "$MANIFEST"
}
all_sections() { manifest_sections "fork."; manifest_sections "source."; manifest_sections "cache."; manifest_sections "network."; manifest_sections "remote."; }

expand()    { case "$1" in "~/"*) printf '%s' "$HOME/${1#\~/}" ;; *) printf '%s' "$1" ;; esac; }
sha_of()    { if command -v shasum >/dev/null 2>&1; then shasum -a 256 "$1" | awk '{print $1}'; else sha256sum "$1" | awk '{print $1}'; fi; }
verify_sha(){ [[ "$(sha_of "$1")" == "$2" ]]; }

# --- present? (per forageable class) -----------------------------------------
present() {
    local sec="$1" kind path probe dir file
    kind="$(manifest_get "$sec" forageable)"
    case "$kind" in
        clone|clone-sparse|manual|remote-source)
            path="$(expand "$(manifest_get "$sec" path)")"; probe="$(manifest_get "$sec" probe)"
            if [[ -n "$probe" ]]; then [[ -e "$path/$probe" ]]; else [[ -d "$path" ]]; fi ;;
        download)
            dir="$(manifest_get "$sec" dir)"; file="$(manifest_get "$sec" file)"
            [[ -f "$REPO_ROOT/$dir/$file" ]] ;;
        remote-pull)
            probe="$(manifest_get "$sec" probe)"; [[ -n "$probe" && -e "$REPO_ROOT/$probe" ]] ;;
        auto-at-build) return 0 ;;
        *) return 1 ;;
    esac
}

# --- actions ------------------------------------------------------------------
do_clone() {
    local sec="$1" path dest repo commit branch
    path="$(expand "$(manifest_get "$sec" path)")"
    dest="$(manifest_get "$sec" clone_dest)"; [[ -n "$dest" ]] && dest="$(expand "$dest")" || dest="$path"
    repo="$(manifest_get "$sec" repo)"; commit="$(manifest_get "$sec" commit)"; branch="$(manifest_get "$sec" branch)"
    if [[ -z "$repo" ]]; then echo "forage: $sec has no repo -- see 'manual'." >&2; return 1; fi
    if [[ "$DRY" == 1 ]]; then
        if [[ -d "$dest/.git" ]]; then echo "[dry-run] $sec: git -C $dest fetch; checkout ${commit:-$branch}"
        else echo "[dry-run] $sec: git clone $repo $dest; checkout ${commit:-$branch}"; fi
        return 0
    fi
    if [[ -d "$dest/.git" ]]; then
        echo "==> $sec: present at $dest -- fetching"; git -C "$dest" fetch --all --tags || true
    else
        echo "==> $sec: cloning $repo -> $dest"; git clone "$repo" "$dest" || { echo "forage: clone failed" >&2; return 1; }
    fi
    if [[ -n "$commit" ]]; then git -C "$dest" checkout "$commit" 2>/dev/null || git -C "$dest" checkout "${branch:-HEAD}" || true
    elif [[ -n "$branch" ]]; then git -C "$dest" checkout "$branch" || true; fi
    echo "    $sec now at $(git -C "$dest" rev-parse --short HEAD 2>/dev/null || echo '?')"
    # A checkout already there is fetched, never merged: it may be shared, and may hold
    # local work. One left behind its upstream and still without the probe is not
    # gathered; say how to bring it up. (A probe that only a build makes, like the Go
    # fork's bin/go, is absent after any clone; that alone is not a failure.)
    local behind
    behind="$(git -C "$dest" rev-list --count 'HEAD..@{u}' 2>/dev/null)" || behind=0
    if [[ -n "$behind" && "$behind" != 0 ]] && ! present "$sec"; then
        echo "forage: $sec: $dest is $behind commit(s) behind its upstream and lacks $(manifest_get "$sec" probe) -- bring it up to date: git -C $dest pull --ff-only (with its local changes committed or stashed first)" >&2
        return 1
    fi
}

# The tree the pin plus the given patches builds, applied in order in a scratch
# index (no checkout touched). Prints the tree id; nonzero if a patch does not apply.
series_tree() {
    local path="$1" pin="$2" pp tree rc=0; shift 2
    local idx; idx="$(mktemp -d "${TMPDIR:-/tmp}/forage-series.XXXXXX")" || return 1
    GIT_INDEX_FILE="$idx/index" git -C "$path" read-tree "$pin" 2>/dev/null || rc=1
    for pp; do
        (( rc == 0 )) || break
        [[ "$pp" == /* ]] || pp="$PWD/$pp"
        [[ -r "$pp" ]] || { echo "forage: patch $pp is not readable" >&2; rc=1; break; }
        GIT_INDEX_FILE="$idx/index" git -C "$path" apply --cached "$pp" 2>/dev/null || rc=1
    done
    if (( rc == 0 )); then
        tree="$(GIT_INDEX_FILE="$idx/index" git -C "$path" write-tree)" && echo "$tree" || rc=1
    fi
    rm -rf "$idx"
    return $rc
}

# "PATCH touches PATH" for the first path of the patches ($2 and on) that the cone $1 does not hold; else nothing.
outside_cone() {
    local cone="$1" pp f c inside; shift
    for pp; do
        while read -r f; do
            inside=0
            for c in $cone; do
                # A cone holds a named directory whole, and the files (not the
                # directories) that lie in each directory above it.
                if [[ "$f" == "$c" || "$f" == "$c"/* || "$c" == "${f%/*}"/* ]]; then inside=1; break; fi
            done
            if (( ! inside )); then echo "$(basename "$pp") touches $f"; return 0; fi
        done < <(awk '/^diff --git /{ sub(/^a\//, "", $3); sub(/^b\//, "", $4); print $3; print $4 }' "$pp" | sort -u)
    done
}

do_clone_sparse() {
    # A partial sparse clone of a huge upstream, at an exact commit, plus our
    # in-repo patch series. Idempotent: a checkout already at pin + series is
    # left alone; one at the bare pin gets the series; anything else is REPORTED,
    # never reset -- it may hold somebody's work.
    local sec="$1" path repo tag commit branch sparse patches pp
    path="$(expand "$(manifest_get "$sec" path)")"
    repo="$(manifest_get "$sec" repo)"; tag="$(manifest_get "$sec" tag)"; commit="$(manifest_get "$sec" commit)"
    branch="$(manifest_get "$sec" branch)"; sparse="$(manifest_get "$sec" sparse)"
    patches="$REPO_ROOT/$(manifest_get "$sec" patches)"
    if [[ -z "$repo" || -z "$tag" || -z "$commit" || -z "$branch" || -z "$sparse" ]]; then
        echo "forage: $sec needs repo + tag + commit + branch + sparse" >&2; return 1; fi
    if [[ "$DRY" == 1 ]]; then
        echo "[dry-run] $sec: partial sparse clone of $repo @ $tag ($commit) -> $path [$sparse]; git am $patches/*.patch on '$branch'"
        return 0
    fi
    if [[ ! -d "$path/.git" ]]; then
        echo "==> $sec: partial sparse clone $repo @ $tag -> $path"
        git clone --filter=blob:none --no-checkout --depth 1 --branch "$tag" "$repo" "$path" \
            || { echo "forage: clone failed" >&2; return 1; }
        git -C "$path" sparse-checkout init --cone || return 1
        # shellcheck disable=SC2086  # the cone list is space-separated on purpose
        git -C "$path" sparse-checkout set $sparse || return 1
    else
        # An existing sparse checkout is only widened, so a cone the manifest grew
        # reaches it and a directory somebody added by hand stays (`set` would drop
        # it). It moves no commit. A full checkout is not ours to convert: git's
        # `add` refuses it with a message that names neither the section nor the
        # path, so it is reported here instead.
        if [[ "$(git -C "$path" config --bool core.sparseCheckout 2>/dev/null)" != true ]]; then
            echo "forage: $sec: $path is not a sparse checkout -- not widened; inspect it" >&2
            return 1
        fi
        # shellcheck disable=SC2086
        git -C "$path" sparse-checkout add $sparse || return 1
    fi
    local at; at="$(git -C "$path" rev-parse "$tag^{commit}" 2>/dev/null || true)"
    if [[ "$at" != "$commit" ]]; then
        echo "forage: $sec: tag $tag resolves to '${at:-nothing}', the manifest pins $commit -- refusing" >&2
        return 1
    fi
    if git -C "$path" rev-parse -q --verify "refs/heads/$branch" >/dev/null; then
        git -C "$path" checkout -q "$branch" || return 1
    else
        git -C "$path" checkout -q -b "$branch" "$commit" || return 1
    fi
    # The series is stacked (a later patch may edit lines an earlier one added), so
    # what is applied is asked of a PREFIX: the longest k for which the pin plus the
    # first k patches, built in a scratch index, is HEAD's tree. The rest are am'd.
    local -a series=()
    local k applied=-1 head_tree tree
    for pp in "$patches"/*.patch; do
        [[ -e "$pp" ]] && series+=("$pp")
    done
    # Every path the series touches must lie in the cone. The prefix check below
    # would pass a patch outside it (its scratch index holds the whole tree), and
    # `git am` would then fail on a skip-worktree path naming neither the patch's
    # path nor the cone.
    local out; out="$(outside_cone "$sparse" "${series[@]}")"
    if [[ -n "$out" ]]; then
        echo "forage: $sec: $out, outside the sparse cone ($sparse) -- widen the manifest's cone" >&2
        return 1
    fi
    head_tree="$(git -C "$path" rev-parse 'HEAD^{tree}')"
    for (( k = ${#series[@]}; k >= 0; k-- )); do
        tree="$(series_tree "$path" "$commit" "${series[@]:0:k}")" || continue
        if [[ "$tree" == "$head_tree" ]]; then applied=$k; break; fi
    done
    if (( applied < 0 )); then
        echo "forage: $sec: HEAD is not the pin plus any prefix of the series -- the checkout has drifted; inspect $path" >&2
        return 1
    fi
    for (( k = 0; k < ${#series[@]}; k++ )); do
        pp="${series[k]}"
        if (( k < applied )); then
            echo "    $(basename "$pp"): already applied"
        elif git -C "$path" -c user.name=forage -c user.email=forage@localhost am -q "$pp"; then
            echo "    $(basename "$pp"): applied"
        else
            git -C "$path" am --abort 2>/dev/null || true
            echo "forage: $sec: $(basename "$pp") does not apply on the patches before it -- inspect $path" >&2
            return 1
        fi
    done
    echo "    $sec now at $(git -C "$path" rev-parse --short HEAD) (pin $tag + $(ls "$patches"/*.patch 2>/dev/null | wc -l | tr -d ' ') patch(es))"
}

# The checkout of a clone-sparse section made wider: by the directories its key `whole` names.
widen_whole() {
    local sec="$1" path whole
    path="$(expand "$(manifest_get "$sec" path)")"; whole="$(manifest_get "$sec" whole)"
    [[ -n "$whole" ]] || { echo "forage: $sec names nothing as 'whole'" >&2; return 1; }
    if [[ "$DRY" == 1 ]]; then echo "[dry-run] $sec: $path widened by [$whole]"; return 0; fi
    # shellcheck disable=SC2086  # a space-separated list, like the cone
    git -C "$path" sparse-checkout add $whole || return 1
    echo "    $sec holds [$whole] whole"
}

do_download() {
    local sec="$1" url dir file sha dest
    url="$(manifest_get "$sec" url)"; dir="$(manifest_get "$sec" dir)"; file="$(manifest_get "$sec" file)"; sha="$(manifest_get "$sec" sha256)"
    dest="$REPO_ROOT/$dir/$file"
    if [[ -f "$dest" ]] && verify_sha "$dest" "$sha"; then echo "==> $sec: present + verified ($file)"; return 0; fi
    if [[ "$DRY" == 1 ]]; then echo "[dry-run] $sec: curl $url -> $dir/$file; verify sha256 $sha"; return 0; fi
    echo "==> $sec: downloading $url"
    mkdir -p "$REPO_ROOT/$dir"
    # The digest says whether the bytes are right, so it does not matter which of the two gave them.
    local at from=""
    for at in "$url" "$(manifest_get "$sec" mirror)"; do
        [[ -n "$at" ]] || continue
        [[ "$at" == "$url" ]] || echo "    from its mirror: $at"
        if curl -fSL --connect-timeout 30 --max-time 300 -o "$dest" "$at"; then from="$at"; break; fi
        echo "forage: download failed ($at)" >&2
    done
    [[ -n "$from" ]] || return 1
    if verify_sha "$dest" "$sha"; then echo "    sha256 OK ($file)"; else
        echo "forage: sha256 MISMATCH for $file -- got $(sha_of "$dest"), want $sha" >&2
        echo "    (the mirror may serve a newer -rN; fetch the pinned file from the Alpine archive by sha)" >&2
        return 1
    fi
}

do_remote_pull() {
    local sec="$1" pull probe rebuild
    probe="$(manifest_get "$sec" probe)"; pull="$(manifest_get "$sec" pull)"; rebuild="$(manifest_get "$sec" rebuild)"
    if [[ -n "$probe" && -e "$REPO_ROOT/$probe" ]]; then echo "==> $sec: present at $probe"; return 0; fi
    if [[ "$DRY" == 1 ]]; then echo "[dry-run] $sec: $pull  (needs the builder reachable)"; return 0; fi
    echo "==> $sec: pulling via '$pull' (needs the builder reachable)"
    ( cd "$REPO_ROOT" && eval "$pull" ) || { echo "forage: pull failed${rebuild:+; rebuild with $rebuild}" >&2; return 1; }
    # A pulled FILE with a pin is verified like a download; a pulled tree has none.
    local sha; sha="$(manifest_get "$sec" sha256)"
    if [[ -n "$sha" && -f "$REPO_ROOT/$probe" ]]; then
        if verify_sha "$REPO_ROOT/$probe" "$sha"; then echo "    sha256 OK ($probe)"; else
            echo "forage: sha256 MISMATCH for $probe -- got $(sha_of "$REPO_ROOT/$probe"), want $sha" >&2
            return 1
        fi
    fi
}

do_instruct() {   # SECTION -- print the manual remedy for a non-automatable input
    local sec="$1" kind path
    kind="$(manifest_get "$sec" forageable)"; path="$(expand "$(manifest_get "$sec" path)")"
    case "$kind" in
        manual)        echo "==> $sec: no public source -- obtain it from the operator and place it at $path (commit $(manifest_get "$sec" commit))" ;;
        remote-source) echo "==> $sec: a source pin for a remotely-built artifact ($(manifest_get "$sec" feeds)); not fetched locally. Pull the built artifact instead (forage clade / clade-gl)." ;;
        auto-at-build) echo "==> $sec: fetched automatically at build time ($(manifest_get "$sec" file)); no action needed." ;;
        *)             echo "==> $sec: no action" ;;
    esac
}

forage_section() {
    local sec="$1" kind
    kind="$(manifest_get "$sec" forageable)"
    case "$kind" in
        clone)        do_clone "$sec" ;;
        clone-sparse) do_clone_sparse "$sec" ;;
        download)     do_download "$sec" ;;
        remote-pull)  do_remote_pull "$sec" ;;
        manual|remote-source|auto-at-build) do_instruct "$sec" ;;
        "")           echo "forage: unknown section '$sec'" >&2; return 1 ;;
        *)            echo "forage: $sec has an unknown forageable '$kind'" >&2; return 1 ;;
    esac
}

# target name -> the manifest section(s) it gathers
target_sections() {
    case "$1" in
        go)       echo "fork.go" ;;
        ambush)   echo "fork.ambush" ;;
        stratum)  echo "fork.stratum" ;;
        gopls)    echo "fork.gopls" ;;
        llvm)     echo "fork.llvm" ;;
        mesa)     echo "fork.mesa" ;;
        webkit)   echo "source.webkit cache.icu4c" ;;
        engine)   echo "source.webkit cache.icu4c cache.libpng cache.libjpeg-turbo cache.libwebp cache.libxml2 cache.xmlts cache.meson cache.freetype cache.ftfont cache.harfbuzz cache.fontconfig cache.dejavu cache.sqlite cache.openssl cache.libpsl cache.curl" ;;
        icu)      echo "cache.icu4c" ;;
        codecs)   echo "cache.libpng cache.libjpeg-turbo cache.libwebp" ;;
        libxml2)  echo "cache.libxml2 cache.xmlts" ;;
        fonts)    echo "cache.meson cache.freetype cache.ftfont cache.harfbuzz cache.fontconfig cache.dejavu" ;;
        sqlite)   echo "cache.sqlite" ;;
        openssl)  echo "cache.openssl" ;;
        curl)     echo "cache.libpsl cache.curl" ;;
        alpine)   echo "cache.alpine cache.busybox" ;;
        busybox)  echo "cache.busybox" ;;
        static-curl) echo "cache.static-curl" ;;
        static-git) echo "remote.static_git" ;;
        quake)    echo "network.quake" ;;
        duke3d)   echo "network.duke3d" ;;
        tombraider) echo "network.tombraider" ;;
        clade)    echo "remote.clade_llvm" ;;
        clade-gl) echo "remote.clade_gl" ;;
        *.*)      # a literal manifest section (fork.x / cache.x / network.x / remote.x)
                  [[ -n "$(manifest_get "$1" forageable)" ]] && echo "$1" || return 1 ;;
        *)        return 1 ;;
    esac
}

forage_status() {
    local sec st
    printf '%-18s %-8s %-13s %s\n' "INPUT" "STATUS" "ACTION" "FEEDS"
    printf '%-18s %-8s %-13s %s\n' "-----" "------" "------" "-----"
    for sec in $(all_sections); do
        if present "$sec"; then st="present"; else st="ABSENT"; fi
        printf '%-18s %-8s %-13s %s\n' "$sec" "$st" "$(manifest_get "$sec" forageable)" "$(manifest_get "$sec" feeds)"
    done
    echo
    echo "Gather one:  tools/forage.sh <go|ambush|stratum|gopls|alpine|static-curl|static-git|clade|clade-gl|quake|duke3d|tombraider>"
    echo "Gather all:  tools/forage.sh all   (FORAGE_DRY=1 to preview)"
}

forage_all() {
    local sec
    for sec in $(all_sections); do forage_section "$sec"; done
}

# --- dispatch (skipped when sourced, so tools/test-forage.sh can call the
#     parser/probe functions directly) ------------------------------------------
if [[ "${BASH_SOURCE[0]}" == "${0}" ]]; then
    case "${1:-status}" in
        -h|--help)  usage; exit 0 ;;
        status)     [[ -f "$MANIFEST" ]] || { echo "forage: no manifest at $MANIFEST" >&2; exit 2; }; forage_status ;;
        all)        [[ -f "$MANIFEST" ]] || { echo "forage: no manifest at $MANIFEST" >&2; exit 2; }; forage_all ;;
        *)
            [[ -f "$MANIFEST" ]] || { echo "forage: no manifest at $MANIFEST" >&2; exit 2; }
            secs="$(target_sections "$1")" || { echo "forage: unknown target '$1' (try: tools/forage.sh status)" >&2; exit 2; }
            rc=0
            for s in $secs; do forage_section "$s" || rc=1; done
            [[ "$1" != engine || "$rc" != 0 ]] || widen_whole source.webkit || rc=1
            exit "$rc" ;;
    esac
fi
