#!/usr/bin/env bash
# Self-compaction: type /compact into my own tmux pane, having first proved it
# is safe and earned.
#
#   thyla-selfcompact.sh --check [reason]   report the verdict, change nothing
#   thyla-selfcompact.sh [reason]           compact, if every precondition holds
#
# WHY THIS EXISTS: /compact is mechanical work a human was doing by hand at
# every context boundary, plus a manual re-paste of the last message. The paste
# is automated by ~/.claude/resume-note.py; this is the other half.
#
# EVERY LINK WAS MEASURED BEFORE THIS WAS WRITTEN, not assumed:
#   * tmux sets $TMUX_PANE to a unique pane id in every process it starts, so a
#     pane can address ITSELF with no naming scheme to keep in sync.
#   * send-keys reaches my own input box (probed with a runtime-computed value,
#     against a control proving it was absent beforehand -- grepping for a
#     literal self-matches, because the pane renders the command containing it).
#   * C-u retracts it cleanly.
#   * Enter submits, and a leading `/` executes as a COMMAND rather than
#     arriving as literal text -- proven with `/copy`, verified out-of-band by
#     the clipboard and by /tmp/claude-501/response.md carrying the marker.
#
# THE GOVERNOR IS THE POINT, NOT THE KEYSTROKES. An unattended compact/resume
# cycle can run forever, and the dangerous shape is not a runaway -- it is a
# QUIET one: hit a problem, compact, come back with less context, fail the same
# way, compact again. Each turn looks like progress and none is. A simple
# iteration cap cannot catch that, because the pathological case sits under it.
# So the gate is EVIDENCE OF PROGRESS: a HEAD this session lands work in must
# have moved since the last self-compact -- the launch tree's, or that of a
# task worktree the session declared (see the progress gate). Two consecutive
# compactions with every such HEAD static belay the mechanism and hand back to
# the operator, who is the only one who can tell "stuck" from "thinking".
#
# DEFAULT IS REFUSE. Every precondition failure prints why and exits non-zero.
set -uo pipefail

STATE_DIR="${THYLA_SELFCOMPACT_DIR:-$HOME/.claude/thyla-selfcompact}"   # overridable so the gate can be tested without touching real state
LOG="$STATE_DIR/log.tsv"
YIP="$HOME/.local/bin/yip"
BELAY_AT=2                      # consecutive no-progress compactions tolerated

CHECK=0
[ "${1:-}" = "--check" ] && { CHECK=1; shift; }
REASON="${*:-unspecified}"

say()  { printf '  %s\n' "$*"; }
deny() { printf 'thyla-selfcompact: REFUSED -- %s\n' "$*" >&2; exit 1; }

# --- who am I -------------------------------------------------------------
# ROLE is a human-readable label for the report + ledger ONLY. The belay GATE
# must NOT key on it: @thyla-role is a per-pane tmux annotation that can be
# mis-set or drift, and the state dir is shared across every worktree. Observed
# 2026-08-19: a main pane tagged `aux`, so main's belay state landed in the
# shared aux.state; since two trees' HEADs always differ, the gate read "HEAD
# moved" on every compaction and never belayed -- the one governor this script
# exists for, silently defeated. The gate keys on the git TOPLEVEL instead,
# which the process owns intrinsically and no tmux option can misroute -- the
# SAME stable key the note slot below already uses.
ROLE=$(tmux show-options -pv @thyla-role 2>/dev/null || true)
[ -n "$ROLE" ] || ROLE=$(basename "$(git rev-parse --show-toplevel 2>/dev/null || echo unknown)")
TOPLEVEL=$(git rev-parse --show-toplevel 2>/dev/null || echo "")
ENC=$(printf '%s' "$TOPLEVEL" | sed 's|/|-|g')
STATE="$STATE_DIR/$ENC.state"

