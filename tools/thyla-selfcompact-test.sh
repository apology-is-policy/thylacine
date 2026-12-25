#!/usr/bin/env bash
# Discrimination test for tools/thyla-selfcompact.sh's progress gate.
# usage: thyla-selfcompact-test.sh [script under test]   (default: the sibling script)
# Runs the gate half only: a copy cut right after the state + ledger writes, so
# nothing types into tmux, arms a watcher or calls yip. tmux is a stub on PATH.
# A mutant of the script that weakens the gate must turn some leg red.
set -u
SUT=${1:-$(dirname "$0")/thyla-selfcompact.sh}
SUT=$(cd "$(dirname "$SUT")" && pwd)/$(basename "$SUT")
W=$(mktemp -d "${TMPDIR:-/tmp}/govtest.XXXXXX")
cd "$W" || exit 1
mkdir bin state
printf '#!/bin/sh\nexit 1\n' > bin/tmux; chmod +x bin/tmux
awk '{print} /^printf .*>> "\$LOG"$/ {print "exit 0"; exit}' "$SUT" > gate.sh
grep -q '^exit 0$' gate.sh || { echo "TEST BROKEN: no ledger line to cut at"; exit 2; }
g() { git -c user.name=t -c user.email=t@t "$@"; }
git init -q repo && (cd repo && echo a > README && g add README && g commit -qm a)
git -C repo worktree add -q ../repo-task -b task
git -C repo worktree add -q ../repo-peer -b peer
git init -q other && (cd other && echo o > f && g add f && g commit -qm o)
REPO=$(cd repo && pwd -P)
ENC=$(printf '%s' "$REPO" | sed 's|/|-|g')
note() { { printf 'resume note for the governor test. %0200d\n\nWorking set:\n- README\n' 0; } > "state/$ENC.note"; }
commit_in() { (cd "$1" && echo "$RANDOM" >> README && g commit -qam x); }
pass=0; fail=0
# run <label> <check|write> <want rc> <want regex in output>
run() {
    note
    local out rc args=()
    [ "$2" = check ] && args=(--check)
    out=$(cd "$REPO" && PATH="$W/bin:$PATH" TMUX_PANE=%test THYLA_SELFCOMPACT_DIR="$W/state" bash "$W/gate.sh" "${args[@]}" test 2>&1)
    rc=$?
    if [ "$rc" = "$3" ] && printf '%s\n' "$out" | grep -Eq -- "$4"; then
        pass=$((pass + 1)); echo "ok   $1"
    else
        fail=$((fail + 1)); echo "FAIL $1 (rc=$rc, want $3 + /$4/)"; printf '%s\n' "$out" | sed 's/^/     | /'
    fi
}
ST="state/$ENC.state"; TR="state/$ENC.trees"

