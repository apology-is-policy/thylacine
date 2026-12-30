// halcyond::tiles -- the pure per-leaf session-tile PLANNER (HALCYON.md
// 14.11.6, KT-1.5d-3). The per-user session compositor hosts one terminal
// tile per compositor leaf, reconciled off the `layout` file each relayout.
// This is the pure half of the 13.1 lib/bin split: given the parsed leaves
// and the leaves we already host (plus the leaves we have permanently
// closed), it computes which panes get a new tile. The bin (`session.rs`) does the
// I/O -- claim, spawn, poll, ingest -- against this plan. Host-tested here so
// the diff logic cannot regress silently in the untestable guest body.

use crate::chrome::Leaf;
use alloc::vec::Vec;

/// The leaves of the parsed layout that need a new tile. The runtime still gates
/// each on `pane/<id>/claim`, which is the compositor's owner+emptiness authority
/// (HALCYON.md 13.7): one whose claim read fails is not ours. A leaf is a candidate
/// iff it is EMPTY (`surface=None`), we do not already host it, and we have
/// not closed it. The `closed` set is the respawn guard: a leaf whose tile
/// exited or was closed must NEVER be refilled -- otherwise a lingering empty
/// leaf we still own (a `close` verb that failed its budget, say) would be
/// re-claimed every reconcile, a fork-bomb of kaua-terms. Leaf ids are never
/// reused, so a closed id stays a safe permanent exclusion.
///
/// A leaf occupied by another actor's surface (`surface=Some`, not ours) is
/// never a candidate: only empty leaves are claimable, and the claim would
/// fail anyway. A hidden empty leaf is none either: it gets no geometry until it
/// shows.
///
/// A leaf we host that is not in the layout says nothing: it is on another
/// workspace, or its pane was closed, or the compositor took its surface away.
/// Only the surface knows which: a close comes as `TEV_CLOSE`, a loss as the end
/// of its events, and both may come after the layout that lacks the pane.
///
/// A FRESH leaf -- a pane the compositor made so that a workspace has one --
/// is filled only once asked: `opened` holds the ones the placard's Open
/// shell asked for (HALCYON-INSTRUMENT 14.6), and the compositor clears the
/// flag itself when Super+N asks. So a new workspace starts empty and
/// vanishes when left (HALCYON-WORKSPACES, the i3 rule), and a workspace
/// whose last tile closed keeps its empty pane. The rule keys on how the
/// pane came to be, never its shape: a restore onto a new workspace leaves a
/// lone empty root that IS asked for, and a split's new leaf is filled as
/// before.
pub fn plan_tiles(leaves: &[Leaf], have: &[u32], closed: &[u32], opened: &[u32]) -> Vec<u32> {
    leaves
        .iter()
        .filter(|l| {
            l.surface.is_none()
                && !l.hidden
                && !have.contains(&l.id)
                && !closed.contains(&l.id)
                && (!l.fresh || opened.contains(&l.id))
        })
        .map(|l| l.id)
        .collect()
}

/// What the session knows of the layout when it finds no terminal left.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Seen {
    /// It was read just now, and what it asked for was opened or refused.
    Now,
    /// It may have changed since it was read.
    Before,
    /// There is no compositor to ask.
    Nobody,
}

/// What a pass that may have taken the last terminal does next.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Next {
    GoOn,
    ReadLayout,
    End,
}

/// The session ends with its last terminal, but a pane may have been split beside
/// that one a moment before, and the session opens it. So the layout is read once
/// more first. `waits`: a pane waits for the memory to open its terminal.
pub fn when_none_is_left(runs: bool, waits: bool, seen: Seen) -> Next {
    match seen {
        _ if runs || waits => Next::GoOn,
        Seen::Before => Next::ReadLayout,
        Seen::Now | Seen::Nobody => Next::End,
    }
}