# The note slot is keyed by the ENCODED PROJECT PATH. This comment used to add
# that `basename(dirname(transcript))` IS this exact string on the consumer
# side -- "two independent derivations of one key, no shared config to drift".
# THAT WAS FALSE, and stating it here is what kept it unexamined: the encoded
# transcript directory is where the session was LAUNCHED, this is its GIT
# TOPLEVEL, and they agree only when those coincide. The vault session is
# launched from the thylacine tree and works in thylacine-vault, so it armed
# `-Users-...-thylacine-vault.note.pending` while the consumer looked for
# `-Users-...-thylacine.note.pending`, matched nothing, and fell through with
# no ledger row -- leaving that session at a prompt for a day (2026-08-16
# 10:44:32Z `allow`, never `consumed`; found by aux reading the ledger).
#
# Two derivations that must agree are safe-if-they-agree, never safe by
# default. The consumer now prefers `pane=` below -- an identity tmux hands to
# both sides -- and keeps the path as a fallback; it also logs an `orphan-note`
# row when a slot it did not match is left armed, so the silent case is over.
# (TOPLEVEL + ENC are computed once in "who am I" above -- the gate and the
# note slot now share the one stable key.)
NOTE="$STATE_DIR/$ENC.note"
NOTE_PENDING="$STATE_DIR/$ENC.note.pending"
NOTE_MAX_AGE=${THYLA_NOTE_MAX_AGE:-600}     # seconds; a note older than this is not about this compaction

# --- preconditions --------------------------------------------------------
[ -n "${TMUX_PANE:-}" ] || deny "not inside tmux -- there is no pane to type into"
command -v tmux >/dev/null || deny "tmux is not installed"
git rev-parse --git-dir >/dev/null 2>&1 || deny "not in a git worktree; cannot prove progress"

HEAD=$(git rev-parse HEAD 2>/dev/null) || deny "cannot read HEAD"
DIRTY=$(git status --porcelain --untracked-files=no | wc -l | tr -d ' ')
[ "$DIRTY" = 0 ] || deny "$DIRTY uncommitted tracked change(s) -- commit first; a compaction is only free when the handoff is already current"

# --- the resume note must exist and be FRESH ------------------------------
# A note file is better than guessing which message was the note, but it brings
# its own failure: a file written earlier and not updated is re-injected with
# total confidence and reads as current. That already happened once today from
# the transcript side, and it asserted an unrun bar and unpushed commits that
# were neither. So the note is a ONE-SHOT SLOT: it must be fresh here, it is
# renamed to .pending at compaction, and the far side consumes it exactly once.
# A pending note can then only mean "written for THIS compaction".
[ -f "$NOTE" ] || deny "no resume note at $NOTE
  Write it FIRST -- it is a note to a self with no memory of writing it. Say
  what is in flight and, above all, WHAT MUST NOT BE REDONE (gates already
  green, commits already pushed, measurements already taken)."
NOTE_AGE=$(( $(date +%s) - $(stat -f %m "$NOTE" 2>/dev/null || echo 0) ))
[ "$NOTE_AGE" -le "$NOTE_MAX_AGE" ] || deny "the resume note is ${NOTE_AGE}s old (max ${NOTE_MAX_AGE}s) -- rewrite it for THIS compaction rather than shipping a stale one"
NOTE_CHARS=$(wc -c < "$NOTE" | tr -d ' ')
[ "$NOTE_CHARS" -ge 200 ] || deny "the resume note is only ${NOTE_CHARS} chars -- too thin to orient a fresh context"
# The note reaches the far side as SessionStart hook context, and the harness
# spills hook context past its size limit to a file, showing only a 2 KB
# preview. Measured 2026-09-23: a 9.8 KB note was spilled and had to be read
# back by hand; 4.5-5.4 KB notes arrived inline. 8000 leaves room for the
# header resume-note.py prepends.
NOTE_MAX_CHARS=${THYLA_NOTE_MAX_CHARS:-8000}
[ "$NOTE_CHARS" -le "$NOTE_MAX_CHARS" ] || deny "the resume note is ${NOTE_CHARS} chars (max ${NOTE_MAX_CHARS}) -- the harness would spill it to a file and show a 2 KB preview. Cut it: facts that live in memory or the design note belong there, referenced by path (put that file in the working set)"

