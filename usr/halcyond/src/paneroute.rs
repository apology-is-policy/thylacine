// paneroute -- the PURE routing core for the per-pane inline-media channel
// (I-47, HALCYON.md 14.7.2, the session-path slice). The session compositor
// posts ONE per-user 9P service (`/srv/halcyon-<user>`) and distinguishes the
// user's panes by a per-pane ROUTING TOKEN carried as a PATH COMPONENT: a
// place-request reaches tile T by walking `<hex(token_of_T)>/place`. This
// module holds only the pure, host-testable parts of that scheme -- the 32-hex
// token codec and the namespace walk -- so the untrusted-name decisions have a
// home the host suite exercises, exactly as `inlineaccum` does for the payload.
// The syscall shell (the 9P server, the routes map, the compositor wiring) is
// `paneplace.rs` (bin) + `session.rs`.
//
// FORMAT-FUZZ SURFACE (audit:hard, I-47). Every byte here is an untrusted 9P
// walk name: `parse_hex32` accepts ONLY the canonical form this module's own
// `hex32` emits (exactly 32 lowercase hex digits), so a token has ONE wire
// spelling and cannot be aliased (mixed case / short / long / non-hex all
// refuse). `walk_child` never resolves a token the caller's `live` predicate
// rejects, so a walk to an unknown or dead pane fails closed (E_NOENT at the
// server) rather than binding a fid to a phantom tile.

#![allow(clippy::manual_range_contains)]

/// A resolved node in the per-user service's namespace. The root dir, a
/// per-pane token directory `<hex>`, or a file under one: the write-only `place`
/// or `interaction`. The token (u128) is the pane's routing key; the server maps
/// it to a live tile leaf via its routes table (the `live` predicate below is that
/// table's membership test). `own` stands beside the tokens and names no pane: a
/// program that draws its own tile finds its `interaction` there.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Node {
    Root,
    Dir(u128),
    Place(u128),
    Interaction(u128),
    Own,
    OwnInteraction,
}
impl Node {
    pub fn is_interaction(self) -> bool {
        matches!(self, Node::Interaction(_) | Node::OwnInteraction)
    }
}
/// The directory name that no token can have.
pub const OWN: &[u8] = b"own";

