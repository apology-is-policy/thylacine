// dump -- the compositor `layout` dump with its pane ids, and the executor
// that grows a skeleton plan on a live compositor (HALCYON.md 13.7). The
// libhalcyon fold (`layout::from_render_text`) drops ids; an executor lives
// on them: it resolves each plan ref by diffing the dump after every verb and
// checks the plan's nest/flatten expectation against what the compositor
// did, so a divergence stops the build instead of placing programs into the
// wrong panes. Two executors use it: the `halcyon layout restore` tool and
// the session compositor rebuilding its layout after a compositor restart
// (COMPOSITOR-SUPERVISION 10, vote M99).

use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

use crate::layout::LayoutMode;
use crate::skeleton::{NodeRef, Op, Plan};

/// One row of the `layout` dump, with its pane id kept (the libhalcyon fold
/// drops ids; the executor lives on them).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum DumpRow {
    Leaf { id: u32, surface: Option<u32> },
    Cont { id: u32, mode: LayoutMode },
}

#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Dump {
    /// (depth, row), pre-order as printed.
    pub rows: Vec<(usize, DumpRow)>,
    /// The focused leaf, from the header (`epoch N focused M`).
    pub focused: Option<u32>,
}

impl Dump {
    /// The mode of `id`'s parent container and that container's children in
    /// order (None: `id` is the root, or unknown).
    pub fn siblings_of(&self, id: u32) -> Option<(LayoutMode, Vec<u32>)> {
        let at = self.rows.iter().position(|(_, r)| match r {
            DumpRow::Leaf { id: i, .. } | DumpRow::Cont { id: i, .. } => *i == id,
        })?;
        let depth = self.rows[at].0;
        if depth == 0 {
            return None;
        }
        let pat = self.rows[..at]
            .iter()
            .rposition(|(d, r)| *d + 1 == depth && matches!(r, DumpRow::Cont { .. }))?;
        let mode = match self.rows[pat].1 {
            DumpRow::Cont { mode, .. } => mode,
            DumpRow::Leaf { .. } => return None,
        };
        let kids = self.rows[pat + 1..]
            .iter()
            .take_while(|(d, _)| *d > depth - 1)
            .filter(|(d, _)| *d == depth)
            .map(|(_, r)| match r {
                DumpRow::Leaf { id, .. } | DumpRow::Cont { id, .. } => *id,
            })
            .collect();
        Some((mode, kids))
    }

    pub fn leaf_ids(&self) -> Vec<u32> {
        self.rows
            .iter()
            .filter_map(|(_, r)| match r {
                DumpRow::Leaf { id, .. } => Some(*id),
                _ => None,
            })
            .collect()
    }

    pub fn cont_ids(&self) -> Vec<u32> {
        self.rows
            .iter()
            .filter_map(|(_, r)| match r {
                DumpRow::Cont { id, .. } => Some(*id),
                _ => None,
            })
            .collect()
    }

    /// The leaf hosting surface `n`.
    pub fn leaf_hosting(&self, n: u32) -> Option<u32> {
        self.rows.iter().find_map(|(_, r)| match r {
            DumpRow::Leaf {
                id,
                surface: Some(s),
            } if *s == n => Some(*id),
            _ => None,
        })
    }

    /// The mode of `id`'s parent container (None: `id` is the root, or
    /// unknown).
    pub fn parent_mode_of(&self, id: u32) -> Option<LayoutMode> {
        let at = self.rows.iter().position(|(_, r)| match r {
            DumpRow::Leaf { id: i, .. } | DumpRow::Cont { id: i, .. } => *i == id,
        })?;
        let depth = self.rows[at].0;
        if depth == 0 {
            return None;
        }
        // The parent is the nearest earlier row one level shallower.
        self.rows[..at].iter().rev().find_map(|(d, r)| match r {
            DumpRow::Cont { mode, .. } if *d + 1 == depth => Some(*mode),
            _ => None,
        })
    }
}