# --- the working set: what the far side loads before anything else ---------
# A fresh context re-finds its footing by reading, and unguided it reads
# broadly: measured 2026-09-23, six 15-23 KB dumps took one session from 91k to
# 169k in five calls, re-reading files it had read an hour earlier. The note
# names them instead; the far side loads exactly these first, then decides what
# else it needs. Format: a line starting "Working set", then one "- " item per
# file, path first ("path" = whole file, "path:A-B" = a window), until a blank.
WS=$(awk 'tolower($0) ~ /^[#*_ ]*working set/ {f=1; next} f && /^[[:space:]]*$/ {exit} f' "$NOTE")
WS_ITEMS=$(printf '%s\n' "$WS" | sed -nE 's/^[[:space:]]*[-*][[:space:]]+`?([^`[:space:],]+).*/\1/p')
[ -n "$WS_ITEMS" ] || deny "the resume note has no 'Working set' section
  List the files to load first to continue comfortably, in order, one per item:
    Working set:
    - kernel/vma.c              whole -- the next step edits across it
    - kernel/syscall.c:5900-6290  window -- only the detach path
  The far side loads these first and then decides what else it needs."
# The session's own tree (TOPLEVEL, from the cwd), not the script's: a worktree
# session names paths in its worktree.
WS_REPO=${TOPLEVEL:-$(git -C "$(dirname "$0")/.." rev-parse --show-toplevel 2>/dev/null)}
WS_BAD=""; WS_N=0
for item in $WS_ITEMS; do
  f=${item%%:*}
  case $f in /*) q=$f ;; "~"/*) q="$HOME/${f#\~/}" ;; *) q="$WS_REPO/$f" ;; esac
  if [ -z "$WS_REPO" ] && [ "$q" = "/$f" ]; then WS_N=$((WS_N+1)); continue; fi
  if [ -e "$q" ]; then WS_N=$((WS_N+1)); else WS_BAD="$WS_BAD $f"; fi
done
[ -z "$WS_BAD" ] || deny "the working set names paths that do not exist:$WS_BAD
  (checked relative to $WS_REPO) -- fix them so the far side does not start on a wrong read"

# --- the progress gate ----------------------------------------------------
# Progress is a commit in any tree this session lands work in. A session that
# works in a task worktree leaves its launch tree's HEAD still, and keying on
# that alone belayed real progress (2026-12-08: aux landed three commits in
# thylacine-aux-tidy while thylacine-aux sat at 2586a611). The extra trees are
# DECLARED, one absolute path per line, in $ENC.trees; with no file the launch
# tree is the whole set. Declared, never discovered: counting every worktree
# of the repository would let a peer's commits mask this session's stall, the
# one case the governor exists for. A declared tree is held to the launch
# tree's rules: the same repository, a readable HEAD, no uncommitted tracked
# change. A line "scratch <path>" declares a worktree of ANOTHER repository, for
# a session that builds and tests a step in one of its own and lands it here
# days later (the operator's word, 2026-12-22): only the first of the three
# rules is lifted, and only by that word, so a mistyped path is still refused.
TREES="$STATE_DIR/$ENC.trees"
COMMON=$(git rev-parse --path-format=absolute --git-common-dir 2>/dev/null) || deny "cannot read the repository's common dir"
SET="${TOPLEVEL##*/}@${HEAD:0:12}"
KEYSRC="$TOPLEVEL $HEAD"
if [ -f "$TREES" ]; then
    while IFS= read -r t || [ -n "$t" ]; do
        scratch=0
        case $t in ''|'#'*) continue ;; 'scratch '*) scratch=1; t=${t#scratch } ;; esac
        case $t in /*) ;; *) deny "$TREES: '$t' is not an absolute path" ;; esac
        [ "$t" = "$TOPLEVEL" ] && continue
        tc=$(git -C "$t" rev-parse --path-format=absolute --git-common-dir 2>/dev/null) || deny "$TREES: '$t' is not a git worktree"
        if [ "$scratch" = 1 ]; then
            [ "$tc" != "$COMMON" ] || deny "$TREES: '$t' is a worktree of this repository -- declare it without 'scratch'"
        else
            [ "$tc" = "$COMMON" ] || deny "$TREES: '$t' is a worktree of another repository ($tc) -- declare it 'scratch <path>' if this session works there"
        fi
        th=$(git -C "$t" rev-parse HEAD 2>/dev/null) || deny "$TREES: cannot read the HEAD of '$t'"
        td=$(git -C "$t" status --porcelain --untracked-files=no | wc -l | tr -d ' ')
        [ "$td" = 0 ] || deny "$td uncommitted tracked change(s) in the declared tree $t -- commit first"
        SET="$SET ${t##*/}@${th:0:12}"
        KEYSRC="$KEYSRC
