//! Fixed compositor control records; only the declared session may submit them.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u16)]
pub enum Op {
    Bind = 1,
    Publish = 2,
    Check = 3,
    Unbind = 4,
    /// Bind and Publish in one, for a program with a tile of its own.
    BindOwner = 5,
}
impl Op {
    pub(crate) fn of(n: u64) -> Option<Self> {
        Some(match n {
            1 => Self::Bind,
            2 => Self::Publish,
            3 => Self::Check,
            4 => Self::Unbind,
            5 => Self::BindOwner,
            _ => return None,
        })
    }
}
/// Set in the binding of a program with a tile of its own, never in a terminal's.
pub const OWNER: u64 = 1 << 63;
/// The binding of the owner that registers under this controller generation.
pub const fn owner_binding(controller: u64) -> Option<u64> {
    if controller == 0 || controller & OWNER != 0 {
        None
    } else {
        Some(controller | OWNER)
    }
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Request {
    pub op: Op,
    pub request: u64,
    pub leaf: u32,
    pub binder_pid: u32,
    pub binding: u64,
    pub foreground: u64,
    pub subject: u64,
    pub controller: u64,
    pub context: u64,
    pub epoch: u64,
}
pub const REQUEST_BYTES: usize = 80;
pub const REPLY_BYTES: usize = 40;
fn u32at(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes(b[at..at + 4].try_into().unwrap())
}
fn u64at(b: &[u8], at: usize) -> u64 {
    u64::from_le_bytes(b[at..at + 8].try_into().unwrap())
}
impl Request {
    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() != REQUEST_BYTES || &b[..4] != b"HIA1" || b[4..6] != [1, 0] || u64at(b, 72) != 0
        {
            return None;
        }
        let op = Op::of(u16::from_le_bytes(b[6..8].try_into().unwrap()) as u64)?;
        let r = Self {
            op,
            request: u64at(b, 8),
            leaf: u32at(b, 16),
            binder_pid: u32at(b, 20),
            binding: u64at(b, 24),
            foreground: u64at(b, 32),
            subject: u64at(b, 40),
            controller: u64at(b, 48),
            context: u64at(b, 56),
            epoch: u64at(b, 64),
        };
        let scoped = ![r.subject, r.controller, r.context, r.epoch].contains(&0);
        let formed = if r.binding & OWNER != 0 {
            matches!(op, Op::BindOwner | Op::Check)
                && scoped
                && owner_binding(r.controller) == Some(r.binding)
                && (r.leaf, r.binder_pid, r.foreground) == (0, 0, 0)
        } else {
            r.leaf != 0
                && r.binding != 0
                && match op {
                    Op::Bind | Op::Unbind => {
                        (op == Op::Bind) == (r.binder_pid != 0)
                            && r.foreground | r.subject | r.controller | r.context | r.epoch == 0
                    }
                    Op::Publish | Op::Check => r.binder_pid == 0 && r.foreground != 0 && scoped,
                    Op::BindOwner => false,
                }
        };
        (r.request != 0 && formed).then_some(r)
    }
    pub fn encode(self) -> [u8; REQUEST_BYTES] {
        let mut b = [0; REQUEST_BYTES];
        b[..4].copy_from_slice(b"HIA1");
        b[4] = 1;
        b[6..8].copy_from_slice(&(self.op as u16).to_le_bytes());
        b[8..16].copy_from_slice(&self.request.to_le_bytes());
        b[16..20].copy_from_slice(&self.leaf.to_le_bytes());
        b[20..24].copy_from_slice(&self.binder_pid.to_le_bytes());
        for (i, n) in [
            self.binding,
            self.foreground,
            self.subject,
            self.controller,
            self.context,
            self.epoch,
        ]
        .iter()
        .enumerate()
        {
            b[24 + i * 8..32 + i * 8].copy_from_slice(&n.to_le_bytes());
        }
        b
    }
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Reply {
    pub op: Op,
    pub request: u64,
    pub focus: u64,
    pub seat: u64,
    pub foreground: u64,
}
impl Reply {
    pub fn encode(self) -> [u8; REPLY_BYTES] {
        let mut b = [0; REPLY_BYTES];
        b[..4].copy_from_slice(b"HIA1");
        b[4] = 1;
        b[6..8].copy_from_slice(&(self.op as u16).to_le_bytes());
        for (i, n) in [self.request, self.focus, self.seat, self.foreground]
            .iter()
            .enumerate()
        {
            b[8 + i * 8..16 + i * 8].copy_from_slice(&n.to_le_bytes());
        }
        b
    }
    pub fn decode(b: &[u8], r: Request) -> Option<Self> {
        if b.len() != REPLY_BYTES
            || b[..4] != *b"HIA1"
            || b[4..6] != [1, 0]
            || b[6..8] != (r.op as u16).to_le_bytes()
            || u64at(b, 8) != r.request
        {
            return None;
        }
        Some(Self {
            op: r.op,
            request: r.request,
            focus: u64at(b, 16),
            seat: u64at(b, 24),
            foreground: u64at(b, 32),
        })
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn exact_control_shape_and_reserved_bits() {
        let r = Request {
            op: Op::Bind,
            request: 1,
            leaf: 2,
            binder_pid: 3,
            binding: 4,
            foreground: 0,
            subject: 0,
            controller: 0,
            context: 0,
            epoch: 0,
        };
        let bytes = r.encode();
        assert_eq!(&bytes[..8], b"HIA1\x01\0\x01\0");
        assert_eq!(Request::decode(&bytes), Some(r));
        for n in 0..80 {
            assert!(Request::decode(&bytes[..n]).is_none());
        }
        for at in [0, 4, 6, 32, 40, 48, 56, 64, 72] {
            let mut b = bytes;
            b[at] = 255;
            assert!(Request::decode(&b).is_none());
        }
        let p = Request {
            op: Op::Publish,
            binder_pid: 0,
            foreground: 5,
            subject: 6,
            controller: 7,
            context: 8,
            epoch: 9,
            ..r
        };
        assert_eq!(Request::decode(&p.encode()), Some(p));
        for at in [8, 16, 24, 32, 40, 48, 56, 64] {
            let mut b = p.encode();
            b[at..at + 8].fill(0);
            assert!(Request::decode(&b).is_none());
        }
        let reply = Reply {
            op: p.op,
            request: p.request,
            focus: 11,
            seat: 12,
            foreground: 5,
        };
        assert_eq!(Reply::decode(&reply.encode(), p), Some(reply));
        assert!(Reply::decode(&reply.encode(), Request { request: 2, ..p }).is_none());
        let mut long = reply.encode().to_vec();
        long.push(0);
        for n in (0..REPLY_BYTES).chain([REPLY_BYTES + 1]) {
            assert!(Reply::decode(&long[..n], p).is_none(), "{n} bytes");
        }
        for at in 0..16 {
            let mut b = reply.encode();
            b[at] ^= 1;
            assert!(Reply::decode(&b, p).is_none(), "byte {at}");
        }
    }
    #[test]
    fn an_owner_s_records_have_one_form_and_no_terminal_s() {
        let owner = Request {
            op: Op::BindOwner,
            request: 1,
            leaf: 0,
            binder_pid: 0,
            binding: owner_binding(7).unwrap(),
            foreground: 0,
            subject: 6,
            controller: 7,
            context: 8,
            epoch: 9,
        };
        let taken = |r: Request| Request::decode(&r.encode()) == Some(r);
        assert_eq!(&owner.encode()[..8], b"HIA1\x01\0\x05\0");
        for op in [Op::Bind, Op::Publish, Op::Check, Op::Unbind, Op::BindOwner] {
            assert_eq!(
                taken(Request { op, ..owner }),
                matches!(op, Op::BindOwner | Op::Check),
                "{op:?}"
            );
        }
        for wrong in [
            Request {
                request: 0,
                ..owner
            },
            Request { leaf: 2, ..owner },
            Request {
                binder_pid: 3,
                ..owner
            },
            Request {
                foreground: 5,
                ..owner
            },
            Request {
                subject: 0,
                ..owner
            },
            Request {
                context: 0,
                ..owner
            },
            Request { epoch: 0, ..owner },
            Request {
                controller: 6,
                ..owner
            }, // the binding names another generation
            Request {
                controller: 0,
                binding: OWNER,
                ..owner
            },
            Request {
                binding: 7,
                ..owner
            }, // a terminal's number
        ] {
            assert!(!taken(wrong), "{wrong:?}");
            assert!(
                !taken(Request {
                    op: Op::Check,
                    ..wrong
                }),
                "{wrong:?}"
            );
        }
        let terminal = Request {
            leaf: 2,
            binding: 4,
            foreground: 5,
            ..owner
        };
        assert!(
            taken(Request {
                op: Op::Check,
                ..terminal
            }) && taken(Request {
                op: Op::Publish,
                ..terminal
            })
        );
        assert!(!taken(terminal));
        assert_eq!((owner_binding(0), owner_binding(OWNER)), (None, None));
        assert_eq!(owner_binding(OWNER - 1), Some(u64::MAX));
    }
}
