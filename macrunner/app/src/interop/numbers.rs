// Numbers for the host files whose own (device, inode) does not fit in a qid's path. A file keeps its
// number while it is among the last RECENT that were asked for, and may keep it for as many again; one
// asked for after that gets a new number, and the guest takes it for another file and reads it anew. No
// number is given twice, so two files never share one.
use std::collections::HashMap;

const RECENT: usize = 1 << 15;

pub struct Numbers {
    next: u64,
    young: HashMap<(u64, u64), u64>,
    old: HashMap<(u64, u64), u64>,
}

impl Numbers {
    pub fn new() -> Numbers {
        Numbers {
            next: 0,
            young: HashMap::new(),
            old: HashMap::new(),
        }
    }

    pub fn of(&mut self, file: (u64, u64)) -> u64 {
        if let Some(&n) = self.young.get(&file) {
            return n;
        }
        let n = self.old.remove(&file).unwrap_or_else(|| {
            self.next += 1;
            self.next - 1
        });
        if self.young.len() == RECENT {
            self.old = std::mem::take(&mut self.young);
        }
        self.young.insert(file, n);
        n
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_file_keeps_its_number_while_it_is_asked_for() {
        let mut t = Numbers::new();
        let mine = t.of((1, u64::MAX));
        for i in 0..4 * RECENT as u64 {
            assert_ne!(t.of((2, i)), mine);
            if i % (RECENT as u64 / 2) == 0 {
                assert_eq!(t.of((1, u64::MAX)), mine, "after {i} others");
            }
        }
    }

    #[test]
    fn the_last_ones_keep_theirs_and_no_number_comes_twice() {
        let mut t = Numbers::new();
        let n = 5 * RECENT as u64 / 2;
        let first: Vec<u64> = (0..n).map(|i| t.of((1, i))).collect();
        assert!(t.young.len() + t.old.len() <= 2 * RECENT);
        for i in n - RECENT as u64..n {
            assert_eq!(t.of((1, i)), first[i as usize]);
        }
        let again = t.of((1, 0));
        assert!(!first.contains(&again), "a forgotten file's number is new");
        let mut all = first;
        all.sort();
        all.dedup();
        assert_eq!(all.len(), n as usize);
    }
}