/// Whether `id` is the last tile of all, which `x` and the menu's Close leave
/// (HALCYON-INSTRUMENT 6.5): the session's one terminal, on whatever workspace,
/// so that closing it would end the session. `have`: the session's terminals, each
/// with whether its close was accepted already. Such a one is still there until its
/// surface says so, and two presses may be worked off before that. The layout cannot
/// say it: the console's pane keeps its workspace alive without a tile, and a
/// program's own pane beside the last terminal goes with the session.
pub fn ends_the_session(have: impl Iterator<Item = (u32, bool)>, id: u32) -> bool {
    let mut stay = have.filter(|&(_, goes)| !goes).map(|(id, _)| id);
    stay.next() == Some(id) && stay.next().is_none()
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    #[test]
    fn only_the_sessions_one_terminal_is_protected() {
        let ends = |have: &[(u32, bool)], id| ends_the_session(have.iter().copied(), id);
        assert!(ends(&[(3, false)], 3));
        assert!(!ends(&[(3, false), (7, false)], 3) && !ends(&[(3, false), (7, false)], 7));
        assert!(!ends(&[(3, false)], 7), "a program's own pane");
        assert!(!ends(&[], 3));
        assert!(ends(&[(3, true), (7, false)], 7) && ends(&[(3, false), (7, true)], 3), "the other one goes already");
        assert!(!ends(&[(3, true), (7, false)], 3), "asked to go once more");
        assert!(!ends(&[(3, true), (7, false), (9, false)], 7));
    }

    #[test]
    fn the_layout_is_read_once_before_the_session_ends() {
        for seen in [Seen::Now, Seen::Before, Seen::Nobody] {
            assert_eq!(when_none_is_left(true, false, seen), Next::GoOn);
            assert_eq!(when_none_is_left(false, true, seen), Next::GoOn);
        }
        assert_eq!(when_none_is_left(false, false, Seen::Before), Next::ReadLayout);
        assert_eq!(when_none_is_left(false, false, Seen::Now), Next::End);
        assert_eq!(when_none_is_left(false, false, Seen::Nobody), Next::End);
    }

    fn leaf(id: u32, focused: bool, surface: Option<u32>) -> Leaf {
        Leaf {
            id,
            focused,
            surface,
            hidden: false,
            backgrounded: false,
            fresh: false,
        }
    }

    #[test]
    fn new_empty_leaf_is_a_create() {
        // Leaf 5 is empty and unowned by us -> claim it.
        let leaves = vec![leaf(1, false, Some(100)), leaf(5, true, None)];
        let have = [1u32];
        let create = plan_tiles(&leaves, &have, &[], &[]);
        assert_eq!(create, vec![5]);
    }

    #[test]
    fn a_leaf_we_host_is_not_created() {
        // Leaf 1 hosts our surface 100 (surface=Some, in have): kept.
        let leaves = vec![leaf(1, true, Some(100))];
        let have = [1u32];
        let create = plan_tiles(&leaves, &have, &[], &[]);
        assert!(create.is_empty());
    }

    #[test]
    fn a_vanished_leaf_asks_for_nothing() {
        // We host 1 and 2; the layout now shows only 1.
        let leaves = vec![leaf(1, true, Some(100))];
        assert!(plan_tiles(&leaves, &[1, 2], &[], &[]).is_empty());
    }

    #[test]
    fn an_occupied_foreign_leaf_is_never_a_create() {
        // Leaf 9 holds someone else's surface (surface=Some, not in have):
        // not empty, so not claimable -- skip it.
        let leaves = vec![leaf(1, true, Some(100)), leaf(9, false, Some(777))];
        let have = [1u32];
        let create = plan_tiles(&leaves, &have, &[], &[]);
        assert!(create.is_empty());
    }

    #[test]
    fn a_closed_leaf_is_never_refilled() {
        // Leaf 3's tile exited and its `close` did not collapse it yet, so it
        // lingers empty AND ours -- the respawn guard must exclude it.
        let leaves = vec![leaf(1, true, Some(100)), leaf(3, false, None)];
        let have = [1u32];
        let closed = [3u32];
        let create = plan_tiles(&leaves, &have, &closed, &[]);
        assert!(create.is_empty(), "a closed leaf must not respawn");
    }

    #[test]
    fn two_new_empty_leaves_both_create() {
        // The welcome / a burst of splits: two empty leaves at once, both
        // claimable (H-4d's two-pane precondition).
        let leaves = vec![leaf(1, false, None), leaf(2, true, None)];
        let create = plan_tiles(&leaves, &[], &[], &[]);
        assert_eq!(create, vec![1, 2]);
    }

    #[test]
    fn a_hidden_leaf_we_host_is_not_created() {
        // A zoom (or a tab) hides leaf 2 -- its shell keeps running.
        let mut hidden = leaf(2, false, Some(101));
        hidden.hidden = true;
        let leaves = vec![leaf(1, true, Some(100)), hidden];
        let have = [1u32, 2u32];
        let create = plan_tiles(&leaves, &have, &[], &[]);
        assert!(create.is_empty());
    }

    #[test]
    fn a_hidden_empty_leaf_is_not_created() {
        // An empty leaf hidden under a zoom has no geometry to size a tile
        // by; it is created once it shows.
        let mut hidden = leaf(3, false, None);
        hidden.hidden = true;
        let leaves = vec![leaf(1, true, Some(100)), hidden];
        let create = plan_tiles(&leaves, &[1u32], &[], &[]);
        assert!(create.is_empty());
    }

    /// A FRESH pane -- a new workspace's root, or the pane a close kept --
    /// waits for Open shell (Super+N clears the flag in the compositor), so a
    /// new workspace starts empty and vanishes when left. The rule keys on how
    /// a pane came to be, never its shape: the lone empty root a restore
    /// leaves on a new workspace was asked for, and is filled.
    ///
    /// SABOTAGE: drop the `fresh` term in `plan_tiles`, or parse no `fresh`
    /// token, and the first plan fills the new workspace.
    #[test]
    fn a_fresh_pane_waits_to_be_asked_and_a_restored_root_does_not() {
        use crate::chrome::parse_leaves_all;
        // Super+2 under a session: the new workspace's root is fresh.
        let dump =
            "epoch 40 focused 12 workspaces 1,2 active 2\n12* leaf empty [4,38,1272,733] fresh\n";
        let leaves = parse_leaves_all(dump);
        assert!(leaves[0].fresh, "the premise: the dump's token is read");
        let create = plan_tiles(&leaves, &[], &[], &[]);
        assert!(create.is_empty(), "a fresh pane is not filled unasked");
        // The control, one variable away: asked (Open shell), it is created.
        let create = plan_tiles(&leaves, &[], &[], &[12]);
        assert_eq!(create, vec![12]);
        // A restore onto a new workspace: its anchor ends up the lone empty
        // root, and nobody made it fresh -- filled with the tile it names.
        let restored =
            "epoch 44 focused 14 workspaces 1,4 active 4\n14* leaf empty [4,38,1272,733]\n";
        let leaves = parse_leaves_all(restored);
        assert!(!leaves[0].fresh);
        let create = plan_tiles(&leaves, &[], &[], &[]);
        assert_eq!(
            create,
            vec![14],
            "a lone empty root that is not fresh is filled"
        );
        // The pane a close kept beside the console leaf waits too, and a
        // split's new leaf beside a fresh pane is filled: the split asked.
        let kept = "epoch 50 focused 21 workspaces 1,2 active 1\n3 splith n=3 active=2 [4,38,1272,733]\n  1 leaf surface=0 [0,0,0,0] backgrounded hidden\n  20 leaf empty [4,38,634,733] fresh\n  21* leaf empty [642,38,634,733]\n";
        let leaves = parse_leaves_all(kept);
        let create = plan_tiles(&leaves, &[], &[], &[]);
        assert_eq!(create, vec![21]);
        // ` fresh` rides before ` hidden`, which still ends the row.
        let zoomed = "epoch 51 focused 21 workspaces 1 active 1 zoomed 21\n3 splith n=2 active=1 [4,38,1272,733]\n  20 leaf empty [0,0,0,0] fresh hidden\n  21* leaf surface=4 [4,38,1272,733]\n";
        let leaves = parse_leaves_all(zoomed);
        assert!(leaves[0].fresh && leaves[0].hidden, "both tokens read");
    }
}