$t $th"
    done < "$TREES"
fi
KEY=$(printf '%s\n' "$KEYSRC" | shasum -a 256 | cut -c1-16)

LAST_KEY=""; LAST_SET=""; LAST_HEAD=""; NOPROG=0
if [ -f "$STATE" ]; then
    # shellcheck disable=SC1090
    . "$STATE" 2>/dev/null || true
    LAST_KEY="${last_key:-}"; LAST_SET="${last_set:-}"; LAST_HEAD="${last_head:-}"; NOPROG="${no_progress:-0}"
fi

# A state written before the tree set recorded the launch tree alone. Without
# a trees file that is still the whole set, so compare it; with one, what the
# declared trees held then is unknown, and the count restarts once.
MOVED=""
if [ -n "$LAST_KEY" ]; then
    [ "$KEY" != "$LAST_KEY" ] && MOVED=1 || MOVED=0
elif [ -n "$LAST_HEAD" ] && [ ! -f "$TREES" ]; then
    LAST_SET="${TOPLEVEL##*/}@${LAST_HEAD:0:12}"
    [ "$HEAD" != "$LAST_HEAD" ] && MOVED=1 || MOVED=0
fi

if [ -z "$LAST_KEY" ] && [ -z "$LAST_HEAD" ]; then
    VERDICT="allow"; WHY="first self-compaction for role '$ROLE'"; NEW_NOPROG=0
elif [ -z "$MOVED" ]; then
    VERDICT="allow"; WHY="the last state recorded the launch tree alone (${LAST_HEAD:0:8}); the count restarts with the declared trees"; NEW_NOPROG=0
elif [ "$MOVED" = 1 ]; then
    VERDICT="allow"; WHY="moved: $LAST_SET -> $SET"; NEW_NOPROG=0
else
    NEW_NOPROG=$((NOPROG + 1))
    if [ "$NEW_NOPROG" -ge "$BELAY_AT" ]; then
        VERDICT="belay"; WHY="no HEAD has moved ($SET) across $NEW_NOPROG consecutive self-compactions"
    else
        VERDICT="allow"; WHY="static at $SET (${NEW_NOPROG}/${BELAY_AT} -- one more without progress belays)"
    fi
fi

# --- report ---------------------------------------------------------------
say "role     : $ROLE   pane $TMUX_PANE"
say "HEAD     : ${HEAD:0:8}   (last self-compact: ${LAST_HEAD:0:8}${LAST_HEAD:+ })"
say "trees    : $SET${LAST_SET:+   (last: $LAST_SET)}"
say "tree     : clean"
say "reason   : $REASON"
say "verdict  : $VERDICT -- $WHY"

# Not a gate, but the operator should see it: a compaction does not stop these,
# and a detached job outlives the context that knows why it was started.
RUNNING=$(ps -eo pid=,comm= | awk '{n=$2; sub(/.*\//,"",n)} n=="qemu-system-aarch64"||n=="java"{print n}' | sort | uniq -c | tr '\n' ' ')
[ -n "$RUNNING" ] && say "running  : $RUNNING(survives the compaction -- make sure the note says so)"

if [ "$VERDICT" = "belay" ]; then
    say ""
    say "BELAYED. Two sessions of self-compaction with nothing landing is the"
    say "signature of a loop that looks busy, and only the operator can tell"
    say "'stuck' from 'thinking'. Hand back instead: say what was attempted and"
    say "what it needs. Clear by landing a commit in one of the trees above,"
    say "or reset with:"
    say "    rm $STATE"
    exit 3
fi

[ "$CHECK" = 1 ] && { say ""; say "(--check: nothing sent)"; exit 0; }

