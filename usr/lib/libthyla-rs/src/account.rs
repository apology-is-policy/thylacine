//! The memory account ABI, docs/SHARED-MEMORY-ACCOUNTING.md section 13: the mirror of the
//! kernel's `thylacine/account.h`, held to one byte record by tools/test-account-abi.py.
//! Standalone and syscall-free, so that test can compile it alone.

pub const ACCOUNT_VERSION: u32 = 1;
/// The query's longer records, [`AccountQuery2`] and [`AccountQuery3`]; every other record is
/// version 1.
pub const ACCOUNT_QUERY_VERSION2: u32 = 2;
pub const ACCOUNT_QUERY_VERSION3: u32 = 3;

/// In place of a handle, the caller's own account. No handle is negative.
pub const ACCOUNT_SELF: i32 = -1;

/// No ceiling of the account's own: section 4's default for the class bounds it.
pub const ACCOUNT_LIMIT_NONE: u64 = !0;

pub const ACCOUNT_QUERY: u32 = 1;
pub const ACCOUNT_CHILD: u32 = 2;
pub const ACCOUNT_SET_LIMITS: u32 = 3;
pub const VOUCHER_CREATE: u32 = 4;
pub const VOUCHER_CLOSE: u32 = 5;
pub const ALLOCATE_FUNDED: u32 = 6;
pub const ACCOUNT_WATCH: u32 = 7;

pub const CLASS_ALLOC: u32 = 0;
pub const CLASS_RETAIN: u32 = 1;
pub const CLASS_META: u32 = 2;
pub const CLASS_DEVICE: u32 = 3;
pub const ACCOUNT_CLASSES: usize = 4;

/// `ALLOCATE_FUNDED`'s kinds: a weave, and a GPU buffer.
pub const FUND_WEAVE: u32 = 1;
pub const FUND_GPU_BO: u32 = 2;

pub const ACCOUNT_NORMAL: u32 = 0;
pub const ACCOUNT_WARNING: u32 = 1;
pub const ACCOUNT_CRITICAL: u32 = 2;

pub const REASON_ACCOUNT_LIMIT: u32 = 1;
pub const REASON_RETENTION_LIMIT: u32 = 2;
pub const REASON_PHYSICAL_PRESSURE: u32 = 3;
pub const REASON_CONTIGUOUS_UNAVAILABLE: u32 = 4;
pub const REASON_DEVICE_BUDGET: u32 = 5;
pub const REASON_METADATA_LIMIT: u32 = 6;
pub const REASON_UNSUPPORTED_LAYOUT: u32 = 7;
pub const REASON_PERMISSION_DENIED: u32 = 8;
pub const REASON_STALE_GRANT: u32 = 9;

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountRecHdr {
    pub version: u32,
    pub size: u32,
    pub flags: u32,
    pub pad: u32,
    pub incarnation: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountClass {
    pub used: u64,
    pub reserved: u64,
    pub limit: u64,
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountQuery {
    pub h: AccountRecHdr,
    pub generation: u64,
    pub level: u32,
    pub limiting: u32,
    pub headroom: u64,
    pub reclaim_target: u64,
    pub retained_after_exit: u64,
    pub awaiting_device: u64,
    pub c: [AccountClass; ACCOUNT_CLASSES],
}

/// `ACCOUNT_QUERY` version 2: version 1's record, then the 9P fid slots of the account and
/// its descendants. Slots, not bytes; `reserved` is 0 and `limit` `ACCOUNT_LIMIT_NONE` while
/// the count refuses nothing.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountQuery2 {
    pub q: AccountQuery,
    pub fids: AccountClass,
}

/// `ACCOUNT_QUERY` version 3: version 2's record, then the room of each class in bytes, under its
/// nearest limit and, for a RAM class that meets none, in the pool. `headroom` is one of them.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountQuery3 {
    pub q: AccountQuery2,
    pub room: [u64; ACCOUNT_CLASSES],
}

/// `ACCOUNT_WATCH`, through the self selector: returns a handle on the caller's own account that
/// can be queried and polled and nothing else. `h.incarnation` comes back as the account's.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountWatchRec {
    pub h: AccountRecHdr,
}

/// `ACCOUNT_CHILD`: `h.incarnation` is the account being subdivided. The call returns the
/// new account's control handle and `created` carries its incarnation. From then on nobody can
/// debug the caller, as after `t_set_traceable(0)`.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountChildRec {
    pub h: AccountRecHdr,
    pub created: u64,
}

/// `ACCOUNT_SET_LIMITS`: the whole vector, in bytes, rounded down to pages. Every class
/// changes or none does.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountLimitsRec {
    pub h: AccountRecHdr,
    pub limit: [u64; ACCOUNT_CLASSES],
}

#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountOutcome {
    pub request_id: u64,
    pub cls: u32,
    pub reason: u32,
    pub requested: u64,
    pub available: u64,
    pub limiting_account: u64,
}

/// `VOUCHER_CREATE` and `VOUCHER_CLOSE`. `conn` is the caller's end of a /srv connection, or
/// any file of a 9P session over one. CREATE sets `bytes` of `CLASS_ALLOC`, what one object of
/// that size takes, aside and answers with `id`; CLOSE names `id`, with `cls` and `bytes` zero.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountVoucherRec {
    pub h: AccountRecHdr,
    pub conn: i32,
    pub cls: u32,
    pub bytes: u64,
    pub id: u64,
}

/// `ALLOCATE_FUNDED`: an object paid for by voucher `id` of the connection whose server's end
/// `conn` is. The call returns its handle; `out` is written when it is refused.
#[repr(C)]
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct AccountFundRec {
    pub h: AccountRecHdr,
    pub conn: i32,
    pub kind: u32,
    pub rights: u32,
    pub pad: u32,
    pub id: u64,
    pub size: u64,
    pub out: AccountOutcome,
}

const _: () = {
    use core::mem::{offset_of, size_of};
    assert!(size_of::<AccountRecHdr>() == 24);
    assert!(size_of::<AccountClass>() == 24);
    assert!(size_of::<AccountQuery>() == 168);
    assert!(offset_of!(AccountQuery, c) == 72);
    assert!(size_of::<AccountQuery2>() == 192);
    assert!(offset_of!(AccountQuery2, fids) == 168);
    assert!(size_of::<AccountQuery3>() == 224);
    assert!(offset_of!(AccountQuery3, room) == 192);
    assert!(size_of::<AccountWatchRec>() == 24);
    assert!(size_of::<AccountChildRec>() == 32);
    assert!(offset_of!(AccountChildRec, created) == 24);
    assert!(size_of::<AccountLimitsRec>() == 56);
    assert!(offset_of!(AccountLimitsRec, limit) == 24);
    assert!(size_of::<AccountOutcome>() == 40);
    assert!(size_of::<AccountVoucherRec>() == 48);
    assert!(offset_of!(AccountVoucherRec, id) == 40);
    assert!(size_of::<AccountFundRec>() == 96);
    assert!(offset_of!(AccountFundRec, out) == 56);
};
