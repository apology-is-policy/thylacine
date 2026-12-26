#!/usr/bin/env bash
# Does the app replace itself by a newer version, and by nothing else? With a key made here and a feed on
# this machine. It drives the windows by the Mac's accessibility and leaves settings of
# org.thylacine.mac behind, so it is for a Mac that is nobody's, like GitHub's.
#
# usage: test.sh <the app's program, built> <new directory>
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
[ $# = 2 ] || { echo "usage: test.sh <program> <new directory>" >&2; exit 2; }
program=$1 PORT=${PORT:-18473}
mkdir "$2" && D=$(cd "$2" && pwd -P) || exit 2
export THYLACINE_MACRUNNER_BUILD=$D/build
bad=0
say() { if [ "$1" = 0 ]; then echo "ok    $2"; else echo "FAIL  $2"; bad=1; fi; }
FEED=http://127.0.0.1:$PORT/appcast.xml

# A key pair. Sparkle's tools take the private half as its 32 bytes in base64.
openssl_=$(ls /opt/homebrew/opt/openssl@3/bin/openssl 2> /dev/null || echo openssl)
pair() {
    "$openssl_" genpkey -algorithm ed25519 -outform DER -out "$D/$1.der" &&
        tail -c 32 "$D/$1.der" | base64 > "$D/$1.private" &&
        "$openssl_" pkey -inform DER -in "$D/$1.der" -pubout -outform DER | tail -c 32 | base64 > "$D/$1.public"
}
pair ours && pair other || { echo "no keys"; exit 2; }

# <directory> <version> [<public key>]: an app of that version, without a guest and without its helper.
app() {
    local a=$1/Thylacine.app
    mkdir -p "$a/Contents/MacOS" "$a/Contents/Resources/licences"
    cp "$HERE/../app/Info.plist" "$a/Contents/" && cp "$program" "$a/Contents/MacOS/Thylacine"
    plutil -replace CFBundleVersion -string "$2" "$a/Contents/Info.plist"
    plutil -replace CFBundleShortVersionString -string "0.0.$2" "$a/Contents/Info.plist"
    "$HERE/into.sh" "$a" "$(cat "$D/${3:-ours}.public")" "$FEED" > /dev/null && codesign --force --sign - "$a" 2> /dev/null
}
version() { plutil -extract CFBundleVersion raw "$1/Thylacine.app/Contents/Info.plist"; }
app "$D/old" 1; say $? "an app that knows its feed"
python3 -B "$HERE/../check-macho.py" --macos 15.0 "$D/old/Thylacine.app"; say $? "its programs are for this Mac alone, whole, and find each other"
"$HERE/into.sh" "$D/old/Thylacine.app" short "$FEED" 2> /dev/null; [ $? = 1 ]; say $? "a key of another length is refused"
"$HERE/into.sh" "$D/old/Thylacine.app" "$(cat "$D/ours.public")" http://example.org/x 2> /dev/null; [ $? = 1 ]; say $? "a feed without https is refused"
app "$D/new" 2; mkdir "$D/feed"
(cd "$D/new" && ditto -c -k --keepParent Thylacine.app "$D/Thylacine-2.zip")
T=$D/build/sparkle/bin

(cd "$D/feed" && exec python3 -m http.server --bind 127.0.0.1 "$PORT") > "$D/server" 2>&1 & server=$!
trap 'kill $server 2> /dev/null; pkill -f "^$D/.*/MacOS/Thylacine" 2> /dev/null' EXIT

# <key> : the feed with version 2, signed with that key
feed() {
    rm -f "$D/feed/"*; cp "$D/Thylacine-2.zip" "$D/feed/"
    "$T/generate_appcast" --ed-key-file "$D/$1.private" --download-url-prefix "http://127.0.0.1:$PORT/" -o "$D/feed/appcast.xml" "$D/feed" > "$D/appcast.$1" 2>&1 || { cat "$D/appcast.$1"; return 1; }
}
press() { osascript -e "tell application \"System Events\" to tell (first process whose unix id is $1) to $2" 2>> "$D/press"; }
titles() { osascript -e "tell application \"System Events\" to tell (first process whose unix id is $1) to get {name, value of static texts, name of buttons} of every window" 2>&1; }
# <name of the run> : starts the old app, which has no guest and says so. The alert's other button asks for updates;
# what installs one is pressed. Sets step: 1 asked, 2 told to install, 3 told to start the new one
try() {
    local at=$D/run.$1 pid i
    step=1
    mkdir "$at" && cp -R "$D/old/Thylacine.app" "$at/" && defaults write org.thylacine.mac SUEnableAutomaticChecks -bool NO
    "$at/Thylacine.app/Contents/MacOS/Thylacine" --answer 'Check for Updates…' > "$at/said" 2>&1 & pid=$!
    for ((i = 0; i < 60; i++)); do
        sleep 1
        kill -0 $pid 2> /dev/null || break
        titles $pid > "$at/windows"
        ! /usr/bin/grep -qi 'error' "$at/windows" || break
        case $step in
        1) press $pid 'click button "Install Update" of window 1' > /dev/null && step=2 ;;
        2) press $pid 'click button "Install and Relaunch" of window 1' > /dev/null && step=3 ;;
        esac
    done
    echo "      $1: step $step after $i s; version $(version "$at")"
    [ $step = 3 ] || cut -c1-600 "$at/windows"
    screencapture -x "$D/shot-$1.png"
    for ((i = 0; i < 20 && step == 3; i++)); do [ "$(version "$at")" = 2 ] && pgrep -f "^$at/Thylacine.app/Contents/MacOS/" > /dev/null && break; sleep 1; done
    sed 's/^/      said: /' "$at/said" | head -8
}

feed ours; say $? "a feed that is signed"
try right; [ "$(version "$D/run.right")" = 2 ]; say $? "the app is the newer version"
pgrep -f "^$D/run.right/Thylacine.app/Contents/MacOS/" > /dev/null; say $? "and runs again"
/usr/bin/grep -q 'a newer version waits for the end' "$D/run.right/said"; say $? "the old one knew that it waits"
codesign --verify --deep --strict "$D/run.right/Thylacine.app"; say $? "its signature is whole"
pkill -f "^$D/run.right/" ; sleep 2

feed other; say $? "a feed that another key has signed"
try other; [ "$(version "$D/run.other")" = 1 ]; say $? "the app stays what it is"
[ $step = 1 ] && /usr/bin/grep -qi error "$D/run.other/windows"; say $? "and the person is told, before there is anything to install"
pkill -f "^$D/run.other/"; sleep 2

# The feed is ours, and the archive was changed after it was signed.
feed ours && printf x >> "$D/feed/Thylacine-2.zip"
try changed; [ "$(version "$D/run.changed")" = 1 ]; say $? "a changed archive is not taken"
[ $step = 2 ] && /usr/bin/grep -qi error "$D/run.changed/windows"; say $? "and the person is told, once it was fetched"
echo "updates: $([ $bad = 0 ] && echo 'all right' || echo 'NOT all right')"
exit $bad
