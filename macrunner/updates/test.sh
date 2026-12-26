#!/usr/bin/env bash
# Does the app replace itself by a newer version, and by nothing else? With keys made here and a feed on
# this machine, and release.sh to make the newer version's release.
#
# usage: test.sh <the app's program, built> <new directory>
#        test.sh - <new directory>      only what release.sh makes and refuses: no window, on any Mac
# With a program it drives the windows by the Mac's accessibility and leaves settings of org.thylacine.mac
# behind, so that is for a Mac that is nobody's, like GitHub's. Neither touches a keychain.
set -uo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
[ $# = 2 ] || { echo "usage: test.sh <program>|- <new directory>" >&2; exit 2; }
program=$1 PORT=${PORT:-18473}
mkdir "$2" && D=$(cd "$2" && pwd -P) || exit 2
export THYLACINE_MACRUNNER_BUILD=$D/build
mkdir -p "$D/build/dl" "$D/feed" && touch "$D/build/.made-by-macrunner-helper-build"
[ ! -f "${SPARKLE_ARCHIVE:-}" ] || cp "$SPARKLE_ARCHIVE" "$D/build/dl/"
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

# <directory> <version> [<key> [<a setting to leave out>]]: an app of that version, without a guest and
# without its helper.
app() {
    local a=$1/Thylacine.app
    mkdir -p "$a/Contents/MacOS" "$a/Contents/Resources/licences"
    cp "$HERE/../app/Info.plist" "$a/Contents/"
    if [ "$program" = - ]; then printf '#!/bin/sh\n' > "$a/Contents/MacOS/Thylacine"; else cp "$program" "$a/Contents/MacOS/Thylacine"; fi
    chmod 755 "$a/Contents/MacOS/Thylacine"
    plutil -replace CFBundleVersion -string "$2" "$a/Contents/Info.plist"
    plutil -replace CFBundleShortVersionString -string "0.0.$2" "$a/Contents/Info.plist"
    "$HERE/into.sh" "$a" "$(cat "$D/${3:-ours}.public")" "$FEED" > /dev/null || return
    [ -z "${4:-}" ] || plutil -remove "$4" "$a/Contents/Info.plist"
    codesign --force --sign - "$a" 2> /dev/null
}
# <directory of an app>: its image, as dmg.sh makes it
image() {
    ln -s /Applications "$1/Applications"
    hdiutil create -quiet -volname Thylacine -srcfolder "$1" -fs APFS -format ULMO "$1.dmg"
}
version() { plutil -extract CFBundleVersion raw "$1/Thylacine.app/Contents/Info.plist"; }
release() { "$HERE/../release.sh" "$@" > "$D/release" 2>&1; }
# <words>: release.sh said no, and said that
refused() { [ "$r" = 1 ] && /usr/bin/grep -q -- "$1" "$D/release"; }

"$HERE/kept-disk-test.sh" "$D/kept-disk" > "$D/kept-disk.said" 2>&1 & kept=$!
python3 -B "$HERE/feed.py" self-test > /dev/null; say $? "feed.py's own test"
app "$D/old" 1; say $? "an app that knows its feed"
"$HERE/into.sh" "$D/old/Thylacine.app" short "$FEED" 2> /dev/null; [ $? = 1 ]; say $? "a key of another length is refused"
"$HERE/into.sh" "$D/old/Thylacine.app" "$(cat "$D/ours.public")" http://example.org/x 2> /dev/null; [ $? = 1 ]; say $? "a feed without https is refused"
app "$D/Thylacine-0.0.2" 2 && image "$D/Thylacine-0.0.2"; say $? "a newer version"
new=$D/Thylacine-0.0.2.dmg info=$D/Thylacine-0.0.2/Thylacine.app/Contents/Info.plist
app "$D/Thylacine-0.0.3" 3 other; say $? "and one with another key in it"
# What --check of pack-guest.py reads of a guest: a ramfs with the programs that people get, packed.
python3 -B - "$HERE/../../tools" "$D/guest" <<'EOF'; say $? "a guest to give away"
import hashlib, importlib, io, os, sys
tools, out = sys.argv[1:]
sys.path.insert(0, tools)
import mkcpio
people = importlib.import_module("people-image")
with open(people.LIST) as f:
    names = [name for name, ok in people.read_list(f.read()).items() if ok and name[0] != "/"]
ramfs = io.BytesIO()
mkcpio.emit_entry(ramfs, "bin", b"", 0o040755)
for name in names:
    mkcpio.emit_entry(ramfs, name, b"x", 0o100755)
mkcpio.emit_entry(ramfs, "TRAILER!!!", b"", 0)
data = ramfs.getvalue()
os.mkdir(out)
with open(os.path.join(out, "data"), "wb") as f:
    f.write(data)
with open(os.path.join(out, "manifest"), "w") as f:
    f.write(f"thylacine guest 2\nbuild 1\nfile ramfs.cpio {len(data)} 1\nrun 0 {len(data)}\nend {len(data)} {hashlib.sha256(data).hexdigest()}\n")
EOF
# <name> <commit> <whom the guest is for> [<feed> [<version for a person> [<the guest's commits>]]]: the newer version once
# more, with a feed on GitHub
there() {
    local a=$D/$1/Thylacine.app guest=$D/$1/Thylacine.app/Contents/Resources/guest
    mkdir "$D/$1" && cp -R "$D/Thylacine-0.0.2/Thylacine.app" "$a" && cp -R "$D/guest" "$guest" && echo "$3" > "$guest/for" &&
        printf '%b' "${6:-thylacine $2\nstratum $stratum\n}" > "$guest/from" &&
        plutil -replace CFBundleShortVersionString -string "${5:-0.0.2}" "$a/Contents/Info.plist" &&
        plutil -replace SUFeedURL -string "${4:-https://github.com/a/b/releases/download/mac-feed/appcast.xml}" "$a/Contents/Info.plist" &&
        plutil -insert ThylacineSource -string "$2" "$a/Contents/Info.plist" && codesign --force --sign - "$a" 2> /dev/null && image "$D/$1"
}
commit=0123456789abcdef0123456789abcdef01234567 stratum=89abcdef0123456789abcdef0123456789abcdef
# One after another: with a dozen at once hdiutil has been seen to wait for its newfs_apfs for ever.
image "$D/Thylacine-0.0.3"; there good $commit people; there changed-tree $commit-dirty people; there developers $commit 'a developer'
there elsewhere $commit people https://example.org/appcast.xml; there words $commit people '' '0.0.2 & more'
there two-trees $commit people '' '' "thylacine $stratum\nstratum $stratum\n"; there no-stratum $commit people '' '' "thylacine $commit\nstratum $commit-dirty\n"
for i in Thylacine-0.0.3 good changed-tree developers elsewhere words two-trees no-stratum; do [ -f "$D/$i.dmg" ] || say 1 "the image $i"; done

# Not `python3 -m http.server`: that asks the network for this Mac's name first, which can take long.
serve='import http.server, socketserver, sys
socketserver.TCPServer.allow_reuse_address = True
socketserver.ThreadingTCPServer(("127.0.0.1", int(sys.argv[1])), http.server.SimpleHTTPRequestHandler).serve_forever()'
(cd "$D/feed" && exec python3 -c "$serve" "$PORT") > "$D/server" 2>&1 & server=$!
trap 'kill $server 2> /dev/null; wait $server 2> /dev/null; pkill -f "^$D/.*/MacOS/Thylacine" 2> /dev/null' EXIT
for ((i = 0; i < 100; i++)); do curl -s -o "$D/up" "http://127.0.0.1:$PORT/" && break; sleep 0.1; done

# The release.
release "$new" --ed-key-file "$D/other.private"; r=$?; refused 'signed with another key than the app has'; say $? "a release is not signed with a key that the app does not know"
nothing() { [ ! -e "$D/build/release-0.0.2" ] && [ ! -e "$D/build/release.part" ] && ! mount | /usr/bin/grep -q " on $D/build/release-seen "; }
nothing; say $? "and nothing of it is left"
# An image that something else still looks at, as far as release.sh sees of it.
mkdir "$D/busy" && cat > "$D/busy/hdiutil" << 'END'
#!/bin/sh
case " $* " in *" -force "*) ;; " detach "*) echo busy >> "$0.said"; exit 16 ;; esac
exec /usr/bin/hdiutil "$@"
END
chmod 755 "$D/busy/hdiutil"
PATH=$D/busy:$PATH release "$new" --ed-key-file "$D/other.private"; r=$?
refused 'signed with another key than the app has' && [ -s "$D/busy/hdiutil.said" ] && nothing; say $? "nor when the image does not let go at once"
# As its usage says, with the directory that bundle.sh takes when nobody names one.
mkdir -p "$D/tree/macrunner" "$D/tree/build" && cp -R "$HERE" "$HERE/../release.sh" "$D/tree/macrunner/" && ln -s "$D/build" "$D/tree/build/macrunner"
env -u THYLACINE_MACRUNNER_BUILD "$D/tree/macrunner/release.sh" "$new" --ed-key-file "$D/ours.private" > "$D/release" 2>&1 && rm -r "$D/build/release-0.0.2"; say $? "it finds its directory when nobody names one"
printf '# What is new\n\nA picture < a word & "more".\n' > "$D/notes.md"
release "$new" --ed-key-file "$D/ours.private" --notes "$D/notes.md"; r=$?
[ $r = 0 ] && cmp -s "$new" "$D/build/release-0.0.2/Thylacine-0.0.2.dmg"; say $? "a release is the image and its feed"
[ $r = 0 ] || sed 's/^/      /' "$D/release"
/usr/bin/grep -q 'no feed is out yet' "$D/release"; say $? "it is the first"
[ -z "${SHOW:-}" ] || sed 's/^/      /' "$D/release" "$D/build/release-0.0.2/appcast.xml"
sign() { "$D/build/sparkle/bin/sign_update" --ed-key-file "$D/$1.private" "${@:2}"; }
sign ours --verify "$D/build/release-0.0.2/appcast.xml" > /dev/null; say $? "Sparkle's tool takes the feed's signature too"
release "$new" --ed-key-file "$D/ours.private"; r=$?; refused 'is there already'; say $? "a release is not made over another"
printf x >> "$D/build/sparkle/Sparkle.framework/Versions/B/Resources/Info.plist"
"$HERE/sparkle.sh" "$D/build/sparkle" 2> /dev/null; [ $? != 0 ]; say $? "a framework that was changed since is not taken for the one that was made"
rm "$D/build/sparkle/made"; "$HERE/sparkle.sh" "$D/build/sparkle" 2> /dev/null; say $? "and is made anew once nothing says that it is there"
rm -f "$D/feed/"*; cp "$D/build/release-0.0.2/"* "$D/feed/" && rm -r "$D/build/release-0.0.2"
release "$new" --ed-key-file "$D/ours.private"; r=$?; refused 'version 2 is not newer than 2, which is out'; say $? "a version that is out is not released again"
release "$D/Thylacine-0.0.3.dmg" --ed-key-file "$D/other.private"; r=$?; refused 'signed with another key'; say $? "a version with another key is not: no app that is out would take it"
rm "$D/feed/appcast.xml"; release "$new" --ed-key-file "$D/ours.private"; r=$?; refused 'something is at .* already' && nothing; say $? "nor is an image made for an address where one is, though no feed names it"

