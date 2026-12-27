#!/usr/bin/env bash
# Put Thylacine.app on a disk image to give to people (docs/MAC-RUNNER.md 4.7): the app, a way to the
# Applications folder, and a page on how to open it the first time.
#
# usage: dmg.sh [--developer]     after bundle.sh --guest
#   --developer   the app's guest may be one that is not for people, and have this Mac's paths in it; the
#                 image's name says whose it is
#   THYLACINE_MACRUNNER_BUILD     as for bundle.sh; the image is left there
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/.." && pwd)
die() { echo "dmg.sh: $*" >&2; exit 1; }
developer=
case "${1:-}" in '') ;; --developer) developer=-developer ;; *) die "unknown argument $1" ;; esac
OUT=$(cd "${THYLACINE_MACRUNNER_BUILD:-$REPO/build/macrunner}" && pwd -P)
APP=$OUT/Thylacine.app
[ -f "$OUT/.made-by-macrunner-helper-build" ] || die "$OUT is not bundle.sh's build directory"
[ -f "$APP/Contents/Resources/guest/data" ] || die "no guest in $APP: bundle.sh --guest"
[ -x "$APP/Contents/Helpers/stratum-mkfs" ] || die "no program that makes a person's disk in $APP"
for terms in "The system/What the system is made of.txt" "The disk maker/What the disk maker is made of.txt"; do
    [ -f "$APP/Contents/Resources/licences/$terms" ] || die "no licences of what is in it in $APP: $terms"
done
codesign --verify --deep --strict "$APP"
[ -n "$developer" ] || python3 -B "$HERE/pack-guest.py" --check "$APP/Contents/Resources/guest" "$HOME" "$REPO"

version=$(plutil -extract CFBundleShortVersionString raw "$APP/Contents/Info.plist")
IMAGE=$OUT/Thylacine-$version$developer.dmg
STAGE=$OUT/dmg SEEN=$OUT/dmg-seen
rm -rf "${OUT:?}/dmg"
mkdir -p "$STAGE" "$SEEN"
cp -cR "$APP" "$STAGE/"
ln -s /Applications "$STAGE/Applications"
cp "$HERE/Open me first.txt" "$STAGE/"
echo "==> ${IMAGE##*/}"
hdiutil create -quiet -ov -volname Thylacine -srcfolder "$STAGE" -fs APFS -format ULMO "$IMAGE"

# Looked at as whoever gets it will find it.
hdiutil attach -quiet -readonly -nobrowse -noautoopen -mountpoint "$SEEN" "$IMAGE"
trap 'hdiutil detach -quiet "$SEEN"' EXIT
codesign --verify --deep --strict "$SEEN/Thylacine.app"
# The link is looked at by itself: diff would go through it.
[ "$(readlink "$SEEN/Applications")" = /Applications ] &&
    diff -r "$STAGE" "$SEEN" -x Applications -x .fseventsd -x .Trashes > /dev/null || die "what is on the image is not what was put there"
echo "==> $IMAGE ($(du -sm "$IMAGE" | cut -f1) MiB, sha256 $(shasum -a 256 "$IMAGE" | cut -d' ' -f1))"
