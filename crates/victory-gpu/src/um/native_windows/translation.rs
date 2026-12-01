//! Guest-address to backing-pool translation independent of D3D12.
//! Sparse 64 KiB page table. Mapping changes must be synchronized externally
//! with CPU/GPU users. No implicit fallback to zeros or unmapped memory.
use std::collections::BTreeMap;
use anyhow::{Result, ensure};
const PAGE: u64 = 65536;
const LIMIT: u64 = 1 << 37;

#[derive(Clone)]
struct Page<P> { pool: P, offset: u64 }

pub(super) struct Span<P> {
    pub(super) pool: P,
    pub(super) offset: u64,
    pub(super) bytes: u64,
}
pub(super) struct PageTable<P> { pages: BTreeMap<u64, Page<P>> }

fn range(start: u64, bytes: u64) -> Result<std::ops::Range<u64>> {
    ensure!(bytes != 0 && start % PAGE == 0 && bytes % PAGE == 0,
        "Unaligned native page range");
    let end = start.checked_add(bytes).filter(|&end| end <= LIMIT)
        .ok_or_else(|| anyhow::anyhow!("Native page range outside title space"))?;
    Ok(start / PAGE..end / PAGE)
}
impl<P: Clone + PartialEq> PageTable<P> {
    pub(super) fn new() -> Self { Self { pages: BTreeMap::new() } }
    pub(super) fn map(&mut self, guest: u64, pool: P, offset: u64, bytes: u64) -> Result<()> {
        let pages = range(guest, bytes)?;
        ensure!(offset % PAGE == 0 && offset.checked_add(bytes).is_some(),
            "Invalid backing offset");
        for (i, page) in pages.enumerate() {
            self.pages.insert(page, Page { pool: pool.clone(), offset: offset + i as u64 * PAGE });
        }
        Ok(())
    }
    pub(super) fn unmap(&mut self, guest: u64, bytes: u64) -> Result<()> {
        for page in range(guest, bytes)? { self.pages.remove(&page); }
        Ok(())
    }
    /// Return contiguous runs; never translate across an unmapped page.
    /// Returned pool clones are strong lifetime references, not a guarantee
    /// that the guest mapping stays the same after the snapshot.
    pub(super) fn resolve(&self, guest: u64, bytes: u64) -> Option<Vec<Span<P>>> {
        let end = guest.checked_add(bytes)?;
        if bytes == 0 || end > LIMIT { return None; }
        let mut at = guest;
        let mut spans: Vec<Span<P>> = Vec::new();
        while at < end {
            let page = self.pages.get(&(at / PAGE))?;
            let within = at % PAGE;
            let count = (PAGE - within).min(end - at);
            let offset = page.offset.checked_add(within)?;
            if let Some(last) = spans.last_mut().filter(|s| s.pool == page.pool &&
                s.offset.checked_add(s.bytes) == Some(offset)) {
                last.bytes += count;
            } else {
                spans.push(Span { pool: page.pool.clone(), offset, bytes: count });
            }
            at += count;
        }
        Some(spans)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    const G: u64 = 0x400000;
    #[test]
    fn native_translation_merges_contiguous_and_splits_rebound_pages() {
        let mut table = PageTable::new();
        table.map(G, 1u32, PAGE, 3 * PAGE).unwrap();
        let one = table.resolve(G + 16, 3 * PAGE - 32).unwrap();
        assert_eq!(one.len(), 1);
        assert_eq!((one[0].pool, one[0].offset, one[0].bytes), (1, PAGE + 16, 3 * PAGE - 32));
        table.map(G + PAGE, 2, 0, PAGE).unwrap();
        let spans = table.resolve(G + PAGE - 8, PAGE + 16).unwrap();
        let actual: Vec<_> = spans.iter().map(|s| (s.pool, s.offset, s.bytes)).collect();
        assert_eq!(actual, vec![(1, 2 * PAGE - 8, 8), (2, 0, PAGE), (1, 3 * PAGE, 8)]);
        table.unmap(G + PAGE, PAGE).unwrap();
        assert!(table.resolve(G, 2 * PAGE).is_none());
    }
    #[test]
    fn native_translation_invalid_requests_leave_mappings_unchanged() {
        let mut table = PageTable::new();
        table.map(G, 1, 0, PAGE).unwrap();
        assert!(table.map(G, 2, 1, PAGE).is_err());
        assert!(table.unmap(G, PAGE - 1).is_err());
        assert!(table.resolve(G, 0).is_none());
        assert!(table.resolve(u64::MAX, 2).is_none());
        assert!(table.map(LIMIT, 1, 0, PAGE).is_err());
        assert_eq!(table.resolve(G, 4).unwrap()[0].pool, 1);
    }
}
