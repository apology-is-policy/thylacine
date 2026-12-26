#!/usr/bin/env bash
# Make a release out of the app's disk image: the image, signed for the apps that are out already, and the
# feed that tells them of it (docs/MAC-RUNNER.md 4.7). It publishes nothing. Its last lines say what does.
#
# usage: release.sh <image> [--disk <directory>] [--notes <file.md>] [--ed-key-file <file>]
#   <image>          dmg.sh's, with an app that bundle.sh made with --guest and --updates
#   --disk           what this version leaves behind for the ones after it: a disk that its guest has made and used
#                    (tools/interactive/ls-kept-disk.exp with LS_KEEP_DISK). A release on GitHub has to have one,
#                    from a run that has started this guest on the disk of every version that is out
#   --notes          what is new, in Markdown: the app shows it to the person before it asks
#   --ed-key-file    the private key, for a test. Without it Sparkle's tool takes the one that Sparkle's
#                    generate_keys has put into the keychain of whoever runs this, and macOS asks
#   THYLACINE_MACRUNNER_BUILD   as for bundle.sh. The release is left there, in release-<version>
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/.." && pwd)
die() { echo "release.sh: $*" >&2; exit 1; }
image= notes= disk= key=()
while [ $# -gt 0 ]; do
    case "$1" in
        --disk)        [ -d "${2:-}" ] || die "--disk takes a directory"; disk=$2; shift 2 ;;
        --notes)       [ -f "${2:-}" ] || die "--notes takes a file"; notes=$2; shift 2 ;;
        --ed-key-file) [ -f "${2:-}" ] || die "--ed-key-file takes a file"; key=(--ed-key-file "$2"); shift 2 ;;
        -*)            die "unknown argument $1" ;;
        *)             [ -z "$image" ] || die "one image at a time"; image=$1; shift ;;
    esac
