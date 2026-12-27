#!/usr/bin/env bash
# Put Thylacine.app together: the hidden helper (helper/build.sh), the app, and the bundle around both
# (docs/MAC-RUNNER.md 4.7).
#
# usage: bundle.sh [--guest <build directory> [--developer]] [--updates <public key> <feed>]
#   --guest       what tools/build.sh built there goes into the bundle, for the app to make a person's
#                 system from at its first run, and with it the program that makes the disk of one
#                 (disk-maker.sh). Without it the app has none, and --boot names one
#   --developer   that guest may be one that does not say of itself that it is for people (pack-guest.py)
#   --updates     the app looks at the address <feed> for newer versions of itself, and takes one that is
#                 signed with the other half of <public key> (32 bytes in base64). Without it it never looks
#   THYLACINE_MACRUNNER_BUILD, THYLACINE_MACRUNNER_JOBS   as for helper/build.sh
#   STRATUM_SRC   as for tools/build.sh: what that built the guest's file server from
# Needs what helper/build.sh needs, and cargo. Leaves in the build directory:
#   Thylacine.app        signed ad hoc, checked by check-macho.py
#   Thylacine.app.dSYM   the app's debugging symbols, not shipped
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/.." && pwd)
export THYLACINE_MACRUNNER_BUILD=${THYLACINE_MACRUNNER_BUILD:-$REPO/build/macrunner}
die() { echo "bundle.sh: $*" >&2; exit 1; }
guest= developer= key= feed=
while [ $# -gt 0 ]; do
    case "$1" in
        --guest)     [ $# -ge 2 ] || die "--guest takes a build directory"; guest=$(cd "$2" && pwd -P); shift 2 ;;
        --developer) developer=--developer; shift ;;
        --updates)
            [ $# -ge 3 ] || die "--updates takes a public key and an address"
            key=$2 feed=$3; shift 3 ;;
        *)           die "unknown argument $1" ;;
    esac
done

# One version, in two files: a release has a new one for a person (release.sh), and the program tells another
# version of itself by the crate's.
person=$(plutil -extract CFBundleShortVersionString raw "$HERE/app/Info.plist")
crate=$(sed -nE 's/^version = "(.*)"$/\1/p' "$HERE/app/Cargo.toml")
[ "$person" = "$crate" ] || die "the app is version $person in Info.plist and $crate in Cargo.toml"

# Which sources these are: a release names them (release.sh).
source=$("$REPO/tools/source-commit.sh" "$REPO")
"$HERE/helper/build.sh"
OUT=$(cd "$THYLACINE_MACRUNNER_BUILD" && pwd -P)
APP=$OUT/Thylacine.app
[ -z "$guest" ] || "$HERE/disk-maker.sh" "$OUT"

echo "==> the app"
# No path of this Mac in it: a panic says where it was in the source, and the crates are under HOME, as
# are the standard library's sources where rustup has them.
SYSROOT=$(rustc --print sysroot)
RUSTFLAGS="--remap-path-prefix=${CARGO_HOME:-$HOME/.cargo}=cargo --remap-path-prefix=$SYSROOT/lib/rustlib/src/rust=rust --remap-path-prefix=$REPO=." \
MACOSX_DEPLOYMENT_TARGET=15.0 CARGO_TARGET_DIR=$OUT/app \
    cargo build --release --locked -j"${THYLACINE_MACRUNNER_JOBS:-6}" --manifest-path "$HERE/app/Cargo.toml"

# The bundle a running app was started from is not taken from under it.
if pgrep -f "^$APP/Contents/" > /dev/null; then die "$APP is running"; fi
rm -rf "${OUT:?}/Thylacine.app" "${OUT:?}/Thylacine.app.dSYM"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/XPCServices" "$APP/Contents/Resources"
cp "$HERE/app/Info.plist" "$APP/Contents/Info.plist"
source=$("$REPO/tools/source-commit.sh" "$REPO" "$source")
[ -z "$source" ] || plutil -insert ThylacineSource -string "$source" "$APP/Contents/Info.plist"
cp "$OUT/app/release/thylacine-mac" "$APP/Contents/MacOS/Thylacine"
cp -R "$OUT/helper/thylacine-vmm.xpc" "$APP/Contents/XPCServices/"
# On whose terms the app is, and all that is linked into it. The helper has its own.
"$OUT/tools/bin/python3" -B "$HERE/licences.py" "$HERE/app/Cargo.toml" "$APP/Contents/Resources/licences"
[ -z "$guest" ] || "$OUT/tools/bin/python3" -B "$HERE/pack-guest.py" $developer "$guest" "$APP/Contents/Resources/guest"
if [ -n "$guest" ]; then
    # The guest's file server opens the disks that this one makes.
    /usr/bin/grep -qxF "$(cat "$OUT/disk/from")" "$APP/Contents/Resources/guest/from" ||
        die "the disk maker comes from $(cat "$OUT/disk/from"), and the guest does not: $(tr '\n' ' ' < "$APP/Contents/Resources/guest/from")"
    mkdir "$APP/Contents/Helpers"
    cp "$OUT/disk/stratum-mkfs" "$APP/Contents/Helpers/"
    "$OUT/tools/bin/python3" -B "$HERE/licences.py" --disk-maker "$APP/Contents/Resources/licences/The disk maker"
    "$OUT/tools/bin/python3" -B "$HERE/licences.py" --system "$APP/Contents/Resources/licences/The system"
fi
[ -z "$feed" ] || "$HERE/updates/into.sh" "$APP" "$key" "$feed"
dsymutil "$APP/Contents/MacOS/Thylacine" -o "$APP.dSYM"
strip -S "$APP/Contents/MacOS/Thylacine"
# What is inside is signed already, the helper with its entitlement; the app has none.
codesign --force --sign - "$APP"
codesign --verify --deep --strict "$APP"
without=(); [ -n "$feed" ] || without=(--without Sparkle.framework/Versions/B/Sparkle)   # app/src/updates.rs opens it for a feed alone
"$OUT/tools/bin/python3" "$HERE/check-macho.py" --macos 15.0 --forbid "$OUT" --forbid "$REPO" --forbid "$HOME" ${without[@]+"${without[@]}"} "$APP"
echo "==> $APP ($(du -sk "$APP" | cut -f1) KiB)"