# What a release on GitHub needs besides: these are refused before the network is asked.
release "$D/changed-tree.dmg" --ed-key-file "$D/ours.private"; r=$?; refused 'does not come from a commit alone'; say $? "an app of a tree with changes is not released"
release "$D/developers.dmg" --ed-key-file "$D/ours.private"; r=$?; refused "this guest is a developer's"; say $? "nor one with a developer's guest"
release "$D/two-trees.dmg" --ed-key-file "$D/ours.private"; r=$?; refused "its guest does not come from there and one commit of Stratum alone: thylacine $stratum, stratum $stratum"; say $? "nor one whose guest is of another commit"
release "$D/no-stratum.dmg" --ed-key-file "$D/ours.private"; r=$?; refused "alone: thylacine $commit, stratum $commit-dirty"; say $? "nor one with a file server that no commit has"
release "$D/elsewhere.dmg" --ed-key-file "$D/ours.private"; r=$?; refused 'this knows releases on GitHub'; say $? "nor one whose feed is somewhere else"
release "$D/words.dmg" --ed-key-file "$D/ours.private"; r=$?; refused 'more in it than numbers and dots'; say $? "nor one whose version could not be part of an address"
cp "$new" "$D/two words.dmg"; release "$D/two words.dmg" --ed-key-file "$D/ours.private"; r=$?; refused 'cannot be the name'; say $? "nor an image that GitHub would give another name"

