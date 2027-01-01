//! Ordered compositor ownership changes and decisions; never drawing events.
use crate::interaction_control::{Op, Reply, Request, OWNER};
use alloc::collections::VecDeque;

pub const RECORD_BYTES: usize = 80;
pub const SELECT: [u8; 16] = *b"HIO1\x01\0\0\0\0\0\0\0\0\0\0\0";
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Body {
    Ready(u64),
    FocusLost {
        leaf: u32,
        binding: u64,
        epoch: u64,
    },
    Terminal {
        leaf: u32,
        binding: u64,
        foreground: u64,
        subject: u64,
    },
    Retired {
        leaf: u32,
        binding: u64,
    },
    Reset,
    Decision {
        leaf: u32,
        binding: u64,
        request: u64,
        op: Op,
        result: Result<Reply, u32>,
    },
    /// Of a program with tiles of its own: the one that has the focus now.
    FocusGained {
        leaf: u32,
        binding: u64,
    },
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Record {
    pub sequence: u64,
    pub body: Body,
}
fn word(b: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
}
impl Record {
    pub fn encode(self) -> [u8; RECORD_BYTES] {
        let (kind, request, leaf, binding, words) = match self.body {
            Body::Ready(id) => (1, 0, 0, 0, [id, 0, 0, 0, 0]),
            Body::FocusLost {
                leaf,
                binding,
                epoch,
            } => (2, 0, leaf, binding, [epoch, 0, 0, 0, 0]),
            Body::Terminal {
                leaf,
                binding,
                foreground,
                subject,
            } => (3, 0, leaf, binding, [foreground, subject, 0, 0, 0]),
            Body::Retired { leaf, binding } => (4, 0, leaf, binding, [0; 5]),
            Body::Reset => (5, 0, 0, 0, [0; 5]),
            Body::Decision {
                leaf,
                binding,
                request,
                op,
                result,
            } => (
                6,
                request,
                leaf,
                binding,
                match result {
                    Ok(r) => [op as u64, 0, r.focus, r.seat, r.foreground],
                    Err(e) => [op as u64, e as u64, 0, 0, 0],
                },
            ),
            Body::FocusGained { leaf, binding } => (7, 0, leaf, binding, [0; 5]),
        };
        let mut b = [0; RECORD_BYTES];
        b[..4].copy_from_slice(b"HIO1");
        b[4] = 1;
        b[6] = kind;
        b[8..16].copy_from_slice(&self.sequence.to_le_bytes());
        b[16..24].copy_from_slice(&request.to_le_bytes());
        b[24..28].copy_from_slice(&leaf.to_le_bytes());
        b[32..40].copy_from_slice(&binding.to_le_bytes());
        for (i, w) in words.into_iter().enumerate() {
            b[40 + i * 8..48 + i * 8].copy_from_slice(&w.to_le_bytes());
        }
        b
    }
    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() != RECORD_BYTES
            || b[..4] != *b"HIO1"
            || b[4..6] != [1, 0]
            || b[7] != 0
            || b[28..32] != [0; 4]
        {
            return None;
        }
        let sequence = word(b, 8);
        if sequence == 0 || sequence == u64::MAX {
            return None;
        }
        let request = word(b, 16);
        let leaf = u32::from_le_bytes(b[24..28].try_into().unwrap());
        let binding = word(b, 32);
        let w = [
            word(b, 40),
            word(b, 48),
            word(b, 56),
            word(b, 64),
            word(b, 72),
        ];
        let route = leaf != 0 && binding != 0 && binding & OWNER == 0;
        // A program with a tile of its own: no leaf, and nothing of a terminal's.
        let program = binding & OWNER != 0 && binding != OWNER;
        let owner = leaf == 0 && program;
        let body = match b[6] {
            1 if request == 0 && leaf == 0 && binding == 0 && w[0] != 0 && w[1..] == [0; 4] => {
                Body::Ready(w[0])
            }
            2 if request == 0
                && (route || owner)
                && w[0] != 0
                && w[0] != u64::MAX
                && w[1..] == [0; 4] =>
            {
                Body::FocusLost {
                    leaf,
                    binding,
                    epoch: w[0],
                }
            }
            3 if request == 0 && route && w[0] != 0 && w[2..] == [0; 3] => Body::Terminal {
                leaf,
                binding,
                foreground: w[0],
                subject: w[1],
            },
            4 if request == 0 && (route || owner) && w == [0; 5] => Body::Retired { leaf, binding },
            5 if request == 0 && leaf == 0 && binding == 0 && w == [0; 5] => Body::Reset,
            6 if request != 0 && (route || owner) => {
                let op = Op::of(w[0])?;
                let its_own = match op {
                    Op::Check => true,
                    Op::BindOwner => owner,
                    _ => route,
                };
                if !its_own {
                    return None;
                }
                let result = if w[1] == 0 {
                    let without = owner || op == Op::Unbind;
                    if w[2] == 0 || w[2] == u64::MAX || without != (w[4] == 0) {
                        return None;
                    }
                    Ok(Reply {
                        op,
                        request,
                        focus: w[2],
                        seat: w[3],
                        foreground: w[4],
                    })
                } else {
                    if w[1] > 4095 || w[2..] != [0; 3] {
                        return None;
                    }
                    Err(w[1] as u32)
                };
                Body::Decision {
                    leaf,
                    binding,
                    request,
                    op,
                    result,
                }
            }
            // Which of its tiles: the one record of such a program that names a leaf.
            7 if request == 0 && leaf != 0 && program && w == [0; 5] => {
                Body::FocusGained { leaf, binding }
            }
            _ => return None,
        };
        Some(Self { sequence, body })
    }
}
impl Body {
    /// Whose terminal or program it is about.
    fn route(&self) -> (u32, u64) {
        match *self {
            Self::Ready(_) | Self::Reset => (0, 0),
            Self::FocusLost { leaf, binding, .. }
            | Self::Terminal { leaf, binding, .. }
            | Self::Retired { leaf, binding }
            | Self::Decision { leaf, binding, .. } => (leaf, binding),
            Self::FocusGained { binding, .. } => (0, binding),
        }
    }
    pub fn decision(r: Request, result: Result<Reply, u32>) -> Self {
        Self::Decision {
            leaf: r.leaf,
            binding: r.binding,
            request: r.request,
            op: r.op,
            result,
        }
    }
}
/// Terminals, and as many programs with tiles of their own: one a pane, and one that is
/// just being bound.
pub const BINDINGS: usize = crate::layout::MAX_PANES + 1;
/// The states of one foreground job that `push` keeps apart.
const STATES: usize = 3;
/// All that can be unread. One request is out at a time, so one decision at most stands in
/// the journal, with a run of records before it and one after. In a run there are of a
/// terminal a focus loss, its states and its end, of a program a loss, a gain and its end,
/// and one Reset.
pub const CAPACITY: usize = 2 * (BINDINGS * (1 + STATES + 1 + 3) + 1) + 2;

