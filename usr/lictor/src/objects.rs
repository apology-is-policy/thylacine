//! Admission ledger for the normal broker. Trusted resources are never entered
//! here, exported or attached to a normal rendering context. Resource IDs in GPU
//! command streams are additionally scoped by the backend's context attachments;
//! this ledger is not a claim to validate an arbitrary GPU command language.
use alloc::vec::Vec;

pub const TRUSTED_ID_START: u32 = 0x8000_0000;
/// The service's own resources. No client names one (`valid_id`), and each has
/// one owner: the trusted screen's image is in one of the first two, and the
/// normal cursor's plane is the third.
pub const TRUSTED_IMAGES: [u32; 2] = [TRUSTED_ID_START + 1, TRUSTED_ID_START + 3];
pub const TRUSTED_CURSOR: u32 = TRUSTED_ID_START + 2;
/// Whether a bind of `id` whose deadline passed parks the id's free until a
/// later accepted bind. The service's own ids never do: only `unref_own`
/// frees one, at phase 0, and never one a trusted bind may still name. An
/// episode's return there is an accepted restore bind queued behind its
/// bind, or a dead engine; the neutral field shown between two compositors
/// stands from its bind's first command until a later accepted bind queued
/// behind it, and the screen remakes and lets go of nothing meanwhile
/// (`Screen::bind_field`). Parked, one would only hold a client's slot (and
/// its count) until the next drain.
pub fn parks_on_late_bind(id: u32) -> bool { id < TRUSTED_ID_START }
const _: () = assert!(TRUSTED_IMAGES[0] != TRUSTED_IMAGES[1]
    && TRUSTED_IMAGES[0] != TRUSTED_CURSOR && TRUSTED_IMAGES[1] != TRUSTED_CURSOR);
pub const MAX_OBJECTS: usize = 4096;
pub const MAX_ATTACHMENTS: usize = 16384;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind { Resource, Context }
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error { Invalid, Missing, Busy, Full, WrongOwner }

#[derive(Clone, Copy)]
struct Object { owner: u64, id: u32, kind: Kind, retiring: bool, serial: u64, born_in: u32 }
#[derive(Clone, Copy)]
struct Attachment { owner: u64, ctx: u32, res: u32 }

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Retirement { owner: u64, id: u32, kind: Kind, serial: u64 }
impl Retirement {
    pub fn owner(&self) -> u64 { self.owner }
}

/// An owner's links, contexts and resources a request can still retire
/// (`Objects::left_of`).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Left { pub links: Vec<(u32, u32)>, pub contexts: Vec<u32>, pub resources: Vec<u32> }
impl Left {
    pub fn len(&self) -> usize { self.links.len() + self.contexts.len() + self.resources.len() }
    pub fn is_empty(&self) -> bool { self.len() == 0 }
}

/// The start of the widest run of ids from 1 to `end` that `taken` leaves free.
/// Not one past the highest: an id near `end` would leave its successors none.
pub fn free_run(taken: &mut Vec<u32>, end: u32) -> u32 {
    taken.sort_unstable();
    let (mut from, mut best, mut len) = (1u32, 1u32, 0u32);
    for id in taken.iter().map(|&id| id.min(end)).chain([end]) {
        if id > from && id - from > len { (best, len) = (from, id - from); }
        from = from.max(id.saturating_add(1));
    }
    best
}

