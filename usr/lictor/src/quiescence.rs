//! Aggregate userspace cancellation is an additional condition, never a
//! replacement for GPU/key quiescence. Only the designated compositor may
//! supply an acknowledgement; the native dispatcher authenticates that peer.
//! With none alive no one collects what each session's clipboard broker answers,
//! so the brokers are not waited for (vote M109; `absent`).
#[derive(Default)]
pub struct Gate {
    generation: u64,
    phase: u32,
    acknowledged: bool,
    sampled: bool,
}
impl Gate {
    pub fn observe(&mut self, generation: u64, phase: u32) {
        if !self.sampled || self.generation != generation || self.phase != phase {
            self.generation = generation;
            self.phase = phase;
            self.acknowledged = false;
            self.sampled = true;
        }
    }
    pub fn acknowledge(&mut self, generation: u64) -> bool {
        if !self.sampled || self.phase != 1 || generation != self.generation {
            return false;
        }
        self.acknowledged = true;
        true
    }
    /// Acknowledge for a compositor that is not there. `named` is the kernel's word on
    /// the living compositor, asked after this generation was observed: its stripes, 0
    /// for none, `None` for no answer. The kernel designates one only while the seat is
    /// normal, so none can come before this generation is over. `connections` counts
    /// every one the broker still holds: a dead compositor's last requests may be on it.
    pub fn absent(&mut self, generation: u64, named: Option<u64>, connections: usize) -> bool {
        named == Some(0) && connections == 0 && self.acknowledge(generation)
    }
    pub fn ready(&self, generation: u64) -> bool {
        self.sampled && self.phase == 1 && generation == self.generation && self.acknowledged
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn exact_generation_and_quiescing_required() {
        let mut g = Gate::default();
        assert!(!g.acknowledge(0));
        g.observe(0, 0);
        assert!(!g.acknowledge(0));
        g.observe(1, 1);
        assert!(!g.ready(1));
        assert!(!g.acknowledge(0));
        assert!(!g.acknowledge(2));
        assert!(g.acknowledge(1));
        assert!(g.ready(1));
        assert!(!g.ready(2));
        g.observe(1, 1);
        assert!(g.ready(1));
    }
    #[test]
    fn an_absent_compositor_is_the_kernels_word_with_nothing_connected() {
        let mut g = Gate::default();
        assert!(!g.absent(1, Some(0), 0), "nothing observed yet");
        g.observe(1, 0);
        assert!(!g.absent(1, Some(0), 0), "no episode is beginning");
        g.observe(1, 1);
        assert!(!g.absent(1, Some(7), 0), "one lives and has not answered");
        assert!(!g.absent(1, None, 0), "the kernel did not say");
        assert!(!g.absent(1, Some(0), 1), "a connection is still open");
        assert!(!g.absent(2, Some(0), 0), "another generation");
        assert!(!g.ready(1));
        assert!(g.absent(1, Some(0), 0));
        assert!(g.ready(1));
        g.observe(1, 4);
        assert!(!g.ready(1), "it does not outlast the phase");
        assert!(!g.absent(1, Some(0), 0));
        g.observe(2, 1);
        assert!(!g.ready(2), "each episode asks again");
    }
    #[test]
    fn no_replay_across_episode_failure_or_restoration() {
        let mut g = Gate::default();
        for phase in [2, 3, 4, 0] {
            g.observe(1, 1);
            assert!(g.acknowledge(1));
            g.observe(1, phase);
            assert!(!g.ready(1));
            assert!(!g.acknowledge(1));
        }
        g.observe(2, 1);
        assert!(!g.ready(2));
        assert!(!g.acknowledge(1));
    }
}