# Old semantics, no trees file.
run "first"                   write 0 "verdict  : allow -- first self-compaction"
run "static 1/2"              write 0 "static at repo@[0-9a-f]{12} \(1/2"
run "static belays"           write 3 "BELAYED"
commit_in repo
run "launch tree moved"       write 0 "allow -- moved: repo@"
# The control: a task-tree commit is NOT progress while undeclared.
commit_in repo-task
run "undeclared task: 1/2"    write 0 "static at repo@[0-9a-f]{12} \(1/2"
# Declared trees: the set changes, so the key moves once.
printf '%s\n' "$(cd repo-task && pwd -P)" > "$TR"
run "declaring moves the set" write 0 "allow -- moved: repo@[0-9a-f]{12} -> repo@[0-9a-f]{12} repo-task@"
run "declared static 1/2"     write 0 "static at repo@[0-9a-f]{12} repo-task@[0-9a-f]{12} \(1/2"
commit_in repo-task
run "declared task moved"     write 0 "allow -- moved: .*repo-task@"
grep -q '^last_set=repo@[0-9a-f]*\\ repo-task@' "$ST" && { pass=$((pass+1)); echo "ok   last_set quoted"; } || { fail=$((fail+1)); echo "FAIL last_set quoted"; cat "$ST"; }
run "last set round-trips"    check 0 "trees    : repo@[0-9a-f]{12} repo-task@[0-9a-f]{12}   \(last: repo@[0-9a-f]{12} repo-task@[0-9a-f]{12}\)"
# A peer's commit does not count; its tree is not declared.
commit_in repo-peer
run "peer commit: 1/2"        write 0 "\(1/2"
commit_in repo-peer
run "peer commit: belays"     write 3 "no HEAD has moved .* across 2 consecutive"
# The launch tree listed in its own trees file is not counted twice.
printf '%s\n%s\n' "$REPO" "$(cd repo-task && pwd -P)" > "$TR"
run "launch tree listed: same set" check 3 "BELAYED"
# Refusals, all before any state is written.
before=$(cat "$ST")
printf 'repo-task\n' > "$TR";                          run "relative path refused"  check 1 "not an absolute path"
printf '%s\n' "$W/nowhere" > "$TR";                    run "missing tree refused"   check 1 "is not a git worktree"
printf '%s\n' "$(cd other && pwd -P)" > "$TR";         run "other repo refused"     check 1 "worktree of another repository"
printf '%s\n' "$(cd repo-task && pwd -P)" > "$TR"; echo dirt >> repo-task/README
run "dirty declared tree refused" check 1 "uncommitted tracked change\(s\) in the declared tree"
(cd repo-task && git checkout -q README)
[ "$(cat "$ST")" = "$before" ] && { pass=$((pass+1)); echo "ok   refusals wrote no state"; } || { fail=$((fail+1)); echo "FAIL refusals wrote state"; }
# A scratch repository counts only by the word, and only one that is not this one.
O=$(cd other && pwd -P)
printf 'scratch %s\n' "$O" > "$TR"
run "scratch: the set moves"  write 0 "allow -- moved: .* -> repo@[0-9a-f]{12} other@"
run "scratch static 1/2"      write 0 "static at repo@[0-9a-f]{12} other@[0-9a-f]{12} \(1/2"
run "scratch static belays"   write 3 "no HEAD has moved"
(cd other && echo p >> f && g commit -qam p)
run "scratch commit counts"   write 0 "allow -- moved: .*other@"
printf 'scratch %s\n' "$(cd repo-task && pwd -P)" > "$TR"
run "scratch: this repository refused" check 1 "declare it without 'scratch'"
printf 'scratch other\n' > "$TR";                       run "scratch: relative path refused" check 1 "not an absolute path"
printf 'scratch %s\n' "$O" > "$TR"; echo dirt >> other/f
run "scratch: dirty tree refused" check 1 "uncommitted tracked change\(s\) in the declared tree"
(cd other && git checkout -q f)
printf '%s\n' "$before" > "$ST"
# Comments and blank lines are skipped.
printf '# task tree\n\n%s\n' "$(cd repo-task && pwd -P)" > "$TR"
run "comments skipped"        check 3 "BELAYED"
# Legacy state (before the tree set): no trees file -> the old comparison.
rm -f "$TR"
H=$(git -C repo rev-parse HEAD)
printf 'last_head=%s\nno_progress=1\n' "$H" > "$ST"
run "legacy, no trees: belays" check 3 "BELAYED"
printf 'last_head=%s\nno_progress=1\n' "0000000000000000000000000000000000000000" > "$ST"
run "legacy, no trees: moved" check 0 "allow -- moved: repo@000000000000 -> repo@"
# Legacy state with a trees file: the count restarts once.
printf 'last_head=%s\nno_progress=1\n' "$H" > "$ST"
printf '%s\n' "$(cd repo-task && pwd -P)" > "$TR"
run "legacy + trees: restarts" check 0 "the count restarts with the declared trees"
echo "RESULT pass=$pass fail=$fail ($W)"
[ "$fail" = 0 ]