#[derive(Default)]
pub struct Objects {
    next_serial: u64,
    entries: Vec<Object>,
    attachments: Vec<Attachment>,
}
impl Objects {
    fn valid_id(id: u32) -> bool { id != 0 && id < TRUSTED_ID_START }
    pub fn reserve(&mut self, owner: u64, id: u32, kind: Kind) -> Result<(), Error> {
        if owner == 0 || !Self::valid_id(id) { return Err(Error::Invalid); }
        if self.entries.iter().any(|o| o.id == id && o.kind == kind) { return Err(Error::Busy); }
        if self.entries.len() == MAX_OBJECTS { return Err(Error::Full); }
        let serial = self.next_serial.checked_add(1).ok_or(Error::Full)?;
        self.next_serial = serial;
        self.entries.push(Object { owner, id, kind, retiring: false, serial, born_in: 0 });
        Ok(())
    }
    /// A host blob is minted under a context, with or without a later attach.
    pub fn reserve_in(&mut self, owner: u64, id: u32, ctx: u32) -> Result<(), Error> {
        self.reserve(owner, id, Kind::Resource)?;
        self.entries.last_mut().unwrap().born_in = ctx;
        Ok(())
    }
    /// Whether a stream on `ctx` can reach `res`. Asked of retiring objects too:
    /// the link outlives the retirement until the device has dropped it. Only a
    /// resource is ever born in a context, so `born_in` needs no kind beside it.
    pub fn holds(&self, ctx: u32, res: u32) -> bool {
        ctx != 0 && (self.attachments.iter().any(|a| a.ctx == ctx && a.res == res)
            || self.entries.iter().any(|o| o.id == res && o.born_in == ctx))
    }
    pub fn check(&self, owner: u64, id: u32, kind: Kind) -> Result<(), Error> {
        if !Self::valid_id(id) { return Err(Error::Invalid); }
        let o = self.entries.iter().find(|o| o.id == id && o.kind == kind).ok_or(Error::Missing)?;
        if o.owner != owner { return Err(Error::WrongOwner); }
        if o.retiring { return Err(Error::Busy); }
        Ok(())
    }
    pub fn attach(&mut self, owner: u64, ctx: u32, res: u32) -> Result<(), Error> {
        self.check(owner, ctx, Kind::Context)?;
        self.check(owner, res, Kind::Resource)?;
        if self.attachments.iter().any(|a| a.ctx == ctx && a.res == res) { return Err(Error::Busy); }
        if self.attachments.len() == MAX_ATTACHMENTS { return Err(Error::Full); }
        self.attachments.push(Attachment { owner, ctx, res });
        Ok(())
    }
    pub fn attached(&self, owner: u64, ctx: u32, res: u32) -> bool {
        self.check(owner, ctx, Kind::Context).is_ok()
            && self.check(owner, res, Kind::Resource).is_ok()
            && self.attachments.iter().any(|a| a.owner == owner && a.ctx == ctx && a.res == res)
    }
    /// The contexts a stream on which can reach a resource `owed` names:
    /// `holds` asked of a set of resources at once.
    pub fn holders(&self, owed: impl Fn(u32) -> bool) -> Vec<u32> {
        let mut ctxs: Vec<u32> = self.attachments.iter().filter(|a| owed(a.res)).map(|a| a.ctx)
            .chain(self.entries.iter().filter(|o| o.born_in != 0 && owed(o.id)).map(|o| o.born_in))
            .filter(|&c| c != 0)
            .collect();
        ctxs.sort_unstable();
        ctxs.dedup();
        ctxs
    }
    /// What a stream on `ctx` can reach: `holds(ctx, _)` as a set.
    pub fn held_by(&self, ctx: u32) -> Vec<u32> {
        if ctx == 0 { return Vec::new(); }
        let mut res: Vec<u32> = self.attachments.iter().filter(|a| a.ctx == ctx).map(|a| a.res)
            .chain(self.entries.iter().filter(|o| o.born_in == ctx).map(|o| o.id))
            .collect();
        res.sort_unstable();
        res.dedup();
        res
    }
    /// The contexts the ledger links `res` to, whoever owns it: an owed free is
    /// paid under any later owner, and a link it left would keep its pins.
    pub fn links(&self, res: u32) -> Vec<u32> {
        self.attachments.iter().filter(|a| a.res == res).map(|a| a.ctx).collect()
    }
    /// `detached` for a link of an owed free (`links`).
    pub fn unlinked(&mut self, ctx: u32, res: u32) -> Result<(), Error> {
        let owner = self.attachments.iter().find(|a| a.ctx == ctx && a.res == res).ok_or(Error::Missing)?.owner;
        self.detached(owner, ctx, res)
    }
    /// Call only after backend detach completion. A failed detach retains the
    /// relationship, preventing premature reuse or backing release.
    pub fn detached(&mut self, owner: u64, ctx: u32, res: u32) -> Result<(), Error> {
        let i = self.attachments.iter().position(|a| a.owner == owner && a.ctx == ctx && a.res == res)
            .ok_or(Error::Missing)?;
        self.attachments.swap_remove(i);
        Ok(())
    }
    /// A completed backend context destroy removes all of that context's
    /// attachment references, and every blob's birth in it: the device's
    /// table for the context went with it, so a context later given the same
    /// id reaches none of them. This must never run on a mere submission or
    /// timeout; callers retain both context and backing pins in those cases.
    pub fn context_destroyed(&mut self, owner: u64, ctx: u32) -> Result<(), Error> {
        let object = self.entries.iter().find(|o| o.id == ctx && o.kind == Kind::Context)
            .ok_or(Error::Missing)?;
        if object.owner != owner { return Err(Error::WrongOwner); }
        self.attachments.retain(|a| !(a.owner == owner && a.ctx == ctx));
        for o in self.entries.iter_mut().filter(|o| o.born_in == ctx) {
            o.born_in = 0;
        }
        Ok(())
    }