/// Parse the `layout` dump: the `epoch .. focused ..` header, then per row
/// `<id>[*] leaf empty|surface=<n> [..]` or `<id>[*] <mode> n=.. active=.. [..]`,
/// two spaces of indent per depth. None on any malformed row (the executor
/// aborts rather than guess at the tree).
pub fn parse_dump(text: &str) -> Option<Dump> {
    let mut lines = text.split('\n');
    let header = lines.next()?;
    if !header.starts_with("epoch ") {
        return None;
    }
    let mut hit = header.split_ascii_whitespace();
    let focused = hit
        .find(|t| *t == "focused")
        .and_then(|_| hit.next())
        .and_then(|t| t.parse::<u32>().ok());
    let mut rows: Vec<(usize, DumpRow)> = Vec::new();
    for raw in lines {
        let line = raw.trim_end_matches('\r');
        if line.is_empty() {
            continue;
        }
        let spaces = line.len() - line.trim_start_matches(' ').len();
        if !spaces.is_multiple_of(2) {
            return None;
        }
        let depth = spaces / 2;
        let mut it = line[spaces..].split(' ');
        let id: u32 = it
            .next()
            .map(|t| t.strip_suffix('*').unwrap_or(t))
            .and_then(|t| t.parse().ok())?;
        let row = match it.next()? {
            "leaf" => {
                let surface = match it.next()? {
                    "empty" => None,
                    tok => Some(tok.strip_prefix("surface=")?.parse::<u32>().ok()?),
                };
                DumpRow::Leaf { id, surface }
            }
            tok => DumpRow::Cont {
                id,
                mode: LayoutMode::parse(tok)?,
            },
        };
        rows.push((depth, row));
    }
    Some(Dump { rows, focused })
}

/// The ids in `after` that are not in `before`.
pub fn new_ids(before: &[u32], after: &[u32]) -> Vec<u32> {
    after
        .iter()
        .copied()
        .filter(|id| !before.contains(id))
        .collect()
}

/// Why `build` stopped.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum BuildError {
    /// The plan split a leaf no verb made.
    UnbuiltLeaf,
    /// The plan set the mode of a container no split made.
    UnbuiltCont,
    /// The plan weighted a node no verb made.
    UnbuiltNode,
    /// The compositor refused `verb` with `rc`.
    Refused { verb: String, rc: i64 },
    /// The dump after a split could not be read.
    Unreadable,
    /// A split at pane `at` made `leaves` leaves and `conts` containers, not
    /// one leaf and `expect` containers.
    Diverged {
        at: u32,
        leaves: usize,
        conts: usize,
        expect: usize,
    },
}