/// UI-allocated lifetime of a pane route. A token locates; it is not authority.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Route {
    pub token: u128,
    pub leaf: u32,
    pub incarnation: u64,
}
/// What an interaction connection came in by, for as long as it lives. `Own` is no
/// claim: the compositor decides whether the peer has a tile.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Door {
    Pane(Route),
    Own,
}
/// Durable desired state, copied across the UI/service mailbox. An incarnation
/// changes even if remove/recreate is coalesced into a single observed snapshot.
/// No queue capacity is needed to remove a route, and allocation never wraps.
#[derive(Clone, Copy)]
pub struct Routes {
    slots: [Option<Route>; 32],
    next: u64,
}
const _: () = assert!(core::mem::size_of::<Routes>() <= 2048);
impl Routes {
    pub fn empty() -> Self {
        Self { slots: [None; 32], next: 1 }
    }
    pub fn get(&self, token: &u128) -> Option<&Route> {
        self.slots.iter().flatten().find(|r| r.token == *token)
    }
    pub fn leaf(&self, leaf: u32) -> Option<Route> {
        self.slots.iter().flatten().find(|r| r.leaf == leaf).copied()
    }
    pub fn contains_key(&self, token: &u128) -> bool {
        self.get(token).is_some()
    }
    pub fn current(&self, route: Route) -> bool {
        self.get(&route.token) == Some(&route)
    }
    pub fn door_current(&self, door: Door) -> bool {
        match door {
            Door::Pane(route) => self.current(route),
            Door::Own => true,
        }
    }
    pub fn insert(&mut self, token: u128, leaf: u32) -> bool {
        if leaf == 0 { return false; }
        if let Some(old) = self.get(&token) { return old.leaf == leaf; }
        if self.slots.iter().flatten().any(|r| r.leaf == leaf) { return false; }
        let Some(next) = self.next.checked_add(1) else { return false; };
        let Some(slot) = self.slots.iter_mut().find(|s| s.is_none()) else { return false; };
        *slot = Some(Route { token, leaf, incarnation: self.next });
        self.next = next;
        true
    }
    pub fn remove_leaf(&mut self, leaf: u32) {
        for slot in &mut self.slots {
            if slot.is_some_and(|r| r.leaf == leaf) { *slot = None; }
        }
    }
    /// The same tokens on the panes a rebuilt layout gave their tiles (vote
    /// M100): `moved` maps each old leaf to its new one. Every kept route
    /// takes a new incarnation, so nothing pinned to the old compositor's
    /// panes resolves; an unmapped route is dropped. None if two routes would
    /// share a pane or the incarnations run out.
    pub fn rekeyed(&self, moved: &[(u32, u32)]) -> Option<Self> {
        let mut out = Self { slots: [None; 32], next: self.next };
        for r in self.slots.iter().flatten() {
            let Some(&(_, leaf)) = moved.iter().find(|(old, _)| *old == r.leaf) else {
                continue;
            };
            if !out.insert(r.token, leaf) {
                return None;
            }
        }
        Some(out)
    }
    /// The route of one tile that found its pane after the others: `old` is
    /// the key it waited under. Its token stays, under a new incarnation, and
    /// no other route changes. None if `new` has a route already or the
    /// incarnations run out.
    pub fn rehomed(&self, old: u32, new: u32) -> Option<Self> {
        let mut out = *self;
        if let Some(r) = self.leaf(old) {
            out.remove_leaf(old);
            if !out.insert(r.token, new) {
                return None;
            }
        }
        Some(out)
    }
    /// Retire old owners before acting on the replacement desired snapshot.
    pub fn retired_since(&self, old: &Self, mut retire: impl FnMut(Route)) {
        for &r in old.slots.iter().flatten() {
            if !self.current(r) { retire(r); }
        }
    }
    /// A root fid is unpinned. Every descendant must name its exact live route.
    pub fn fid_current(&self, node: Node, route: Option<Route>) -> bool {
        match (node, route) {
            (Node::Root | Node::Own | Node::OwnInteraction, None) => true,
            (Node::Dir(token) | Node::Place(token) | Node::Interaction(token), Some(r)) =>
                token == r.token && self.current(r),
            _ => false,
        }
    }
    /// Resolve one step without allowing a stale fid to escape through '..',
    /// clone itself, or reattach to a new lifetime bearing the same name.
    pub fn walk(&self, node: Node, route: Option<Route>, name: &[u8])
        -> Option<(Node, Option<Route>)>
    {
        if !self.fid_current(node, route) { return None; }
        let next = walk_child(node, name, |t| self.contains_key(&t))?;
        let pin = match next {
            Node::Root | Node::Own | Node::OwnInteraction => None,
            Node::Dir(t) | Node::Place(t) | Node::Interaction(t) => Some(*self.get(&t)?),
        };
        Some((next, pin))
    }
}

/// The 32-byte canonical wire spelling of a token: 32 lowercase hex digits,
/// most-significant nibble first. The sole form `parse_hex32` accepts, so
/// encode/decode round-trip and a token has no alias.
pub fn hex32(token: u128) -> [u8; 32] {
    const D: &[u8; 16] = b"0123456789abcdef";
    let mut out = [0u8; 32];
    let mut i = 0;
    while i < 32 {
        // nibble 0 is the most significant (bits 124..128), nibble 31 the least.
        let shift = (31 - i) * 4;
        let nib = ((token >> shift) & 0xf) as usize;
        out[i] = D[nib];
        i += 1;
    }
    out
}

/// Decode a token from a 9P walk name. `Some` iff `name` is EXACTLY 32 bytes,
/// each a lowercase hex digit -- the canonical form `hex32` emits. Any
/// deviation (length, case, non-hex byte) returns `None`, so the token has a
/// single spelling and a hostile name cannot alias a live pane.
pub fn parse_hex32(name: &[u8]) -> Option<u128> {
    if name.len() != 32 {
        return None;
    }
    let mut v: u128 = 0;
    for &b in name {
        let nib = match b {
            b'0'..=b'9' => (b - b'0') as u128,
            b'a'..=b'f' => (b - b'a' + 10) as u128,
            _ => return None,
        };
        v = (v << 4) | nib;
    }
    Some(v)
}