/// What the compositor has to say and nobody has read yet. A program can change the
/// foreground job or the focus faster than the session reads, so records are merged where a
/// reader ends the same: the first loss of the focus and the last gain, the last
/// foreground job, the end.
/// Never across a decision, which was made between what stands before and after it.
/// Should it fill all the same, the whole history is poisoned and none of it hidden.
pub struct Journal {
    entries: VecDeque<Body>,
    next: u64,
    merged: u64,
    failed: bool,
}
impl Journal {
    /// All the room it will ever need, or None.
    pub fn new(identity: u64) -> Option<Self> {
        if identity == 0 {
            return None;
        }
        let mut entries = VecDeque::new();
        entries.try_reserve_exact(CAPACITY).ok()?;
        entries.push_back(Body::Ready(identity));
        Some(Self {
            entries,
            next: 1,
            merged: 0,
            failed: false,
        })
    }
    pub fn poison(&mut self) {
        self.failed = true;
        self.entries.clear();
    }
    pub fn failed(&self) -> bool {
        self.failed
    }
    /// Records that nobody will read, for others stand for them.
    pub fn merged(&self) -> u64 {
        self.merged
    }
    pub fn push(&mut self, body: Body) -> Result<(), ()> {
        if self.failed {
            return Err(());
        }
        let r = Record { sequence: 1, body };
        if Record::decode(&r.encode()) != Some(r) {
            self.poison();
            return Err(());
        }
        let before = self.entries.len();
        let adds = self.adds(body);
        self.merged += (before - self.entries.len()) as u64 + !adds as u64;
        if !adds {
            return Ok(());
        }
        if self.entries.len() == CAPACITY {
            self.poison();
            return Err(());
        }
        self.entries.push_back(body);
        Ok(())
    }
    /// Takes out what `body` makes needless. False when it says nothing new itself.
    fn adds(&mut self, body: Body) -> bool {
        let run = self
            .entries
            .iter()
            .rposition(|b| matches!(b, Body::Decision { .. } | Body::Ready(_)))
            .map_or(0, |i| i + 1);
        let its = |b: &Body| b.route() == body.route();
        match body {
            Body::Ready(_) | Body::Decision { .. } => true,
            // What it cancels was begun by a decision, and none stands in between; or the
            // reader began it since, and that decision comes after both.
            Body::Reset | Body::FocusLost { .. } => {
                // What was gained before a loss is not there any more.
                let gained = |b: &Body| its(b) && matches!(b, Body::FocusGained { .. });
                self.remove(run, gained);
                !self
                    .entries
                    .range(run..)
                    .any(|b| its(b) && core::mem::discriminant(b) == core::mem::discriminant(&body))
            }
            Body::FocusGained { .. } => {
                self.remove(run, |b| its(b) && matches!(b, Body::FocusGained { .. }));
                true
            }
            Body::Terminal { foreground, .. } => {
                // A foreground job's number is never used again: the new one ends whatever
                // stood under it. Under the SAME number a nomination that came and went has
                // to be told, for a reader that sees only the last state would miss it.
                self.remove(run, |b| {
                    its(b) && matches!(b, Body::Terminal { foreground: f, .. } if *f != foreground)
                });
                let mut states = (run..self.entries.len()).filter(|&i| {
                    its(&self.entries[i]) && matches!(self.entries[i], Body::Terminal { .. })
                });
                let last = states.clone().last();
                if last.is_some_and(|i| self.entries[i] == body) {
                    return false;
                }
                // Two that differ have ended every registration there was.
                if states.nth(STATES - 1).is_some() {
                    self.entries.remove(last.unwrap());
                }
                true
            }
            Body::Retired { .. } => {
                self.remove(run, its);
                true
            }
        }
    }
    fn remove(&mut self, from: usize, gone: impl Fn(&Body) -> bool) {
        for i in (from..self.entries.len()).rev() {
            if gone(&self.entries[i]) {
                self.entries.remove(i);
            }
        }
    }
    /// The next record; its number is given here, so that there is no gap.
    pub fn pop(&mut self) -> Result<Option<Record>, ()> {
        if self.failed {
            return Err(());
        }
        let Some(&body) = self.entries.front() else {
            return Ok(None);
        };
        if self.next == u64::MAX {
            self.poison();
            return Err(());
        }
        self.entries.pop_front();
        let sequence = self.next;
        self.next += 1;
        Ok(Some(Record { sequence, body }))
    }
}
/// Only exact contiguous records from a fresh stream may reach the owner.
pub struct Receiver {
    next: u64,
    identity: Option<u64>,
    failed: bool,
}
impl Default for Receiver {
    fn default() -> Self {
        Self::new()
    }
}
impl Receiver {
    pub const fn new() -> Self {
        Self {
            next: 1,
            identity: None,
            failed: false,
        }
    }
    pub fn identity(&self) -> Option<u64> {
        if self.failed {
            None
        } else {
            self.identity
        }
    }
    pub fn accept(&mut self, bytes: &[u8]) -> Result<Record, ()> {
        let r = Record::decode(bytes);
        if self.failed
            || r.is_none_or(|r| {
                r.sequence != self.next || matches!(r.body, Body::Ready(_)) != (self.next == 1)
            })
        {
            self.failed = true;
            return Err(());
        }
        let r = r.unwrap();
        if let Body::Ready(id) = r.body {
            self.identity = Some(id);
        }
        self.next += 1;
        Ok(r)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::{vec, vec::Vec};
    fn lost(epoch: u64) -> Body {
        Body::FocusLost {
            leaf: 2,
            binding: 3,
            epoch,
        }
    }
    #[test]
    fn initial_normal_seat_generation_zero_is_valid() {
        let body = Body::Decision {
            leaf: 3,
            binding: 588,
            request: 101,
            op: Op::Publish,
            result: Ok(Reply {
                op: Op::Publish,
                request: 101,
                focus: 16,
                seat: 0,
                foreground: 3,
            }),
        };
        let mut journal = Journal::new(1).unwrap();
        assert_eq!(journal.push(body), Ok(()));
        journal.pop().unwrap();
        assert_eq!(journal.pop().unwrap().unwrap().body, body);
    }
    #[test]
    fn independent_little_endian_fixture_and_malformed_records() {
        let r = Record {
            sequence: 7,
            body: lost(11),
        };
        let mut fixture = [0u8; 80];
        fixture[..4].copy_from_slice(b"HIO1");
        fixture[4] = 1;
        fixture[6] = 2;
        fixture[8] = 7;
        fixture[24] = 2;
        fixture[32] = 3;
        fixture[40] = 11;
        assert_eq!(r.encode(), fixture);
        assert_eq!(Record::decode(&fixture), Some(r));
        for at in [4, 5, 7, 16, 28, 48, 56, 64, 72] {
            let mut bad = fixture;
            bad[at] = 255;
            assert_eq!(Record::decode(&bad), None, "byte {at}");
        }
        for n in 0..80 {
            assert_eq!(Record::decode(&fixture[..n]), None);
        }
        fixture[40] = 0;
        assert_eq!(Record::decode(&fixture), None);
    }
    #[test]
    fn every_body_roundtrips_and_reserved_fields_stay_zero() {
        for body in [
            Body::Ready(2),
            lost(4),
            Body::Terminal {
                leaf: 2,
                binding: 3,
                foreground: 4,
                subject: 0,
            },
            Body::Retired {
                leaf: 2,
                binding: 3,
            },
            Body::Reset,
            Body::FocusGained {
                leaf: 2,
                binding: OWNER | 3,
            },
            Body::Decision {
                leaf: 2,
                binding: 3,
                request: 5,
                op: Op::Check,
                result: Ok(Reply {
                    op: Op::Check,
                    request: 5,
                    focus: 6,
                    seat: 7,
                    foreground: 8,
                }),
            },
            Body::Decision {
                leaf: 2,
                binding: 3,
                request: 5,
                op: Op::Check,
                result: Err(1),
            },
        ] {
            let r = Record { sequence: 1, body };
            assert_eq!(Record::decode(&r.encode()), Some(r));
            let mut b = r.encode();
            b[28] = 1;
            assert_eq!(Record::decode(&b), None);
        }
    }
    fn of(binding: u64, epoch: u64) -> Body {
        Body::FocusLost {
            leaf: 2,
            binding,
            epoch,
        }
    }
    fn state(binding: u64, foreground: u64, subject: u64) -> Body {
        Body::Terminal {
            leaf: 2,
            binding,
            foreground,
            subject,
        }
    }
    fn end(binding: u64) -> Body {
        Body::Retired { leaf: 2, binding }
    }
    fn decided(request: u64) -> Body {
        Body::Decision {
            leaf: 2,
            binding: 3,
            request,
            op: Op::Check,
            result: Err(1),
        }
    }
    /// Which bytes a record of its kind says something with; every other one has to be zero.
    #[test]
    fn a_byte_that_a_kind_does_not_use_has_to_be_zero() {
        let program = OWNER | 3;
        let reply = |foreground| Reply {
            op: Op::Check,
            request: 5,
            focus: 6,
            seat: 7,
            foreground,
        };
        let decision = |leaf, binding, result| Body::Decision {
            leaf,
            binding,
            request: 5,
            op: Op::Check,
            result,
        };
        let (request, leaf, binding) = (16..24, 24..28, 32..40);
        let word = |i: usize| 40 + i * 8..48 + i * 8;
        for (body, used) in [
            (Body::Ready(2), vec![word(0)]),
            (lost(4), vec![leaf.clone(), binding.clone(), word(0)]),
            (
                state(3, 4, 5),
                vec![leaf.clone(), binding.clone(), word(0), word(1)],
            ),
            (end(3), vec![leaf.clone(), binding.clone()]),
            (Body::Reset, vec![]),
            (
                Body::FocusGained {
                    leaf: 2,
                    binding: program,
                },
                vec![leaf.clone(), binding.clone()],
            ),
            (
                decision(2, 3, Ok(reply(8))),
                vec![
                    request.clone(),
                    leaf.clone(),
                    binding.clone(),
                    word(0),
                    word(2),
                    word(3),
                    word(4),
                ],
            ),
            (
                decision(2, 3, Err(1)),
                vec![
                    request.clone(),
                    leaf.clone(),
                    binding.clone(),
                    word(0),
                    word(1),
                ],
            ),
            // A program has no leaf here and no foreground job.
            (
                decision(0, program, Ok(reply(0))),
                vec![request.clone(), binding.clone(), word(0), word(2), word(3)],
            ),
            (
                decision(0, program, Err(1)),
                vec![request.clone(), binding.clone(), word(0), word(1)],
            ),
        ] {
            let r = Record { sequence: 1, body };
            let good = r.encode();
            assert_eq!(Record::decode(&good), Some(r));
            for at in (5..6).chain(7..8).chain(16..RECORD_BYTES) {
                if used.iter().any(|field| field.contains(&at)) {
                    continue;
                }
                let mut b = good;
                assert_eq!(b[at], 0, "{body:?}: byte {at}");
                b[at] = 1;
                assert_eq!(Record::decode(&b), None, "{body:?}: byte {at}");
            }
        }
    }
    #[test]
    fn a_number_that_can_name_nothing_is_refused() {
        let refused = |sequence, body| {
            let r = Record { sequence, body };
            Record::decode(&r.encode()).is_none()
        };
        let decision = |request, result| Body::Decision {
            leaf: 2,
            binding: 3,
            request,
            op: Op::Check,
            result,
        };
        let reply = |focus| {
            Ok(Reply {
                op: Op::Check,
                request: 5,
                focus,
                seat: 7,
                foreground: 8,
            })
        };
        assert!(!refused(1, decision(5, reply(6))) && !refused(1, decision(5, Err(4095))));
        for (sequence, body) in [
            (0, Body::Reset),
            (u64::MAX, Body::Reset),
            (1, Body::Ready(0)),
            (1, lost(0)),
            (1, lost(u64::MAX)),
            (1, state(3, 0, 5)),
            (1, decision(0, Err(1))),
            (1, decision(5, reply(0))),
            (1, decision(5, reply(u64::MAX))),
            (1, decision(5, Err(4096))),
        ] {
            assert!(refused(sequence, body), "{sequence}: {body:?}");
        }
    }
    fn unread(told: &[Body]) -> Vec<Body> {
        let mut j = Journal::new(1).unwrap();
        for &b in told {
            j.push(b).unwrap();
        }
        let mut receiver = Receiver::new();
        let mut out = Vec::new();
        while let Some(r) = j.pop().unwrap() {
            out.push(receiver.accept(&r.encode()).expect("a gap").body);
        }
        assert_eq!(out.remove(0), Body::Ready(1));
        out
    }
    #[test]
    fn an_owner_has_no_leaf_no_terminal_record_and_no_foreground() {
        let binding = crate::interaction_control::owner_binding(7).unwrap();
        let taken = |body| {
            let r = Record { sequence: 1, body };
            Record::decode(&r.encode()) == Some(r)
        };
        let decided = |op, leaf, binding, foreground| Body::Decision {
            leaf,
            binding,
            request: 5,
            op,
            result: Ok(Reply {
                op,
                request: 5,
                focus: 6,
                seat: 0,
                foreground,
            }),
        };
        let refused = |op, leaf, binding| Body::Decision {
            leaf,
            binding,
            request: 5,
            op,
            result: Err(1),
        };
        assert!(taken(Body::FocusLost {
            leaf: 0,
            binding,
            epoch: 4
        }));
        assert!(taken(Body::Retired { leaf: 0, binding }));
        assert_eq!(
            taken(Body::FocusGained { leaf: 2, binding }),
            true,
            "it names a tile"
        );
        for (leaf, binding) in [(0, binding), (2, 3), (2, OWNER), (2, 0)] {
            let gained = Body::FocusGained { leaf, binding };
            assert_eq!(taken(gained), false, "{gained:?}");
        }
        assert!(!taken(Body::Terminal {
            leaf: 0,
            binding,
            foreground: 1,
            subject: 6
        }));
        for (leaf, binding) in [(2, binding), (0, 3), (0, OWNER)] {
            assert!(!taken(Body::FocusLost {
                leaf,
                binding,
                epoch: 4
            }));
            assert!(!taken(Body::Retired { leaf, binding }));
            assert!(!taken(decided(Op::BindOwner, leaf, binding, 0)));
            assert!(!taken(refused(Op::BindOwner, leaf, binding)));
        }
        for op in [Op::Bind, Op::Publish, Op::Check, Op::Unbind, Op::BindOwner] {
            let its_own = matches!(op, Op::Check | Op::BindOwner);
            assert_eq!(taken(decided(op, 0, binding, 0)), its_own, "{op:?}");
            assert_eq!(taken(refused(op, 0, binding)), its_own, "{op:?}");
            assert!(
                !taken(decided(op, 0, binding, 8)),
                "{op:?}: an owner has no foreground"
            );
            assert_eq!(
                taken(refused(op, 2, 3)),
                op != Op::BindOwner,
                "{op:?}: a terminal's"
            );
        }
    }
    #[test]
    fn overflow_discards_history_and_never_recovers_in_place() {
        let mut j = Journal::new(1).unwrap();
        for n in 1..CAPACITY {
            j.push(of(n as u64, 1)).unwrap();
        }
        assert_eq!(j.push(of(CAPACITY as u64, 1)), Err(()));
        assert!(j.failed());
        assert_eq!(j.pop(), Err(()));
        assert_eq!(j.push(Body::Reset), Err(()));
    }
    #[test]
    fn unread_records_merge_to_the_first_loss_the_last_job_and_the_end() {
        assert_eq!(
            unread(&[of(3, 5), of(4, 6), of(3, 7), of(4, 8)]),
            [of(3, 5), of(4, 6)]
        );
        assert_eq!(
            unread(&[
                state(3, 1, 9),
                of(3, 5),
                state(4, 1, 9),
                state(3, 2, 0),
                state(3, 3, 0)
            ]),
            [of(3, 5), state(4, 1, 9), state(3, 3, 0)]
        );
        // Under one number every state counts: a nomination that was lost and came back.
        assert_eq!(
            unread(&[
                state(3, 1, 9),
                state(3, 1, 0),
                state(3, 1, 0),
                state(3, 1, 9)
            ]),
            [state(3, 1, 9), state(3, 1, 0), state(3, 1, 9)]
        );
        assert_eq!(
            unread(&[
                state(3, 1, 9),
                state(3, 1, 0),
                state(3, 1, 8),
                state(3, 1, 7)
            ]),
            [state(3, 1, 9), state(3, 1, 0), state(3, 1, 7)]
        );
        assert_eq!(
            unread(&[
                state(3, 1, 9),
                of(3, 5),
                of(4, 5),
                end(3),
                Body::Reset,
                Body::Reset
            ]),
            [of(4, 5), end(3), Body::Reset]
        );
    }
    #[test]
    fn of_a_program_s_focus_the_first_loss_and_the_last_gain_stay() {
        let gain = |leaf, n| Body::FocusGained {
            leaf,
            binding: OWNER | n,
        };
        let loss = |epoch, n| Body::FocusLost {
            leaf: 0,
            binding: OWNER | n,
            epoch,
        };
        for (told, stays) in [
            (vec![gain(2, 1), gain(3, 1)], vec![gain(3, 1)]),
            (vec![gain(2, 1), loss(5, 1)], vec![loss(5, 1)]),
            (
                vec![loss(5, 1), gain(2, 1), loss(6, 1), gain(3, 1)],
                vec![loss(5, 1), gain(3, 1)],
            ),
            (vec![loss(5, 1), gain(2, 1), loss(6, 1)], vec![loss(5, 1)]),
            // Another program's, and a terminal's that has the leaf's number.
            (
                vec![gain(2, 1), loss(5, 2), of(1, 6)],
                vec![gain(2, 1), loss(5, 2), of(1, 6)],
            ),
            (vec![gain(2, 1), gain(2, 2)], vec![gain(2, 1), gain(2, 2)]),
            (
                vec![
                    gain(2, 1),
                    Body::Retired {
                        leaf: 0,
                        binding: OWNER | 1,
                    },
                ],
                vec![Body::Retired {
                    leaf: 0,
                    binding: OWNER | 1,
                }],
            ),
            (
                vec![gain(2, 1), decided(1), loss(5, 1), gain(2, 1)],
                vec![gain(2, 1), decided(1), loss(5, 1), gain(2, 1)],
            ),
        ] {
            assert_eq!(unread(&told), stays, "{told:?}");
        }
    }
    #[test]
    fn nothing_merges_across_a_decision() {
        let told = [
            of(3, 5),
            state(3, 1, 9),
            Body::Reset,
            decided(1),
            of(3, 7),
            state(3, 2, 9),
            Body::Reset,
        ];
        assert_eq!(unread(&told), told);
        assert_eq!(
            unread(&[of(3, 5), state(3, 1, 9), decided(1), end(3)]),
            [of(3, 5), state(3, 1, 9), decided(1), end(3)]
        );
    }
    /// Every terminal and every program there can be, whatever they do, around the one
    /// decision that can be unread.
    #[test]
    fn no_storm_fills_the_journal() {
        let mut j = Journal::new(1).unwrap();
        let mut seed = 1u64;
        let mut some = |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        for run in 0..2 {
            for epoch in 1..100_000 {
                let binding = 3 + some(BINDINGS as u64);
                let owner = binding | OWNER;
                let body = match some(8) {
                    0 => of(binding, epoch),
                    1 => state(binding, epoch / 5000 + 1, some(5)),
                    2 => Body::Reset,
                    3 | 4 => Body::FocusGained {
                        leaf: 1 + some(BINDINGS as u64) as u32,
                        binding: owner,
                    },
                    5 => Body::FocusLost {
                        leaf: 0,
                        binding: owner,
                        epoch,
                    },
                    // Rare, for an end takes out all that would pile up.
                    6 if some(64) == 0 => end(binding),
                    6 if some(64) == 0 => Body::Retired {
                        leaf: 0,
                        binding: owner,
                    },
                    _ => state(binding, epoch / 5000 + 1, 0),
                };
                assert_eq!(j.push(body), Ok(()), "{epoch}: {body:?}");
            }
            if run == 0 {
                j.push(decided(1)).unwrap();
            }
        }
        assert!(!j.failed());
    }
    #[test]
    fn ordered_round_trips_have_no_gap() {
        let mut j = Journal::new(1).unwrap();
        let mut receiver = Receiver::new();
        receiver
            .accept(&j.pop().unwrap().unwrap().encode())
            .unwrap();
        let mut heard = |j: &mut Journal| {
            receiver
                .accept(&j.pop().unwrap().unwrap().encode())
                .unwrap()
                .body
        };
        for n in 1..2000 {
            for told in [of(3, n), of(3, n + 1), of(4, n)] {
                j.push(told).unwrap();
            }
            assert_eq!(heard(&mut j), of(3, n));
            assert_eq!(heard(&mut j), of(4, n));
            assert_eq!(j.pop(), Ok(None));
        }
    }
    #[test]
    fn duplicate_gap_wrong_ready_and_exhaustion_poison() {
        for seq in [1, 3] {
            let mut r = Receiver::new();
            r.accept(
                &Record {
                    sequence: 1,
                    body: Body::Ready(1),
                }
                .encode(),
            )
            .unwrap();
            assert!(r
                .accept(
                    &Record {
                        sequence: seq,
                        body: lost(5)
                    }
                    .encode()
                )
                .is_err());
            assert!(r
                .accept(
                    &Record {
                        sequence: 2,
                        body: lost(5)
                    }
                    .encode()
                )
                .is_err());
            assert_eq!(r.identity(), None);
        }
        let mut r = Receiver::new();
        assert!(r
            .accept(
                &Record {
                    sequence: 1,
                    body: lost(5)
                }
                .encode()
            )
            .is_err());
        let mut j = Journal::new(1).unwrap();
        j.next = u64::MAX;
        assert_eq!(j.pop(), Err(()));
        assert_eq!(j.push(lost(1)), Err(()));
    }
}