    /// What `owner` has here that a request can still retire
    /// (COMPOSITOR-SUPERVISION.md section 4). An entry already retiring is
    /// the device's to finish, and so is a link with a retiring end: the
    /// detach request refuses it, and its context's destroy ends it.
    pub fn left_of(&self, owner: u64) -> Left {
        let live = |kind: Kind| {
            let mut ids: Vec<u32> = self.entries.iter()
                .filter(|o| o.owner == owner && o.kind == kind && !o.retiring).map(|o| o.id).collect();
            ids.sort_unstable();
            ids
        };
        let (contexts, resources) = (live(Kind::Context), live(Kind::Resource));
        let links = self.attachments.iter()
            .filter(|a| a.owner == owner && contexts.binary_search(&a.ctx).is_ok()
                && resources.binary_search(&a.res).is_ok())
            .map(|a| (a.ctx, a.res)).collect();
        Left { links, contexts, resources }
    }
    /// Everyone with an entry here, each once.
    pub fn owners(&self) -> Vec<u64> {
        let mut owners: Vec<u64> = self.entries.iter().map(|o| o.owner).collect();
        owners.sort_unstable();
        owners.dedup();
        owners
    }
    /// Where the next compositor starts its ids of `kind` (`free_run`), 0 with no
    /// entry of that kind. After a retire what is here was set aside (vote M108),
    /// and an id from there on is one nothing here has.
    pub fn free_from(&self, kind: Kind) -> u32 {
        let mut ids: Vec<u32> = self.entries.iter().filter(|o| o.kind == kind).map(|o| o.id).collect();
        if ids.is_empty() { 0 } else { free_run(&mut ids, TRUSTED_ID_START) }
    }
    /// `owner`'s entries, retiring or not, and links.
    pub fn count_of(&self, owner: u64) -> usize {
        self.entries.iter().filter(|o| o.owner == owner).count()
            + self.attachments.iter().filter(|a| a.owner == owner).count()
    }

