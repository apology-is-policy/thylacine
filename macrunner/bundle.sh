#!/usr/bin/env bash
# Put Thylacine.app together: the hidden helper (helper/build.sh), the app, and the bundle around both
# (docs/MAC-RUNNER.md 4.7).
#
# usage: bundle.sh [--guest <build directory> [--developer]]
#   --guest       what tools/build.sh built there goes into the bundle, for the app to make a person's
#                 system from at its first run. Without it the app has none, and --boot names one
#   --developer   that guest may have an owner whose passwords are public (pack-guest.py)
#   THYLACINE_MACRUNNER_BUILD, THYLACINE_MACRUNNER_JOBS   as for helper/build.sh
# Needs what helper/build.sh needs, and cargo. Leaves in the build directory:
#   Thylacine.app        signed ad hoc, checked by check-macho.py
#   Thylacine.app.dSYM   the app's debugging symbols, not shipped
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/.." && pwd)
export THYLACINE_MACRUNNER_BUILD=${THYLACINE_MACRUNNER_BUILD:-$REPO/build/macrunner}
die() { echo "bundle.sh: $*" >&2; exit 1; }
guest= developer=
while [ $# -gt 0 ]; do
    case "$1" in
        --guest)     [ $# -ge 2 ] || die "--guest takes a build directory"; guest=$(cd "$2" && pwd -P); shift 2 ;;
        --developer) developer=--developer; shift ;;
        *)           die "unknown argument $1" ;;
    esac
done

"$HERE/helper/build.sh"
OUT=$(cd "$THYLACINE_MACRUNNER_BUILD" && pwd -P)
APP=$OUT/Thylacine.app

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
cp "$OUT/app/release/thylacine-mac" "$APP/Contents/MacOS/Thylacine"
cp -R "$OUT/helper/thylacine-vmm.xpc" "$APP/Contents/XPCServices/"
# On whose terms the app is, and all that is linked into it. The helper has its own.
"$OUT/tools/bin/python3" -B "$HERE/licences.py" "$HERE/app/Cargo.toml" "$APP/Contents/Resources/licences"
[ -z "$guest" ] || "$OUT/tools/bin/python3" -B "$HERE/pack-guest.py" $developer "$guest" "$APP/Contents/Resources/guest"
[ -z "$guest" ] || "$OUT/tools/bin/python3" -B "$HERE/licences.py" --system "$APP/Contents/Resources/licences/The system"
dsymutil "$APP/Contents/MacOS/Thylacine" -o "$APP.dSYM"
strip -S "$APP/Contents/MacOS/Thylacine"
# The helper inside is signed already, with its entitlement; the app has none.
codesign --force --sign - "$APP"
codesign --verify --deep --strict "$APP"
"$OUT/tools/bin/python3" "$HERE/check-macho.py" --macos 15.0 --forbid "$OUT" --forbid "$REPO" --forbid "$HOME" "$APP"
echo "==> $APP ($(du -sk "$APP" | cut -f1) KiB)"