# GitHub, as far as release.sh asks it: a line in `there` for each address with something at it, with the answer
# and the file behind it. And its program, which writes down what it was told.
export NET=$D/net; mkdir "$NET" && : > "$NET/there"
cat > "$NET/curl" << 'END'
#!/bin/bash
out=/dev/null follow=
while [ $# -gt 1 ]; do case $1 in -o) out=$2; shift 2 ;; -L) follow=yes; shift ;; -w | --max-time) shift 2 ;; *) shift ;; esac; done
echo "$1" >> "$NET/asked"
while read -r at code file; do
    [ "$at" = "$1" ] || continue
    [ -z "$follow" ] || [ "$code" != 302 ] || { cp "$file" "$out"; code=200; }
    printf %s "$code"; exit 0
done < "$NET/there"
printf 404
END
: > "$NET/tags"
cat > "$NET/gh" << 'END'
#!/bin/sh
[ "$1 $2" != "release list" ] || { cat "$NET/tags"; exit; }
printf '%s\n' "$*" >> "$NET/told"
[ ! -e "$NET/fails" ]
END
chmod 755 "$NET/curl" "$NET/gh"
github() { : > "$NET/told"; rm -rf "${D:?}/build/release-0.0.2"; PATH=$NET:$PATH release "$D/good.dmg" --disk "$disk" --ed-key-file "$D/ours.private" --notes "$D/notes.md"; r=$?; }
# The disk that a version leaves behind: a file with holes, its key, and the page of the scenario that made it.
disk=$D/disk
mkdir "$disk" && python3 -B - "$disk/pool.img" <<'EOF' && echo 'what opens it' > "$disk/pool.key"
import os, sys
with open(sys.argv[1], "wb") as f:
    f.truncate(64 << 30)
    for at in 0, 5 << 20, (64 << 30) - 4096:
        os.pwrite(f.fileno(), b"%d" % at * 100, at)
EOF
printf '%s\n' 'thylacine kept disk 1' "archive $(python3 -B "$HERE/../pack-guest.py" --digest "$D/guest" ramfs.cpio)" 'name ada' 'tried {}' > "$disk/kept"; say $? "a disk that this guest has made"
[ "$(sed -n 's/^archive //p' "$disk/kept")" = "$(shasum -a 256 "$D/guest/data" | cut -d' ' -f1)" ]; say $? "it names the archive by what is in it"
no_disk() { PATH=$NET:$PATH release "$D/good.dmg" --ed-key-file "$D/ours.private" "$@"; r=$?; }
no_disk; refused 'a version leaves a disk behind' && nothing; say $? "a version for people is not released without a disk"
mkdir "$D/other-disk" && ln "$disk/pool.img" "$disk/pool.key" "$D/other-disk/" && sed "s/^archive .*/archive $(printf %064d 0)/" "$disk/kept" > "$D/other-disk/kept"
no_disk --disk "$D/other-disk"; refused 'is not a disk that this app.s guest has made' && nothing; say $? "nor with a disk of another guest"
echo mac-0.0.1 > "$NET/tags"
no_disk --disk "$disk"; refused 'out, and not tried by the run that made .*: 0.0.1' && nothing; say $? "nor when its guest was not started on the disk of a version that is out"
: > "$NET/tags"
# What release.sh prints is run as it stands.
publish() { sed '1,/^Nothing is published/d' "$D/release" > "$D/publish"; PATH=$NET:$PATH bash "$D/publish"; }
told() { sed -n "$1p" "$NET/told"; }
out=https://github.com/a/b/releases/download
github; [ $r = 0 ] && /usr/bin/grep -q 'no feed is out yet' "$D/release"; say $? "a release for GitHub, the first"
[ $r = 0 ] || sed 's/^/      /' "$D/release"
"$HERE/kept-disk.sh" unpack "$D/build/release-0.0.2/disk-0.0.2.tar.xz" "$D/again" && cmp -s "$disk/kept" "$D/again/kept" && rm -rf "${D:?}/again"; say $? "the version's disk is with it"
publish; [ "$(wc -l < "$NET/told")" -eq 2 ] && [[ $(told 1) == "release create mac-0.0.2 --repo a/b --target $commit --latest=false "*"/release-0.0.2/good.dmg "*"/release-0.0.2/disk-0.0.2.tar.xz" ]] &&
    [[ $(told 2) == "release create mac-feed --repo a/b --target $commit --latest=false "*"/release-0.0.2/appcast.xml" ]]; say $? "what it prints makes two releases, the image's first"
: > "$NET/told"; touch "$NET/fails"; publish; [ $? != 0 ] && [ "$(wc -l < "$NET/told")" -eq 1 ]; say $? "and no feed when the image's is not made"
rm "$NET/fails"
echo "$out/mac-0.0.2/good.dmg 302" > "$NET/there"; github; refused "something is at $out/mac-0.0.2/good.dmg already"; say $? "an image that is out is not made again when its feed was never published"
echo "$out/mac-0.0.2/good.dmg 429" > "$NET/there"; github; refused "whether something is at $out/mac-0.0.2/good.dmg already cannot be told"; say $? "nor when GitHub does not say, which is no reason for a newer number"
echo "https://github.com/a/b/releases/tag/mac-feed 200" > "$NET/there"; github; refused 'is there, and has no appcast.xml'; say $? "nor is a feed taken for the first when only its file is gone"
echo "https://github.com/a/b/releases/tag/mac-feed 503" > "$NET/there"; github; refused 'whether a feed was out before cannot be told'; say $? "nor when GitHub does not say"
older=$D/old/Thylacine.app/Contents/Info.plist
python3 -B "$HERE/feed.py" make "$new" "$older" "$out/mac-0.0.1/old.dmg" "$(sign ours -p "$new")" > "$D/older.xml" && sign ours "$D/older.xml" > /dev/null &&
    printf '%s\n' "$out/mac-feed/appcast.xml 302 $D/older.xml" "https://github.com/a/b/releases/tag/mac-feed 200" > "$NET/there"
echo mac-0.0.1 > "$NET/tags"; sed -i '' 's/^tried .*/tried 0.0.1/' "$disk/kept"
github; [ $r = 0 ] && /usr/bin/grep -q 'version 1 is out' "$D/release" && publish && [[ $(told 2) == "release upload mac-feed --repo a/b --clobber "*"/release-0.0.2/appcast.xml" ]]; say $? "a version after another takes its feed's place"
[ $r = 0 ] || sed 's/^/      /' "$D/release"
rm -rf "${D:?}/build/release-0.0.2"

rm -rf "${D:?}/disk" "${D:?}/other-disk"

# Which sources an app says that it is made of.
of() { git -C "$D/repo" -c user.name=nobody -c user.email=nobody@example.org "$@" > /dev/null 2>&1; }
source_is() { [ "$("$HERE/../../tools/source-commit.sh" "$D/repo${2:-}" ${3:+"$3"})" = "$1" ]; }
mkdir "$D/repo" && of init && echo x > "$D/repo/a" && echo ignored > "$D/repo/.gitignore" && of add . && of commit -m one; head=$(git -C "$D/repo" rev-parse HEAD)
touch "$D/repo/ignored"; source_is "$head"; say $? "an app of a clean tree names its commit"
source_is "$head" '' "$head"; say $? "and one whose tree is as it was when the build began"
source_is "$head-dirty" '' "$head-dirty" && source_is "$head-dirty" '' $commit; say $? "a tree that was another then is no commit's"
mkdir "$D/repo/.cargo" && touch "$D/repo/.cargo/config.toml"; source_is "$head-dirty"; say $? "with a file that git does not know it is no commit's alone"
rm -r "$D/repo/.cargo"; echo y >> "$D/repo/a"; source_is "$head-dirty"; say $? "nor with a change"
mkdir "$D/repo/copy"; source_is '' /copy; say $? "a copy that is no checkout names none"

# <key> <Info.plist>: a feed that release.sh would not make
feed() {
    local s
    rm -f "$D/feed/"*; cp "$new" "$D/feed/"
    s=$(sign "$1" -p "$new") && python3 -B "$HERE/feed.py" make "$new" "$2" "http://127.0.0.1:$PORT/${new##*/}" "$s" > "$D/feed/appcast.xml" &&
        sign "$1" "$D/feed/appcast.xml" > /dev/null
}
sed 's/org\.thylacine\.mac/org.example.other/' "$info" > "$D/another.plist"
feed ours "$D/another.plist" && ! python3 -B "$HERE/feed.py" newest "$D/feed/appcast.xml" "$info" 2> "$D/why"; say $? "a feed of another app is none for this one"
/usr/bin/grep -q "another app's" "$D/why"; say $? "for that reason"
feed ours "$info" && [ "$(python3 -B "$HERE/feed.py" newest "$D/feed/appcast.xml" "$info")" = 2 ]; say $? "one of this app is"
printf ' ' >> "$D/feed/appcast.xml"; python3 -B "$HERE/feed.py" newest "$D/feed/appcast.xml" "$info" > /dev/null; say $? "blanks behind the signature say nothing"
printf '<x/>' >> "$D/feed/appcast.xml"; ! python3 -B "$HERE/feed.py" newest "$D/feed/appcast.xml" "$info" 2> /dev/null; say $? "anything else there does"
wait $kept; r=$?; cat "$D/kept-disk.said"; say $r "the disks that versions leave behind"
sum() { echo "updates: $([ $bad = 0 ] && echo 'all right' || echo 'NOT all right')"; exit $bad; }
[ "$program" != - ] || sum

python3 -B "$HERE/../check-macho.py" --macos 15.0 "$D/old/Thylacine.app"; say $? "the app's programs are for this Mac alone, whole, and find each other"
# <process> <button>: presses it, in whichever window it is
press() {
    osascript -e 'tell application "System Events"' -e "tell (first process whose unix id is $1)" -e 'repeat with w in windows' \
        -e "if exists button \"$2\" of w then" -e "click button \"$2\" of w" -e 'return "pressed"' -e 'end if' -e 'end repeat' -e 'end tell' -e 'end tell' 2>> "$D/press" |
        /usr/bin/grep -q pressed
}
titles() { osascript -e "tell application \"System Events\" to tell (first process whose unix id is $1) to get {name, value of static texts, name of buttons} of every window" 2>&1; }
# <name of the run> [<app>]: starts the old app, which has no guest and says so. The alert's other button asks for
# updates; what installs one is pressed. Sets step: 1 asked, 2 told to install, 3 told to start the new one.
# It ends at Sparkle's own word for a failure: the app's alert has the word error in it as well. The app hears of
# the failure when that window is closed.
try() {
    local at=$D/run.$1 pid i
    step=1
    mkdir "$at" && cp -R "${2:-$D/old}/Thylacine.app" "$at/" && defaults write org.thylacine.mac SUEnableAutomaticChecks -bool NO
    "$at/Thylacine.app/Contents/MacOS/Thylacine" --answer 'Check for Updates…' > "$at/said" 2>&1 & pid=$!
    for ((i = 0; i < 60; i++)); do
        sleep 1
        kill -0 $pid 2> /dev/null || break
        titles $pid > "$at/windows"
        ! /usr/bin/grep -q 'Update Error!' "$at/windows" || break
        case $step in
        1) press $pid 'Install Update' && step=2 ;;
        2) press $pid 'Install and Relaunch' && step=3 ;;
        esac
    done
    echo "      $1: step $step after $i s; version $(version "$at")"
    [ $step = 3 ] || cut -c1-600 "$at/windows"
    screencapture -x "$D/shot-$1.png"
    for ((i = 0; i < 20 && step == 3; i++)); do [ "$(version "$at")" = 2 ] && pgrep -f "^$at/Thylacine.app/Contents/MacOS/" > /dev/null && break; sleep 1; done
    sed 's/^/      said: /' "$at/said" | head -8
    if [ $step = 2 ] && press $pid 'Cancel Update'; then
        for ((i = 0; i < 10; i++)); do sleep 1; ! /usr/bin/grep -q "does not take this one's place" "$at/said" || break; done
    fi
    [ $step = 3 ] || { pkill -f "^$at/"; sleep 2; }
}
# <run> <words>: Sparkle said that it did not work, and why
shown() { /usr/bin/grep -q 'Update Error!' "$D/run.$1/windows" && /usr/bin/grep -q -- "$2" "$D/run.$1/windows"; }
bad_feed='The update feed is improperly signed' bad_archive='The update is improperly signed' no_feed='An error occurred while parsing the update feed'