    /// Stop admission before starting device retirement. Pins and the ID remain
    /// reserved on failure; dropping a client connection cannot release DMA early.
    pub fn retire(&mut self, owner: u64, id: u32, kind: Kind) -> Result<Retirement, Error> {
        self.check(owner, id, kind)?;
        let object = self.entries.iter_mut().find(|o| o.id == id && o.kind == kind).unwrap();
        object.retiring = true;
        Ok(Retirement { owner, id, kind, serial: object.serial })
    }
    /// Undo a retirement whose device command may be issued again: one that
    /// left nothing behind (refused before staging, or by the device), or a
    /// context destroy a stall met, which is harmless to repeat. The object
    /// lives on and may be retired again; a stale ticket undoes nothing.
    pub fn unretire(&mut self, ticket: Retirement) -> Result<(), Error> {
        let Retirement { owner, id, kind, serial } = ticket;
        let o = self.entries.iter_mut().find(|o| o.id == id && o.kind == kind).ok_or(Error::Missing)?;
        if o.owner != owner { return Err(Error::WrongOwner); }
        if o.serial != serial { return Err(Error::Missing); }
        if !o.retiring { return Err(Error::Busy); }
        o.retiring = false;
        Ok(())
    }
    /// Invoked only after the backend proves retirement (including scanout and
    /// fence references) and has detached all context links. Repeated/stale retire
    /// completions are errors, never permissions to free another object's backing.
    pub fn retired(&mut self, ticket: Retirement) -> Result<(), Error> {
        let Retirement { owner, id, kind, serial } = ticket;
        let i = self.entries.iter().position(|o| o.id == id && o.kind == kind).ok_or(Error::Missing)?;
        if self.entries[i].owner != owner { return Err(Error::WrongOwner); }
        if self.entries[i].serial != serial { return Err(Error::Missing); }
        if !self.entries[i].retiring { return Err(Error::Busy); }
        if self.attachments.iter().any(|a| match kind { Kind::Resource => a.res == id, Kind::Context => a.ctx == id }) {
            return Err(Error::Busy);
        }
        self.entries.swap_remove(i);
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn a_late_bind_parks_a_clients_id_and_never_the_services_own() {
        for id in [1, 2, TRUSTED_ID_START - 1] { assert!(parks_on_late_bind(id), "{:#x}", id); }
        for id in [TRUSTED_ID_START, TRUSTED_IMAGES[0], TRUSTED_IMAGES[1], TRUSTED_CURSOR, u32::MAX] {
            assert!(!parks_on_late_bind(id), "{:#x}", id);
        }
    }
    #[test]
    fn a_retirement_that_left_nothing_is_undone_and_only_by_its_own_ticket() {
        let mut o = Objects::default();
        o.reserve(1, 3, Kind::Context).unwrap();
        let ticket = o.retire(1, 3, Kind::Context).unwrap();
        assert_eq!(o.check(1, 3, Kind::Context), Err(Error::Busy), "retiring: no admission");
        o.unretire(ticket).unwrap();
        o.check(1, 3, Kind::Context).unwrap();
        assert_eq!(o.unretire(ticket), Err(Error::Busy), "not retiring any more");
        let again = o.retire(1, 3, Kind::Context).unwrap();
        o.retired(again).unwrap();
        o.reserve(1, 3, Kind::Context).unwrap();
        let fresh = o.retire(1, 3, Kind::Context).unwrap();
        assert_eq!(o.unretire(ticket), Err(Error::Missing), "a stale ticket names an older object");
        o.unretire(fresh).unwrap();
    }
    #[test]
    fn trusted_ids_and_other_owners_never_enter_normal_contexts() {
        let mut o = Objects::default();
        o.reserve(10, 1, Kind::Context).unwrap();
        o.reserve(10, 2, Kind::Resource).unwrap();
        o.reserve(11, 3, Kind::Resource).unwrap();
        for id in [0, TRUSTED_ID_START, u32::MAX] {
            assert_eq!(o.reserve(10, id, Kind::Resource), Err(Error::Invalid));
            assert_eq!(o.attach(10, 1, id), Err(Error::Invalid));
        }
        assert_eq!(o.attach(10, 1, 3), Err(Error::WrongOwner));
        assert_eq!(o.attach(11, 1, 3), Err(Error::WrongOwner));
        o.attach(10, 1, 2).unwrap();
        assert!(o.attached(10, 1, 2));
        assert!(!o.attached(11, 1, 2));
    }
    #[test]
    fn failed_retirement_keeps_id_and_attachment_reserved() {
        let mut o = Objects::default();
        o.reserve(1, 1, Kind::Context).unwrap();
        o.reserve(1, 2, Kind::Resource).unwrap();
        o.attach(1, 1, 2).unwrap();
        let ticket = o.retire(1, 2, Kind::Resource).unwrap();
        assert_eq!(o.check(1, 2, Kind::Resource), Err(Error::Busy));
        assert_eq!(o.reserve(2, 2, Kind::Resource), Err(Error::Busy));
        assert_eq!(o.retired(ticket), Err(Error::Busy));
        assert_eq!(o.detached(2, 1, 2), Err(Error::Missing));
        o.detached(1, 1, 2).unwrap();
        o.retired(ticket).unwrap();
        assert_eq!(o.retired(ticket), Err(Error::Missing));
        o.reserve(2, 2, Kind::Resource).unwrap();
        assert_eq!(o.retired(ticket), Err(Error::WrongOwner));
        let next = o.retire(2, 2, Kind::Resource).unwrap();
        o.retired(next).unwrap();
        o.reserve(1, 2, Kind::Resource).unwrap();
        let current = o.retire(1, 2, Kind::Resource).unwrap();
        assert_eq!(o.retired(ticket), Err(Error::Missing));
        o.retired(current).unwrap();
    }
    #[test]
    fn a_context_holds_what_is_attached_to_it_until_the_device_detaches_it() {
        let mut o = Objects::default();
        o.reserve(1, 3, Kind::Context).unwrap();
        o.reserve(1, 4, Kind::Context).unwrap();
        o.reserve(1, 7, Kind::Resource).unwrap();
        assert!(!o.holds(3, 7), "not attached yet");
        o.attach(1, 3, 7).unwrap();
        assert!(o.holds(3, 7));
        assert!(!o.holds(4, 7), "another context");
        let ticket = o.retire(1, 7, Kind::Resource).unwrap();
        assert!(o.holds(3, 7), "retiring a resource does not end the link");
        assert_eq!(o.retired(ticket), Err(Error::Busy));
        o.detached(1, 3, 7).unwrap();
        assert!(!o.holds(3, 7));
    }
    #[test]
    fn a_context_holds_its_attachments_until_its_destroy_completes() {
        let mut o = Objects::default();
        o.reserve(1, 3, Kind::Context).unwrap();
        o.reserve(1, 7, Kind::Resource).unwrap();
        o.attach(1, 3, 7).unwrap();
        o.retire(1, 3, Kind::Context).unwrap();
        assert!(o.holds(3, 7), "a destroy not yet answered proves nothing");
        o.context_destroyed(1, 3).unwrap();
        assert!(!o.holds(3, 7));
    }
    #[test]
    fn a_blob_is_held_by_the_context_it_was_minted_under_with_no_attach() {
        let mut o = Objects::default();
        o.reserve(1, 3, Kind::Context).unwrap();
        o.reserve_in(1, 7, 3).unwrap();
        assert!(o.holds(3, 7));
        assert!(!o.holds(4, 7));
        o.retire(1, 7, Kind::Resource).unwrap();
        assert!(o.holds(3, 7), "still, while it retires");
        assert_eq!(o.reserve_in(1, 7, 3), Err(Error::Busy));
    }
    #[test]
    fn a_blob_born_in_a_destroyed_context_is_held_by_no_context_given_its_id() {
        let mut o = Objects::default();
        o.reserve(1, 3, Kind::Context).unwrap();
        o.reserve_in(1, 7, 3).unwrap();
        o.retire(1, 7, Kind::Resource).unwrap();
        let ticket = o.retire(1, 3, Kind::Context).unwrap();
        assert!(o.holds(3, 7), "a destroy not yet answered proves nothing");
        o.context_destroyed(1, 3).unwrap();
        o.retired(ticket).unwrap();
        o.reserve(1, 3, Kind::Context).unwrap();
        assert!(!o.holds(3, 7), "the new context 3 never had 7");
        assert!(o.holders(|r| r == 7).is_empty());
        assert!(o.held_by(3).is_empty());
    }
    #[test]
    fn what_is_set_aside_keeps_its_id_from_the_next_compositor() {
        let mut o = Objects::default();
        assert_eq!((o.free_from(Kind::Resource), o.free_from(Kind::Context)), (0, 0), "nothing was left");
        o.reserve(1, 70, Kind::Resource).unwrap();
        o.reserve(1, 65, Kind::Resource).unwrap();
        o.reserve(1, 3, Kind::Context).unwrap();
        let ticket = o.retire(1, 70, Kind::Resource).unwrap();
        assert_eq!((o.free_from(Kind::Resource), o.free_from(Kind::Context)), (71, 4));
        // Its successor can neither take the id nor name the object.
        assert_eq!(o.reserve(2, 70, Kind::Resource), Err(Error::Busy));
        assert_eq!(o.check(2, 65, Kind::Resource), Err(Error::WrongOwner));
        assert_eq!(o.count_of(2), 0, "and answers for none of it at its own death");
        o.reserve(2, 71, Kind::Resource).unwrap();
        // The device finishes a leftover under any later owner, and its id is free.
        o.retired(ticket).unwrap();
        assert_eq!(o.reserve(2, 70, Kind::Resource), Ok(()));
    }
    #[test]
    fn the_free_run_is_the_widest_one_and_not_only_what_follows_the_highest_id() {
        let run = |ids: &[u32], end| free_run(&mut Vec::from(ids), end);
        assert_eq!(run(&[], 100), 1);
        assert_eq!(run(&[70, 65, 70], 1000), 71, "in any order, one twice");
        assert_eq!(run(&[1, 2, 3], 1000), 4);
        assert_eq!(run(&[99], 100), 1, "nothing follows the last id");
        assert_eq!(run(&[40, 99], 100), 41);
        assert_eq!(run(&[5, u32::MAX], 100), 6, "an id past the end bounds nothing below it");
        assert_eq!(run(&[TRUSTED_ID_START - 1], TRUSTED_ID_START), 1);
    }
    #[test]
    fn a_leftovers_owed_free_is_unlinked_under_a_later_owner() {
        let mut o = Objects::default();
        o.reserve(1, 3, Kind::Context).unwrap();
        o.reserve(1, 70, Kind::Resource).unwrap();
        o.attach(1, 3, 70).unwrap();
        let ticket = o.retire(1, 70, Kind::Resource).unwrap();
        // Owner 2 is here when the device can take the free.
        assert_eq!(o.links(70), [3]);
        assert_eq!(o.detached(2, 3, 70), Err(Error::Missing), "a request of its own names no link of owner 1's");
        o.unlinked(3, 70).unwrap();
        assert_eq!(o.unlinked(3, 70), Err(Error::Missing));
        o.retired(ticket).unwrap();
        assert_eq!(o.check(1, 70, Kind::Resource), Err(Error::Missing), "its pins can go");
    }
    #[test]
    fn no_chain_with_no_context_holds_anything() {
        let mut o = Objects::default();
        o.reserve(1, 7, Kind::Resource).unwrap();
        assert!(!o.holds(0, 7), "a plain resource's unset birth context is not context 0");
    }
    #[test]
    fn a_context_id_and_a_resource_id_with_the_same_number_are_not_confused() {
        let mut o = Objects::default();
        o.reserve(1, 7, Kind::Context).unwrap();
        o.reserve(1, 3, Kind::Context).unwrap();
        assert!(!o.holds(3, 7), "7 here is a context");
        o.reserve_in(1, 7, 3).unwrap();
        assert!(o.holds(3, 7));
    }
    #[test]
    fn the_holders_of_a_set_are_the_contexts_that_hold_one_of_it() {
        let mut o = Objects::default();
        for ctx in [3, 4, 5] { o.reserve(1, ctx, Kind::Context).unwrap(); }
        o.reserve(1, 10, Kind::Resource).unwrap();
        o.reserve(1, 11, Kind::Resource).unwrap();
        o.reserve_in(1, 12, 5).unwrap();
        o.attach(1, 3, 10).unwrap();
        o.attach(1, 4, 11).unwrap();
        o.attach(1, 4, 10).unwrap();
        let owed = |r: u32| r == 10 || r == 12;
        let want: Vec<u32> = (0..8).filter(|&c| [10, 12].iter().any(|&r| o.holds(c, r))).collect();
        assert_eq!(want, [3, 4, 5]);
        assert_eq!(o.holders(owed), want);
        assert_eq!(o.holders(|r| r == 11), [4]);
        for ctx in 0..8 {
            let want: Vec<u32> = (0..16).filter(|&r| o.holds(ctx, r)).collect();
            assert_eq!(o.held_by(ctx), want, "ctx {ctx}");
        }
        assert_eq!(o.held_by(4), [10, 11]);
        assert!(o.holders(|r| r == 3).is_empty(), "3 is a context, held by none");
        let ticket = o.retire(1, 12, Kind::Resource).unwrap();
        assert_eq!(o.holders(owed), want, "a retiring resource is held until it retires");
        o.retired(ticket).unwrap();
        assert_eq!(o.holders(owed), [3, 4]);
    }
    #[test]
    fn object_budget_is_global_and_zero_owner_is_invalid() {
        let mut o = Objects::default();
        assert_eq!(o.reserve(0, 1, Kind::Context), Err(Error::Invalid));
        for id in 1..=MAX_OBJECTS as u32 { o.reserve(1, id, Kind::Resource).unwrap(); }
        assert_eq!(o.reserve(2, 1, Kind::Context), Err(Error::Full));
    }
    #[test]
    fn what_is_left_of_an_owner_is_its_live_links_contexts_and_resources() {
        let mut o = Objects::default();
        o.reserve(1, 3, Kind::Context).unwrap();
        o.reserve(1, 4, Kind::Context).unwrap();
        for res in [7, 8, 9] { o.reserve(1, res, Kind::Resource).unwrap(); }
        o.reserve_in(1, 10, 4).unwrap();
        o.reserve(2, 5, Kind::Context).unwrap();
        o.reserve(2, 11, Kind::Resource).unwrap();
        o.attach(1, 3, 7).unwrap();
        o.attach(1, 3, 8).unwrap();
        o.attach(1, 4, 9).unwrap();
        o.attach(2, 5, 11).unwrap();
        // A retiring resource is the device's to finish, and so is its link.
        o.retire(1, 8, Kind::Resource).unwrap();
        let left = o.left_of(1);
        let mut links = left.links.clone();
        links.sort_unstable();
        assert_eq!(links, [(3, 7), (4, 9)]);
        assert_eq!(left.contexts, [3, 4]);
        assert_eq!(left.resources, [7, 9, 10]);
        assert_eq!(left.len(), 7);
        let other = o.left_of(2);
        assert_eq!((other.links, other.contexts, other.resources), (Vec::from([(5, 11)]), Vec::from([5]), Vec::from([11])));
        assert!(o.left_of(3).is_empty());
        assert_eq!(o.count_of(1), 6 + 3, "entries, the retiring one too, and links");
    }
    #[test]
    fn an_owner_is_held_until_its_last_retirement_and_link_are_gone() {
        let mut o = Objects::default();
        assert!(o.count_of(1) == 0);
        o.reserve(1, 3, Kind::Context).unwrap();
        o.reserve(1, 7, Kind::Resource).unwrap();
        o.attach(1, 3, 7).unwrap();
        o.reserve(2, 9, Kind::Resource).unwrap();
        let res = o.retire(1, 7, Kind::Resource).unwrap();
        let ctx = o.retire(1, 3, Kind::Context).unwrap();
        assert!(o.left_of(1).is_empty(), "nothing a request can retire");
        assert!(o.count_of(1) > 0, "but its retirements are out");
        assert_eq!(o.retired(res), Err(Error::Busy), "the link holds the resource");
        o.context_destroyed(1, 3).unwrap();
        o.retired(ctx).unwrap();
        assert!(o.count_of(1) > 0, "the resource still retires");
        o.retired(res).unwrap();
        assert!(o.count_of(1) == 0);
        assert_eq!(o.count_of(1), 0);
        assert!(o.count_of(2) > 0, "another owner's entry is its own");
        // The ids are the next owner's to reserve.
        o.reserve(3, 7, Kind::Resource).unwrap();
        o.reserve(3, 3, Kind::Context).unwrap();
    }
}
