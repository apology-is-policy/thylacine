#!/usr/bin/env bash
# Give an app what it needs to replace itself by a newer version (docs/MAC-RUNNER.md 4.7): the framework,
# the address where newer versions are announced, and the key that they are signed with.
#
# usage: into.sh <app> <public key> <feed>     the app is signed again after this
#   <public key>   32 bytes in base64
#   <feed>         an address by https, or a test's on this Mac
#   THYLACINE_MACRUNNER_BUILD   as for sparkle.sh, which leaves sparkle/ there
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
die() { echo "into.sh: $*" >&2; exit 1; }
[ $# = 3 ] || die "usage: into.sh <app> <public key> <feed>"
app=$1 key=$2 feed=$3
[ "$(printf %s "$key" | base64 -D 2> /dev/null | wc -c)" -eq 32 ] || die "'$key' is no public key: 32 bytes in base64"
case "$feed" in https://?*|http://127.0.0.1:?*) ;; *) die "'$feed' is no address of a feed" ;; esac

"$HERE/sparkle.sh" "${THYLACINE_MACRUNNER_BUILD:?}/sparkle"
mkdir -p "$app/Contents/Frameworks" "$app/Contents/Resources/licences"
cp -R "$THYLACINE_MACRUNNER_BUILD/sparkle/Sparkle.framework" "$app/Contents/Frameworks/"
cp "$THYLACINE_MACRUNNER_BUILD/sparkle/LICENSE" "$app/Contents/Resources/licences/Sparkle.txt"
printf '\nSparkle, which looks for newer versions of the app, is beside its program, with its terms in Sparkle.txt.\n' \
    >> "$app/Contents/Resources/licences/What the app is made of.txt"

info() { plutil -insert "$1" "-$2" "$3" "$app/Contents/Info.plist"; }
info SUFeedURL string "$feed"
info SUPublicEDKey string "$key"
# The archive's signature is looked at before anything in it is, and the feed has to have one too.
info SUVerifyUpdateBeforeExtraction bool YES
info SURequireSignedFeed bool YES
# It has to stay so. Sparkle would believe a feed with a bad signature once 20 days have gone by with nothing
# better, so that an app whose Developer ID vouches for it can change its key. This one has none.
info SUSignedFeedFailureExpirationInterval integer 0
# One key may sign the feeds of several apps, and each takes its own.
info SURequireFeedBundleIdentifier bool YES
# No version comes without the person's yes.
info SUAllowsAutomaticUpdates bool NO