/// Resolve one walk step. `live(token)` reports whether the token names a pane
/// the server currently routes to (its routes table); an unknown token from
/// the root refuses (fail-closed), so a fid can never bind to a phantom pane.
/// `.` stays; `..` climbs Place -> Dir -> Root (Root is its own parent). A
/// token dir has the children `place` and `interaction`, `own` only the latter.
pub fn walk_child(cur: Node, name: &[u8], live: impl Fn(u128) -> bool) -> Option<Node> {
    if name == b"." {
        return Some(cur);
    }
    if name == b".." {
        return Some(match cur {
            Node::Root => Node::Root,
            Node::Dir(_) | Node::Own => Node::Root,
            Node::OwnInteraction => Node::Own,
            Node::Place(t) | Node::Interaction(t) => Node::Dir(t),
        });
    }
    match cur {
        Node::Root if name == OWN => Some(Node::Own),
        Node::Own if name == b"interaction" => Some(Node::OwnInteraction),
        Node::Root => {
            let t = parse_hex32(name)?;
            if live(t) {
                Some(Node::Dir(t))
            } else {
                None
            }
        }
        Node::Dir(t) if name == b"place" => Some(Node::Place(t)),
        Node::Dir(t) if name == b"interaction" => Some(Node::Interaction(t)),
        _ => None,
    }
}

/// A diagnostic a client can repeat at will -- a connect, a walk to an unrouted
/// token, an upload placed, refused, or orphaned by its pane closing -- is
/// written on its 1st, 2nd, 4th, 8th... occurrence with the count, so a flood
/// costs the console a logarithm of itself rather than a line per attempt.
#[derive(Default)]
pub struct Quiet(u64);

impl Quiet {
    pub fn next(&mut self) -> Option<u64> {
        self.0 = self.0.saturating_add(1);
        self.0.is_power_of_two().then_some(self.0)
    }
}