rm -f "$D/feed/"*; release "$new" --ed-key-file "$D/ours.private" --notes "$D/notes.md" && cp "$D/build/release-0.0.2/"* "$D/feed/"; say $? "the release is out"
try right; [ "$(version "$D/run.right")" = 2 ]; say $? "the app is the newer version"
pgrep -f "^$D/run.right/Thylacine.app/Contents/MacOS/" > /dev/null; say $? "and runs again"
/usr/bin/grep -q 'a newer version is with its installer' "$D/run.right/said" && ! /usr/bin/grep -q "does not take this one's place" "$D/run.right/said"; say $? "the old one knew that it waits"
codesign --verify --deep --strict "$D/run.right/Thylacine.app"; say $? "its signature is whole"
pkill -f "^$D/run.right/" ; sleep 2

# The feed is ours, and the archive was changed after it was signed. It is fetched, so a feed like this one is
# believed; those that follow differ from it in the one thing that each is named for.
feed ours "$info" && printf x >> "$D/feed/${new##*/}"
try changed; [ "$(version "$D/run.changed")" = 1 ]; say $? "a changed archive is not taken"
[ $step = 2 ] && shown changed "$bad_archive"; say $? "and the person is told, once it was fetched"
[ "$(/usr/bin/grep -oE "is with its installer|does not take this one's place" "$D/run.changed/said" | tr '\n' ';')" = "is with its installer;does not take this one's place;" ]; say $? "the app does not wait for it"

feed other "$info" && try other; [ "$(version "$D/run.other")" = 1 ]; say $? "with a feed that another key has signed the app stays what it is"
[ $step = 1 ] && shown other "$bad_feed"; say $? "and the person is told, before there is anything to install"
# Sparkle takes one like that after 20 days of nothing better, unless the app forbids it.
long() { defaults write org.thylacine.mac SUInitialFailedFeedSigningValidationDate -date '2026-01-01 00:00:00 +0000'; }
long; try long; [ $step = 1 ] && shown long "$bad_feed"; say $? "nor does it take one when that has gone on for months"
app "$D/lax" 1 ours SUSignedFeedFailureExpirationInterval && long && try lax "$D/lax"; [ $step = 2 ]; say $? "an app without the rule for that would look at it"
[ "$(version "$D/run.lax")" = 1 ] && shown lax "$bad_archive"; say $? "and refuse only the archive"
defaults delete org.thylacine.mac SUInitialFailedFeedSigningValidationDate 2> /dev/null

feed ours "$D/another.plist" && try another; [ $step = 1 ] && shown another "$no_feed"; say $? "a feed of another app with the same key is refused"
sum