# --- commit the decision BEFORE acting on it ------------------------------
# Written first on purpose: if the compaction lands and this did not, the next
# invocation would see no history and re-allow forever.
mkdir -p "$STATE_DIR"
printf 'last_head=%s\nlast_key=%s\nlast_set=%q\nno_progress=%s\n' "$HEAD" "$KEY" "$SET" "$NEW_NOPROG" > "$STATE"
printf '%s\t%s\t%s\t%s\t%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$ROLE" "${HEAD:0:8}" "$VERDICT" "$REASON" >> "$LOG"

# Arm the one-shot slot. mv, not cp: the note stops being available to any
# LATER compaction the moment this one claims it, so a forgotten rewrite fails
# loudly (no note) instead of quietly shipping yesterday's.
mv "$NOTE" "$NOTE_PENDING"
printf 'role=%s\nhead=%s\nreason=%s\nat=%s\npane=%s\n' \
    "$ROLE" "$HEAD" "$REASON" "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$TMUX_PANE" > "$NOTE_PENDING.meta"

# The peers' half: a compacted agent has lost the TEXTURE of recent exchanges
# even where the facts survive, so a peer should re-state rather than assume.
[ -x "$YIP" ] && "$YIP" busy "compacted at ${HEAD:0:8} -- context reset, re-state anything subtle" >/dev/null 2>&1

# --- do it ----------------------------------------------------------------
# THE NUDGE IS NOT OPTIONAL DRESSING -- WITHOUT IT THE FAR SIDE NEVER WAKES.
# Measured on the first live run: the note landed perfectly and then nothing
# happened. A SessionStart hook's additionalContext is PASSIVE -- it seeds a
# context, it does not submit a turn -- so the resumed session sat at an empty
# prompt holding a note that says "no one is waiting on you", waiting for
# someone. Autonomy across the boundary needs something to press enter, and the
# only thing in a position to do that is the same keystroke channel that sent
# the /compact -- but WHEN it types turns out to matter more than that it does.
#
# THE FIRST FIX QUEUED THE NUDGE DIRECTLY BEHIND THE /compact AND DID NOTHING.
# Measured afterwards, the reason is not the one it looks like: the client's
# input queue holds two messages perfectly well (probed with a /copy standing in
# for the /compact -- the second message arrived intact). What a queued message
# does not survive is the REBUILD. Queued before the compaction, it belongs to
# the session being torn down and goes with it; the operator never saw the text
# appear at all, and /compact clears the pane, so nothing of it survives to
# inspect afterwards either. A component test of every link would have passed.
#
# What works is the operator's own manual habit, which is the thing this script
# automates: submit /compact, wait for it to START, and type while it runs -- a
# message typed during the rebuild lands in the session being built and submits
# when it finishes. That is a two-second difference in when the keystrokes are
# sent, and it is the entire difference between waking and not.
#
# Nothing in THIS process survives to do that waiting, so the waiting is
# delegated to a detached watcher, armed BEFORE the /compact is queued so that
# it is already polling when the client changes state.
WATCH="$(cd "$(dirname "$0")" && pwd)/thyla-nudge-watch.sh"
if [ -x "$WATCH" ]; then
    nohup "$WATCH" "$TMUX_PANE" >/dev/null 2>&1 < /dev/null &
    NUDGE_STATE="armed -- detached watcher pid $!"
else
    # Named, not silent: without it the compaction still works perfectly and the
    # far side simply never wakes, which is the failure mode hardest to tell
    # from "the agent decided to stop".
    NUDGE_STATE="NOT ARMED -- $WATCH missing or not executable; the far side will sit at a prompt"
fi

tmux send-keys -t "$TMUX_PANE" C-u          # never submit residue
tmux send-keys -t "$TMUX_PANE" "/compact"
tmux send-keys -t "$TMUX_PANE" C-m          # fires when this turn ends
say ""
say "note armed  : $NOTE_PENDING (${NOTE_CHARS} chars, ${NOTE_AGE}s old, working set ${WS_N} file(s))"
say "/compact queued -- it submits when this turn ends."
say "nudge       : $NUDGE_STATE"
say "The far side consumes the pending note exactly once and is told this was a"
say "SELF-compaction, so it knows to continue rather than wait for direction."