/// Grow `plan` from the pane `anchor` (leaf ref 0), `prev` being a dump that
/// already shows it. `verb` writes one layout verb and answers its rc;
/// `dump` reads the tree again. Returns the pane each leaf ref became.
pub fn build(
    plan: &Plan,
    anchor: u32,
    mut prev: Dump,
    mut verb: impl FnMut(&str) -> i64,
    mut dump: impl FnMut() -> Option<Dump>,
) -> Result<Vec<Option<u32>>, BuildError> {
    let mut leaf_ids: Vec<Option<u32>> = vec![None; plan.leaf_count.max(1)];
    let mut cont_ids: Vec<Option<u32>> = vec![None; plan.cont_count];
    leaf_ids[0] = Some(anchor);
    for op in &plan.ops {
        match op {
            Op::Split {
                at,
                dir,
                new_leaf,
                nests,
            } => {
                let id = leaf_ids.get(*at).copied().flatten().ok_or(BuildError::UnbuiltLeaf)?;
                let cmd = format!("split {} {}", id, dir.verb());
                let rc = verb(&cmd);
                if rc < 0 {
                    return Err(BuildError::Refused { verb: cmd, rc });
                }
                let now = dump().ok_or(BuildError::Unreadable)?;
                let nl = new_ids(&prev.leaf_ids(), &now.leaf_ids());
                let nc = new_ids(&prev.cont_ids(), &now.cont_ids());
                let expect = usize::from(nests.is_some());
                if nl.len() != 1 || nc.len() != expect {
                    return Err(BuildError::Diverged {
                        at: id,
                        leaves: nl.len(),
                        conts: nc.len(),
                        expect,
                    });
                }
                *leaf_ids.get_mut(*new_leaf).ok_or(BuildError::UnbuiltLeaf)? = Some(nl[0]);
                if let Some(c) = nests {
                    *cont_ids.get_mut(*c).ok_or(BuildError::UnbuiltCont)? = Some(nc[0]);
                }
                prev = now;
            }
            Op::SetMode { cont, mode } => {
                let id = cont_ids.get(*cont).copied().flatten().ok_or(BuildError::UnbuiltCont)?;
                let cmd = format!("mode {} {}", id, mode.name());
                let rc = verb(&cmd);
                if rc < 0 {
                    return Err(BuildError::Refused { verb: cmd, rc });
                }
            }
            // HALCYON-INSTRUMENT 5.3: a v2 file's weights, on the nodes the
            // splits made (the plan orders them after their nodes exist).
            Op::Weight { target, w } => {
                let id = match target {
                    NodeRef::Leaf(l) => leaf_ids.get(*l).copied().flatten(),
                    NodeRef::Cont(c) => cont_ids.get(*c).copied().flatten(),
                };
                let id = id.ok_or(BuildError::UnbuiltNode)?;
                let cmd = format!("weight {} {}", id, w);
                let rc = verb(&cmd);
                if rc < 0 {
                    return Err(BuildError::Refused { verb: cmd, rc });
                }
            }
        }
    }
    Ok(leaf_ids)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::carve::DEFAULT_WEIGHT;
    use crate::layout::LayoutNode;
    use crate::skeleton::plan;
    use alloc::string::ToString;

    fn leaf(t: &str) -> LayoutNode {
        LayoutNode::Leaf {
            tag: t.to_string(),
            env: false,
            weight: DEFAULT_WEIGHT,
        }
    }

    const ROOT: &str = "epoch 1 focused 5 workspaces 1 active 1\n5* leaf empty [0,0,800,600]\n";
    const SPLIT: &str = "epoch 2 focused 5 workspaces 1 active 1\n7 splith n=2 active=0 [0,0,800,600]\n  5* leaf empty [0,0,400,600]\n  6 leaf empty [400,0,400,600]\n";

    fn two_wide() -> LayoutNode {
        LayoutNode::Container {
            mode: LayoutMode::SplitH,
            active: 0,
            children: vec![leaf("a"), leaf("b")],
            weight: DEFAULT_WEIGHT,
        }
    }

    #[test]
    fn the_dump_keeps_ids_depths_and_the_focus() {
        let d = parse_dump(SPLIT).unwrap();
        assert_eq!(d.focused, Some(5));
        assert_eq!(d.leaf_ids(), vec![5, 6]);
        assert_eq!(d.cont_ids(), vec![7]);
        assert_eq!(d.parent_mode_of(6), Some(LayoutMode::SplitH));
        assert_eq!(d.parent_mode_of(7), None);
        assert_eq!(d.siblings_of(6), Some((LayoutMode::SplitH, vec![5, 6])));
        assert_eq!(parse_dump("epoch 1\n 5 leaf empty\n"), None, "odd indent");
        assert_eq!(parse_dump("5 leaf empty\n"), None, "no header");
    }

    #[test]
    fn a_split_that_nests_resolves_its_new_leaf() {
        let p = plan(&two_wide(), None);
        let mut said: Vec<String> = Vec::new();
        let got = build(&p, 5, parse_dump(ROOT).unwrap(), |c| {
            said.push(c.to_string());
            0
        }, || parse_dump(SPLIT));
        assert_eq!(got, Ok(vec![Some(5), Some(6)]));
        assert_eq!(said, vec!["split 5 h".to_string()]);
    }

    #[test]
    fn a_split_the_compositor_did_otherwise_stops_the_build() {
        let p = plan(&two_wide(), None);
        // The new leaf arrived but no container: the plan expected a nest.
        let flat = "epoch 2 focused 5\n5 leaf empty [0,0,1,1]\n6 leaf empty [0,0,1,1]\n";
        let got = build(&p, 5, parse_dump(ROOT).unwrap(), |_| 0, || parse_dump(flat));
        assert_eq!(got, Err(BuildError::Diverged { at: 5, leaves: 1, conts: 0, expect: 1 }));
    }

    #[test]
    fn a_refusal_or_an_unreadable_tree_stops_the_build() {
        let p = plan(&two_wide(), None);
        let got = build(&p, 5, parse_dump(ROOT).unwrap(), |_| -13, || parse_dump(SPLIT));
        assert_eq!(got, Err(BuildError::Refused { verb: "split 5 h".to_string(), rc: -13 }));
        let got = build(&p, 5, parse_dump(ROOT).unwrap(), |_| 0, || None);
        assert_eq!(got, Err(BuildError::Unreadable));
    }

    #[test]
    fn weights_and_modes_land_on_the_panes_the_splits_made() {
        let tabbed = LayoutNode::Container {
            mode: LayoutMode::Tabbed,
            active: 1,
            children: vec![
                leaf("a"),
                LayoutNode::Leaf { tag: "b".to_string(), env: false, weight: 300 },
            ],
            weight: DEFAULT_WEIGHT,
        };
        let p = plan(&tabbed, None);
        let mut said: Vec<String> = Vec::new();
        let got = build(&p, 5, parse_dump(ROOT).unwrap(), |c| {
            said.push(c.to_string());
            0
        }, || parse_dump(SPLIT));
        assert_eq!(got, Ok(vec![Some(5), Some(6)]));
        assert_eq!(
            said,
            vec!["split 5 h".to_string(), "mode 7 tabbed".to_string(), "weight 6 300".to_string()]
        );
    }

    #[test]
    fn a_lone_leaf_needs_no_verb() {
        let p = plan(&leaf("a"), None);
        let got = build(&p, 9, parse_dump(ROOT).unwrap(), |_| -1, || None);
        assert_eq!(got, Ok(vec![Some(9)]));
    }
}
