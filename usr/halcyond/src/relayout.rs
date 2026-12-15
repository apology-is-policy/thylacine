//! The session's copy of its layout (COMPOSITOR-SUPERVISION 10, vote M99).
//! The pane tree is the compositor's, and its `layout` file shows only the
//! workspace on screen, so the session keeps each workspace's dump as it last
//! saw it, refreshed at every relayout. A restarted compositor is given the
//! same trees back; the fold happens at the rebuild, against the tiles alive
//! then, so a tile that ended while its workspace was off screen is not
//! rebuilt, and neither is a pane that holds no tile of the session.

use alloc::collections::BTreeMap;
use alloc::string::String;

use crate::chrome::parse_workspaces;
use libhalcyon::layout::{self, LayoutNode};

#[derive(Default)]
pub struct Copies {
    by_number: BTreeMap<u8, String>,
    active: Option<u8>,
}

impl Copies {
    pub fn new() -> Self {
        Self::default()
    }

    /// A `layout` dump just read becomes its workspace's copy; a workspace
    /// the header no longer lists loses its copy.
    pub fn note(&mut self, dump: &str) {
        let Some((live, active)) = parse_workspaces(dump) else {
            return;
        };
        self.by_number.retain(|n, _| live.contains(n));
        self.by_number.insert(active, String::from(dump));
        self.active = Some(active);
    }

    /// The workspace that was on screen when the last copy was taken.
    pub fn active(&self) -> Option<u8> {
        self.active
    }

    /// Every copy, in workspace order.
    pub fn iter(&self) -> impl Iterator<Item = (u8, &str)> {
        self.by_number.iter().map(|(n, d)| (*n, d.as_str()))
    }
}

/// One copy's tree for a rebuild. Each leaf's tag carries the pane id it had
/// (`tile_of` reads it back); a pane holding no live tile is pruned the way
/// `halcyon layout restore` prunes the environment's, and under the
/// Instrument profile a stack's container members are laid flat, as a
/// restore lays them. None: nothing of the session's is left in it.
pub fn fold(dump: &str, live: impl Fn(u32) -> bool, instrument: bool) -> Option<LayoutNode> {
    let tree = layout::from_render_text(dump, |id| (alloc::format!("{}", id), !live(id))).ok()?;
    let tree = layout::prune_env(&tree)?;
    Some(if instrument {
        layout::flatten_stack_members(&tree)
    } else {
        tree
    })
}

/// The pane id a folded leaf's tag carries.
pub fn tile_of(tag: &str) -> Option<u32> {
    tag.parse().ok()
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;
    use alloc::vec::Vec;
    use libhalcyon::skeleton;

    /// The console's leaf (1) backgrounded beside two tiles; 6 is focused.
    const WS1: &str = "epoch 4 focused 6 workspaces 1,3 active 1\n\
2 splith n=3 active=2 [0,0,800,600]\n  1 leaf surface=0 [0,0,0,0] backgrounded\n  \
5 leaf surface=3 [0,0,400,600]\n  6* leaf surface=4 [400,0,400,600] w=700\n";
    const WS3: &str = "epoch 5 focused 9 workspaces 1,3 active 3\n9* leaf surface=7 [0,0,800,600]\n";

    fn tiles(tree: &LayoutNode) -> (Vec<u32>, Option<u32>) {
        let p = skeleton::plan(tree, None);
        let ids = p.leaves.iter().map(|l| tile_of(&l.tag).unwrap()).collect();
        let last = p.focus.last().map(|&f| tile_of(&p.leaves.iter().find(|l| l.leaf == f).unwrap().tag).unwrap());
        (ids, last)
    }

    #[test]
    fn each_workspace_keeps_the_dump_it_last_showed() {
        let mut c = Copies::new();
        c.note(WS1);
        c.note(WS3);
        assert_eq!(c.active(), Some(3));
        assert_eq!(c.iter().map(|(n, _)| n).collect::<Vec<_>>(), vec![1, 3]);
        assert_eq!(c.iter().next().map(|(_, d)| d), Some(WS1));
        // Workspace 1 vanished: its copy goes; a header that cannot describe
        // a tree changes nothing.
        c.note("epoch 6 focused 9 workspaces 3 active 3\n9* leaf surface=7 [0,0,1,1]\n");
        assert_eq!(c.iter().map(|(n, _)| n).collect::<Vec<_>>(), vec![3]);
        c.note("epoch 7 focused 9 workspaces 3 active 4\n");
        assert_eq!(c.active(), Some(3));
    }

    #[test]
    fn the_fold_keeps_the_tiles_their_order_weights_and_focus() {
        let t = fold(WS1, |id| id == 5 || id == 6, false).unwrap();
        assert_eq!(tiles(&t), (vec![5, 6], Some(6)));
        match &t {
            LayoutNode::Container { children, .. } => assert_eq!(children[1].weight(), 700),
            _ => panic!("the split survives the console's pruning"),
        }
    }

    #[test]
    fn a_tile_that_ended_off_screen_is_not_rebuilt() {
        let t = fold(WS1, |id| id == 5, false).unwrap();
        assert_eq!(tiles(&t), (vec![5], Some(5)));
        assert_eq!(fold(WS1, |_| false, false), None);
        assert_eq!(fold("garbage", |_| true, false), None);
    }

    #[test]
    fn under_instrument_a_stacks_container_member_is_laid_flat() {
        let d = "epoch 1 focused 5 workspaces 1 active 1\n2 stacked n=2 active=0 [0,0,1,1]\n  \
5* leaf surface=1 [0,0,1,1]\n  7 splitv n=2 active=0 [0,0,1,1]\n    6 leaf surface=2 [0,0,1,1]\n    \
8 leaf surface=3 [0,0,1,1]\n";
        let flat = fold(d, |_| true, true).unwrap();
        match &flat {
            LayoutNode::Container { children, .. } => assert_eq!(children.len(), 3),
            _ => panic!("a stack"),
        }
        assert_eq!(tiles(&flat).0, vec![5, 6, 8]);
        let nested = fold(d, |_| true, false).unwrap();
        match &nested {
            LayoutNode::Container { children, .. } => assert_eq!(children.len(), 2),
            _ => panic!("a stack"),
        }
    }
}
