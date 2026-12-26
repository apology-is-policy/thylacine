#!/usr/bin/env bash
# The framework that replaces the app by a newer version of itself (docs/MAC-RUNNER.md 4.7), as the app
# carries it: the release named here by its sum, for arm64 alone, without its services for an app in a
# sandbox and its headers, and signed ad hoc like the rest of the app.
#
# usage: sparkle.sh <directory>     what it holds is made anew, unless this script has made it from this release:
#                                   Sparkle.framework, LICENSE, and in bin the publisher's tools: generate_keys,
#                                   which makes the key once, by hand, and sign_update for release.sh
#   THYLACINE_MACRUNNER_BUILD       the archive is kept in its dl/
set -euo pipefail

VERSION=2.11.1
SUM=d1ab0b72bb04127d1bc3c530a65521a69399149c772d18937e4b5a18a73ade98

die() { echo "sparkle.sh: $*" >&2; exit 1; }
[ $# = 1 ] || die "usage: sparkle.sh <directory>"
to=$1 dl=${THYLACINE_MACRUNNER_BUILD:?}/dl
archive=$dl/Sparkle-$VERSION.tar.xz
sum() { shasum -a 256 "$1" | cut -d' ' -f1; }
made="$SUM by $(sum "${BASH_SOURCE[0]}")"
if [ "$(cat "$to/made" 2> /dev/null)" = "$made" ]; then
    codesign --verify --deep --strict "$to/Sparkle.framework"
    exit 0
fi

mkdir -p "$dl"
if [ ! -f "$archive" ]; then
    echo "==> fetching Sparkle $VERSION"
    curl -fsSL --retry 2 -o "$archive.part" "https://github.com/sparkle-project/Sparkle/releases/download/$VERSION/Sparkle-$VERSION.tar.xz"
    mv "$archive.part" "$archive"
fi
[ "$(sum "$archive")" = "$SUM" ] || die "$archive is not what is pinned here: sha256 $(sum "$archive")"

rm -rf "${to:?}/made" "${to:?}/Sparkle.framework" "${to:?}/LICENSE" "${to:?}/bin"
mkdir -p "$to"
tar xf "$archive" -C "$to" ./Sparkle.framework ./LICENSE ./bin/sign_update ./bin/generate_keys
F=$to/Sparkle.framework
for x in XPCServices Headers PrivateHeaders Modules; do
    rm "${F:?}/$x"
    rm -r "${F:?}/Versions/B/$x"
done
for f in Sparkle Autoupdate Updater.app/Contents/MacOS/Updater; do
    lipo -thin arm64 -output "$to/thin" "$F/Versions/B/$f"
    chmod 755 "$to/thin"
    mv "$to/thin" "$F/Versions/B/$f"
done
# What is inside is signed first.
for x in Autoupdate Updater.app .; do codesign --force --sign - "$F/Versions/B/$x"; done
codesign --verify --deep --strict "$F"
echo "$made" > "$to/made"