done
[ -f "$image" ] || die "usage: release.sh <image> [--disk <directory>] [--notes <file.md>] [--ed-key-file <file>]"
name=${image##*/}
# GitHub gives a file another name if it has other characters in it, and Sparkle goes by the ending.
[[ $name =~ ^[A-Za-z0-9._-]+\.dmg$ ]] || die "'$name' cannot be the name of a release's image"
OUT=$(cd "${THYLACINE_MACRUNNER_BUILD:-$REPO/build/macrunner}" && pwd -P)
[ -f "$OUT/.made-by-macrunner-helper-build" ] || die "$OUT is not bundle.sh's build directory"
export THYLACINE_MACRUNNER_BUILD=$OUT

SEEN=$OUT/release-seen PART=$OUT/release.part
rm -rf "${OUT:?}/release.part"
mkdir -p "$SEEN" "$PART"
hdiutil attach -quiet -readonly -nobrowse -noautoopen -mountpoint "$SEEN" "$image" ||
    die "$image does not open at $SEEN, where one that a killed run has left may still be"
# What is not finished goes first: an image that something still looks at does not let go at once.
trap 'rm -rf "${OUT:?}/release.part"; hdiutil detach -quiet "$SEEN" || hdiutil detach -quiet -force "$SEEN" || true' EXIT
APP=$SEEN/Thylacine.app INFO=$SEEN/Thylacine.app/Contents/Info.plist
codesign --verify --deep --strict "$APP"
info() { plutil -extract "$1" raw "$INFO" 2> /dev/null || true; }
version=$(info CFBundleVersion) short=$(info CFBundleShortVersionString) feed=$(info SUFeedURL) source=$(info ThylacineSource)
[ -n "$feed" ] || die "this app never looks for a newer version: bundle.sh --updates"
[[ $version =~ ^[1-9][0-9]*$ ]] || die "the app's version '$version' is no number"
[[ $short =~ ^[0-9]+(\.[0-9]+)*$ ]] || die "the app's version for a person '$short' has more in it than numbers and dots"
[ ! -e "$OUT/release-$short" ] || die "$OUT/release-$short is there already"

if [[ $feed =~ ^https://github\.com/([^/]+/[^/]+)/releases/download/([^/]+)/([^/]+\.xml)$ ]]; then
    repo=${BASH_REMATCH[1]} feeds=${BASH_REMATCH[2]} file=${BASH_REMATCH[3]}
    address=https://github.com/$repo/releases/download/mac-$short/$name
    python3 -B "$HERE/pack-guest.py" --check "$APP/Contents/Resources/guest" "$HOME" "$REPO"
    [[ $source =~ ^[0-9a-f]{40}$ ]] || die "the app does not come from a commit alone: '$source'"
    from=$(cat "$APP/Contents/Resources/guest/from" 2> /dev/null) || from='nothing that it names'
    [[ $from =~ ^thylacine\ $source$'\n'stratum\ [0-9a-f]{40}$ ]] ||
        die "the app is made of $source, and its guest does not come from there and one commit of Stratum alone: ${from//$'\n'/, }"
    [ "$(stat -f %z "$image")" -lt $((1 << 31)) ] || die "GitHub takes no file of 2 GiB"
    [ -n "$disk" ] || die "a version leaves a disk behind, for the ones after it to be tried with: --disk"
    archive=$(python3 -B "$HERE/pack-guest.py" --digest "$APP/Contents/Resources/guest" ramfs.cpio)
    grep -qx "archive $archive" "$disk/kept" || die "$disk is not a disk that this app's guest has made"
    "$HERE/updates/kept-disk.sh" tried "$repo" "$disk"
elif [[ $feed =~ ^http://127\.0\.0\.1:[0-9]+/([^/]+\.xml)$ ]]; then
    repo= file=${BASH_REMATCH[1]} address=${feed%/*}/$name
else
    die "the app's feed is at $feed, and this knows releases on GitHub"
fi

# <address> [<file>]: 404 if nothing is there. With a file, what is there goes into it, from wherever GitHub sends
# one to for it; without, GitHub's sending on is an answer of its own.
at() {
    local how=(-o /dev/null)
    [ $# = 1 ] || how=(-L -o "$2")
    curl -sS --max-time 60 "${how[@]}" -w '%{http_code}' "$1" || die "$1 cannot be asked"
}
case $(at "$feed" "$PART/out") in
    200) first= newest=$(python3 -B "$HERE/updates/feed.py" newest "$PART/out" "$INFO") ||
             die "the apps that are out would not take this one: their feed is not one that it believes" ;;
    404) first=yes newest=0 ;;
    *)   die "whether a version is out already cannot be told: $feed" ;;
esac
[ "$version" -gt "$newest" ] || die "version $version is not newer than $newest, which is out"
rm -f "$PART/out"
# The feed says what is out only if it was published. An upload over an older one takes that one away first.
if [ -n "$first" ] && [ -n "$repo" ]; then
    page=https://github.com/$repo/releases/tag/$feeds
    case $(at "$page") in
        404) ;;
        200) die "$page is there, and has no $file. The last version's goes there again first: gh release upload $feeds" ;;
        *)   die "whether a feed was out before cannot be told: $page" ;;
    esac
fi
# A feed names one image by its signature. Another file at that address would be offered, fetched and refused.
case $(at "$address") in
    404) ;;
    200|302) die "something is at $address already: the image of a version that is out is not made again. A newer one has a newer number" ;;
    *)   die "whether something is at $address already cannot be told" ;;
esac

"$HERE/updates/sparkle.sh" "$OUT/sparkle"
# Its errors go where its answers go.
sign() { "$OUT/sparkle/bin/sign_update" ${key[@]+"${key[@]}"} "$@"; }
cp -c "$image" "$PART/$name"
signature=$(sign -p "$PART/$name") || die "the image is not signed: $signature"
python3 -B "$HERE/updates/feed.py" make "$PART/$name" "$INFO" "$address" "$signature" ${notes:+"$notes"} > "$PART/$file"
said=$(sign "$PART/$file") || die "the feed is not signed: $said"
python3 -B "$HERE/updates/feed.py" check "$PART/$file" "$PART/$name" "$INFO" "$address"
[ -z "$disk" ] || "$HERE/updates/kept-disk.sh" pack "$disk" "$PART/disk-$short.tar.xz"
mv "$PART" "$OUT/release-$short"

new=$OUT/release-$short
echo "==> $new"
echo "    $name, version $version, $(shasum -a 256 "$new/$name" | cut -d' ' -f1)"
echo "    $file, signed: $([ -n "$first" ] && echo 'no feed is out yet' || echo "version $newest is out")"
[ -z "$disk" ] || echo "    disk-$short.tar.xz, for the versions after this one"
[ -n "$repo" ] || exit 0
say() { printf '  '; printf ' %q' "$@"; }
echo "Nothing is published. This does it, the image first, for the apps look at the feed:"
if [ -n "$notes" ]; then notes=$(cd "$(dirname "$notes")" && pwd -P)/${notes##*/}; words=(--notes-file "$notes"); else words=(--notes ''); fi
say gh release create "mac-$short" --repo "$repo" --target "$source" --latest=false --title "Thylacine $short for the Mac" "${words[@]}" "$new/$name" "$new/disk-$short.tar.xz"
echo ' &&'
if [ -n "$first" ]; then
    say gh release create "$feeds" --repo "$repo" --target "$source" --latest=false --title "Thylacine for the Mac: its newest version" \
        --notes "The app reads this file. The app itself is in the releases whose names begin with mac- and a number." "$new/$file"
else
    say gh release upload "$feeds" --repo "$repo" --clobber "$new/$file"
fi
echo
