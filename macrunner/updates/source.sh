#!/usr/bin/env bash
# Which sources a tree has, for an app that is made of it: the commit, with -dirty behind it if anything in the
# tree is not in that commit, a file that git does not know included. Nothing for a copy that is no checkout.
#
# usage: source.sh <tree>
set -euo pipefail

[ "$(git -C "$1" rev-parse --show-cdup 2> /dev/null || echo none)" = "" ] || exit 0
changed=$(git -C "$1" status --porcelain --untracked-files=normal)
echo "$(git -C "$1" rev-parse HEAD)${changed:+-dirty}"