/// The per-user service's leaf name for a token: `<hex(token)>/place`, the tail
/// a pane's program opens (prefixed by the service root in `/env/HALCYON_PLACE`).
/// Pure, so the compositor's address construction is host-checkable against the
/// server's own walk.
#[cfg(test)]
pub fn place_tail(token: u128) -> alloc::string::String {
    use alloc::string::String;
    let mut s = String::with_capacity(32 + 6);
    for &b in hex32(token).iter() {
        s.push(b as char);
    }
    s.push_str("/place");
    s
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn live_route_cannot_be_retargeted() {
        let mut r = Routes::empty();
        assert!(r.insert(10, 7));
        let pin = *r.get(&10).unwrap();
        assert!(r.insert(10, 7));
        assert!(r.current(pin));
        assert!(!r.insert(10, 8));
        assert!(!r.insert(11, 7));
        assert!(!r.insert(12, 0));
        assert!(r.current(pin));
    }
    #[test]
    fn coalesced_replacement_retires_even_identical_names() {
        let mut r = Routes::empty();
        assert!(r.insert(10, 7));
        let old = r;
        let pin = *r.get(&10).unwrap();
        r.remove_leaf(7);
        assert!(r.insert(10, 7));
        assert!(!r.current(pin));
        assert!(r.get(&10).unwrap().incarnation > pin.incarnation);
        let mut retired = alloc::vec::Vec::new();
        r.retired_since(&old, |r| retired.push(r));
        assert_eq!(retired, [pin]);
        r.retired_since(&r, |_| panic!("unchanged route retired"));
    }
    #[test]
    fn a_tile_that_found_its_pane_late_takes_its_route_along_and_no_other() {
        let mut r = Routes::empty();
        assert!(r.insert(10, 7) && r.insert(11, 1 << 31));
        let (kept, waited) = (*r.get(&10).unwrap(), *r.get(&11).unwrap());
        let to = r.rehomed(1 << 31, 9).unwrap();
        assert!(to.current(kept), "another tile's route is untouched");
        assert!(!to.current(waited), "nothing pinned to the wait resolves");
        assert_eq!(to.get(&11).unwrap().leaf, 9);
        assert!(r.rehomed(1 << 31, 7).is_none(), "a pane has one route");
        assert!(r.rehomed(5, 9).unwrap().current(waited), "a tile with no route moves none");
    }
    #[test]
    fn full_table_and_exhaustion_still_allow_removal() {
        let mut r = Routes::empty();
        for i in 1..=32 { assert!(r.insert(i, i as u32)); }
        assert!(!r.insert(33, 33));
        r.remove_leaf(7);
        assert!(r.insert(33, 7));
        r.next = u64::MAX;
        r.remove_leaf(7);
        assert!(!r.insert(34, 7));
        assert!(!r.contains_key(&33));
        assert!(r.insert(1, 1)); // idempotence consumes no new generation
        r.remove_leaf(1);
        assert!(!r.contains_key(&1));
    }
    #[test]
    fn stale_fids_cannot_walk_clone_or_escape() {
        let mut r = Routes::empty();
        assert!(r.insert(10, 7));
        let (dir, pin) = r.walk(Node::Root, None, &hex32(10)).unwrap();
        let (file, pin) = r.walk(dir, pin, b"place").unwrap();
        assert!(r.fid_current(file, pin));
        assert!(!r.fid_current(Node::Place(11), pin));
        assert!(!r.fid_current(Node::Root, pin));
        assert!(!r.fid_current(file, None));
        r.remove_leaf(7); assert!(r.insert(10, 7));
        for node in [dir, file] {
            assert!(!r.fid_current(node, pin));
            for name in [b".".as_slice(), b"..", b"place"] {
                assert_eq!(r.walk(node, pin, name), None);
            }
        }
        let (_, fresh) = r.walk(Node::Root, None, &hex32(10)).unwrap();
        assert_ne!(fresh, pin);
        assert!(r.fid_current(dir, fresh));
        assert_eq!(r.walk(dir, fresh, b".."), Some((Node::Root, None)));
    }

    #[test]
    fn hex32_round_trips() {
        for t in [0u128, 1, 0xdead_beef, u128::MAX, 0x0123_4567_89ab_cdef_fedc_ba98_7654_3210] {
            let e = hex32(t);
            assert_eq!(e.len(), 32);
            assert!(e.iter().all(|&b| b.is_ascii_lowercase() || b.is_ascii_digit()));
            assert_eq!(parse_hex32(&e), Some(t), "round trip {:x}", t);
        }
        // The most significant nibble is first (big-endian spelling).
        assert_eq!(&hex32(1), b"00000000000000000000000000000001");
        assert_eq!(&hex32(u128::MAX), b"ffffffffffffffffffffffffffffffff");
    }

    #[test]
    fn parse_hex32_is_canonical_only() {
        assert_eq!(parse_hex32(b""), None, "empty");
        assert_eq!(parse_hex32(b"0"), None, "short");
        assert_eq!(parse_hex32(&[b'0'; 31]), None, "31 digits");
        assert_eq!(parse_hex32(&[b'0'; 33]), None, "33 digits");
        // uppercase is NOT canonical -- one spelling only, no alias.
        assert_eq!(parse_hex32(b"0000000000000000000000000000000A"), None, "uppercase");
        // a non-hex byte anywhere refuses.
        let mut b = hex32(0x1234);
        b[15] = b'g';
        assert_eq!(parse_hex32(&b), None, "non-hex byte");
        b[15] = b' ';
        assert_eq!(parse_hex32(&b), None, "space");
    }

    #[test]
    fn walk_resolves_only_live_tokens() {
        let live_set = [0xaau128, 0xbb];
        let live = |t: u128| live_set.contains(&t);
        let tok = hex32(0xaa);
        let dead = hex32(0xcc);

        // root -> live token dir -> place
        assert_eq!(walk_child(Node::Root, &tok, live), Some(Node::Dir(0xaa)));
        assert_eq!(walk_child(Node::Dir(0xaa), b"place", live), Some(Node::Place(0xaa)));
        // root -> dead token: refused (fail-closed), never a phantom Dir.
        assert_eq!(walk_child(Node::Root, &dead, live), None);
        // a place file has no children; a token dir has ONLY `place`.
        assert_eq!(walk_child(Node::Place(0xaa), b"place", live), None);
        assert_eq!(walk_child(Node::Dir(0xaa), b"other", live), None);
        // a malformed name at root refuses before the liveness test even runs.
        assert_eq!(walk_child(Node::Root, b"notatoken", live), None);
    }

    #[test]
    fn own_is_beside_the_tokens_and_pins_no_pane() {
        assert_eq!(parse_hex32(OWN), None, "no token can be spelled like it");
        let mut r = Routes::empty();
        assert!(r.insert(10, 7));
        let own = r.walk(Node::Root, None, b"own").unwrap();
        assert_eq!(own, (Node::Own, None));
        let file = r.walk(own.0, own.1, b"interaction").unwrap();
        assert_eq!(file, (Node::OwnInteraction, None));
        assert!(file.0.is_interaction() && !own.0.is_interaction());
        for (node, name, want) in [
            (Node::Own, b"place".as_slice(), None),
            (Node::Own, b"own", None),
            (Node::OwnInteraction, b"interaction", None),
            (Node::Dir(10), b"own", None),
            (Node::Own, b".", Some(Node::Own)),
            (Node::Own, b"..", Some(Node::Root)),
            (Node::OwnInteraction, b"..", Some(Node::Own)),
        ] {
            assert_eq!(walk_child(node, name, |_| true), want, "{node:?}");
        }
        let pane = *r.get(&10).unwrap();
        assert!(!r.fid_current(Node::OwnInteraction, Some(pane)));
        assert!(r.door_current(Door::Pane(pane)) && r.door_current(Door::Own));
        r.remove_leaf(7);
        assert!(!r.door_current(Door::Pane(pane)) && r.door_current(Door::Own));
        assert!(r.fid_current(file.0, file.1), "no pane's end takes it");
    }

    #[test]
    fn walk_dot_and_dotdot() {
        let live = |_| true;
        assert_eq!(walk_child(Node::Dir(7), b".", live), Some(Node::Dir(7)));
        assert_eq!(walk_child(Node::Place(7), b"..", live), Some(Node::Dir(7)));
        assert_eq!(walk_child(Node::Dir(7), b"..", live), Some(Node::Root));
        assert_eq!(walk_child(Node::Root, b"..", live), Some(Node::Root));
    }

    #[test]
    fn place_tail_matches_the_walk() {
        let t = 0xdead_beef_u128;
        let tail = place_tail(t);
        assert_eq!(tail, "000000000000000000000000deadbeef/place");
        // and the tail's first component parses back to the token.
        let comp = tail.split('/').next().unwrap();
        assert_eq!(parse_hex32(comp.as_bytes()), Some(t));
    }

    #[test]
    fn a_rekey_keeps_each_token_on_its_new_pane_with_a_new_lifetime() {
        let mut r = Routes::empty();
        assert!(r.insert(1, 3));
        assert!(r.insert(2, 5));
        assert!(r.insert(9, 7));
        let (old3, old5) = (r.leaf(3).unwrap(), r.leaf(5).unwrap());
        // The two compositors' ids overlap: 3 and 5 trade places, 7 is gone.
        let to = r.rekeyed(&[(3, 5), (5, 3)]).unwrap();
        let a = *to.get(&1).unwrap();
        assert_eq!(a.leaf, 5);
        assert!(a.incarnation > old3.incarnation.max(old5.incarnation));
        assert_eq!(to.get(&2).unwrap().leaf, 3);
        assert!(!to.contains_key(&9));
        assert!(!to.current(old3) && !to.current(old5), "a fid pinned to an old pane stays stale");
        let (dir, pin) = to.walk(Node::Root, None, &hex32(1)).unwrap();
        assert_eq!(pin, Some(a));
        assert!(to.fid_current(dir, pin));
        assert!(r.rekeyed(&[(3, 4), (5, 4)]).is_none(), "two routes on one pane");
    }
    /// A thousand refusals write ten lines (the 1st, 2nd, 4th ... 512th), each
    /// with its count; the first always writes, so a lone refusal is still seen.
    #[test]
    fn a_repeated_diagnostic_is_written_at_powers_of_two() {
        let mut q = Quiet::default();
        let said: alloc::vec::Vec<u64> = (0..1000).filter_map(|_| q.next()).collect();
        assert_eq!(said, [1, 2, 4, 8, 16, 32, 64, 128, 256, 512]);
    }
}
