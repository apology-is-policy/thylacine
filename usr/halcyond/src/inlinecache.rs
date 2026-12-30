//! Bounded, per-tile rasters referenced by standalone Beacon objects.
//! The text stream owns ordering; this cache supplies pixels, never positions.
use alloc::collections::{BTreeMap, VecDeque};
use alloc::vec::Vec;
use crate::transcript::{Block, Item};

pub struct Raster { pub w: u32, pub h: u32, pub argb: Vec<u32> }
pub struct InlineCache {
    images: BTreeMap<u128, Raster>,
    order: VecDeque<u128>,
    bytes: usize,
    limit: usize,
}
impl InlineCache {
    pub fn new(limit: usize) -> Self {
        Self { images: BTreeMap::new(), order: VecDeque::new(), bytes: 0, limit }
    }
    pub fn max_pixels(&self) -> u64 { (self.limit / 4) as u64 }
    /// What the images held take.
    pub fn bytes(&self) -> usize { self.bytes }
    /// The oldest image goes: which one it was.
    fn evict(&mut self) -> Option<u128> {
        let id = self.order.pop_front()?;
        if let Some(r) = self.images.remove(&id) { self.bytes -= r.argb.len() * 4; }
        Some(id)
    }
    /// The images that went for it: their captions stand as text again.
    pub fn set_limit(&mut self, limit: usize) -> Vec<u128> {
        self.limit = limit;
        let mut gone = Vec::new();
        while self.bytes > limit { gone.extend(self.evict()); }
        gone
    }
    /// The images whose captions look different now: this one, and those that went for it.
    /// None when it is not taken.
    pub fn insert(&mut self, id: u128, w: u32, h: u32, argb: Vec<u32>) -> Option<Vec<u128>> {
        let cost = argb.len().saturating_mul(4);
        if id == 0 || w == 0 || h == 0 || cost > self.limit
            || argb.len() != (w as usize).saturating_mul(h as usize)
            || self.images.contains_key(&id) { return None; }
        let mut changed = alloc::vec![id];
        while self.bytes.saturating_add(cost) > self.limit || self.images.len() >= 64 { changed.extend(self.evict()); }
        self.bytes += cost;
        self.order.push_back(id);
        self.images.insert(id, Raster { w, h, argb });
        Some(changed)
    }
    /// The image that stands in the place of a line, with its id.
    pub fn resolve<'a>(&'a self, b: &Block, item: &Item) -> Option<(u128, &'a Raster)> {
        let id = captioned(b, item)?;
        self.images.get(&id).map(|r| (id, r))
    }
    /// Keep only the images `keep` names; true when any went.
    pub fn retain(&mut self, keep: impl Fn(u128) -> bool) -> bool {
        let before = self.images.len();
        let bytes = &mut self.bytes;
        self.images.retain(|id, r| {
            let k = keep(*id);
            if !k { *bytes -= r.argb.len() * 4; }
            k
        });
        self.order.retain(|id| keep(*id));
        before != self.images.len()
    }
    pub fn contains(&self, id: u128) -> bool { self.images.contains_key(&id) }
}

/// The image that a line is the caption of, held or not: only an entire line
/// belonging to ONE explicit image object is replaced. Mixed text, tables and
/// arbitrary ref strings remain ordinary text.
pub fn captioned(b: &Block, item: &Item) -> Option<u128> {
    let Item::Line(line) = item else { return None; };
    let first = line.cells.first()?;
    let obj = b.styles.get(first.style as usize)?.obj;
    if obj == 0 || !line.cells.iter().all(|c| b.styles.get(c.style as usize).is_some_and(|s| s.obj == obj)) { return None; }
    let o = b.objs.get(obj as usize - 1)?;
    image_id(&o.ty, &o.refv)
}

