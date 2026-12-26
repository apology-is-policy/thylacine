#!/usr/bin/env bash
# Which sources a tree has, for what is made of it: the commit, with -dirty behind it if anything in the tree is not
# in that commit, a file that git does not know included. Nothing for a copy that is no checkout.
#
# usage: source-commit.sh <tree> [<what this said when the work began>]
# A tree that says something else by the end was used while it changed: that is -dirty too.
set -euo pipefail

[ "$(git -C "$1" rev-parse --show-cdup 2> /dev/null || echo none)" = "" ] || exit 0
changed=$(git -C "$1" status --porcelain --untracked-files=normal)
now=$(git -C "$1" rev-parse HEAD)${changed:+-dirty}
[ "${2:-$now}" = "$now" ] || now=${now%-dirty}-dirty
echo "$now"