/// The cache key an obj names: an `inline-image` whose ref is its 32-digit
/// hex id. The one rule `resolve` and a forget's keep set share.
pub fn image_id(ty: &str, refv: &str) -> Option<u128> {
    if ty != "inline-image" || refv.len() != 32 || !refv.bytes().all(|c| c.is_ascii_hexdigit()) { return None; }
    u128::from_str_radix(refv, 16).ok()
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn quota_eviction_duplicate_and_resize() {
        let mut c = InlineCache::new(8);
        assert_eq!(c.insert(1, 1, 1, alloc::vec![1]), Some(alloc::vec![1]));
        assert_eq!(c.insert(1, 1, 1, alloc::vec![2]), None);
        assert_eq!(c.insert(2, 1, 1, alloc::vec![2]), Some(alloc::vec![2]));
        assert_eq!(c.insert(3, 1, 1, alloc::vec![3]), Some(alloc::vec![3, 1]), "one went for it");
        assert!(!c.images.contains_key(&1));
        assert_eq!(c.bytes, 8);
        assert_eq!(c.set_limit(8), []);
        assert_eq!(c.set_limit(0), [2, 3]);
        assert_eq!(c.bytes, 0);
        assert_eq!(c.insert(4, 1, 1, alloc::vec![4]), None);
    }
    #[test]
    fn invalid_and_zero_ids_never_publish() {
        let mut c = InlineCache::new(100);
        assert!(c.insert(0, 1, 1, alloc::vec![1]).is_none());
        assert!(c.insert(1, 2, 2, alloc::vec![1]).is_none());
        assert!(c.insert(1, 0, 1, alloc::vec![]).is_none());
        assert_eq!(c.bytes, 0);
    }
    #[test]
    fn only_a_whole_matching_caption_resolves_pixels() {
        use crate::transcript::{BlockKind, Line, Obj, Style, TCell};
        let mut cache = InlineCache::new(4);
        assert!(cache.insert(1, 1, 1, alloc::vec![0xffff0000]).is_some());
        let mut b = Block::passing(
            BlockKind::Output,
            alloc::vec![],
            alloc::vec![
                Style { fg: 0, bg: 0, attrs: 0, em: 0, obj: 1, hdr: 0 },
                Style { fg: 0, bg: 0, attrs: 0, em: 0, obj: 0, hdr: 0 },
            ],
            alloc::vec![Obj { ty: "inline-image".into(), refv: "00000000000000000000000000000001".into() }],
            true,
        );
        let mut caption = Item::Line(Line::plain(alloc::vec![TCell { ch: 'x', style: 0, rest: false }]));
        let (id, r) = cache.resolve(&b, &caption).unwrap();
        assert_eq!((id, r.argb[0]), (1, 0xffff0000));
        alloc::rc::Rc::make_mut(&mut b.objs)[0].ty = "path".into();
        assert!(cache.resolve(&b, &caption).is_none());
        alloc::rc::Rc::make_mut(&mut b.objs)[0].ty = "inline-image".into();
        alloc::rc::Rc::make_mut(&mut b.objs)[0].refv = "1".into();
        assert!(cache.resolve(&b, &caption).is_none());
        alloc::rc::Rc::make_mut(&mut b.objs)[0].refv = "00000000000000000000000000000001".into();
        if let Item::Line(ref mut line) = caption {
            line.cells.push(TCell { ch: 'y', style: 1, rest: false });
        }
        assert!(cache.resolve(&b, &caption).is_none(), "mixed text must remain text");
        if let Item::Line(ref mut line) = caption { line.cells.pop(); }
        cache.set_limit(0);
        assert!(cache.resolve(&b, &caption).is_none(), "eviction restores the textual caption");
    }
    #[test]
    fn retain_releases_the_bytes_and_the_eviction_order() {
        let mut c = InlineCache::new(16);
        assert!(c.insert(1, 1, 1, alloc::vec![1]).is_some());
        assert!(c.insert(2, 1, 1, alloc::vec![2]).is_some());
        assert!(c.retain(|id| id == 2));
        assert!(!c.contains(1) && c.contains(2));
        assert_eq!(c.bytes, 4);
        assert_eq!(c.order.iter().copied().collect::<alloc::vec::Vec<_>>(), alloc::vec![2]);
        assert!(!c.retain(|_| true), "nothing went");
        assert_eq!(image_id("inline-image", "0000000000000000000000000000000b"), Some(0xb));
        assert_eq!(image_id("path", "0000000000000000000000000000000b"), None);
        assert_eq!(image_id("inline-image", "b"), None);
    }

}
