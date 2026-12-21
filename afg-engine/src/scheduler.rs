//! Kebijakan slot generasi murni — satu generasi in-flight; pasangan baru
//! hanya diambil bila slot bebas dan B lebih baru dari generasi terakhir yang
//! dilayani. Slot sibuk + pasangan lebih baru = generasi terlambat -> skip
//! (pelajaran v26: jangan pernah menahan pasokan demi generasi).

/// Slot generasi: satu generasi in-flight pada satu waktu.
#[derive(Default)]
pub struct GenSlot {
    busy: bool,
    /// seq B dari generasi terakhir yang dilayani.
    served_b_seq: u64,
}

impl GenSlot {
    pub fn new() -> Self {
        Self::default()
    }

    /// True bila slot bebas DAN pasangan (a,b) lebih baru dari generasi
    /// terakhir yang dilayani.
    pub fn can_take(&self, b_seq: u64) -> bool {
        !self.busy && b_seq > self.served_b_seq
    }

    /// Mulai generasi dari pasangan dengan seq B ini.
    pub fn start(&mut self, b_seq: u64) {
        self.busy = true;
        self.served_b_seq = b_seq;
    }

    /// Generasi selesai (submit-nya sudah di-wait); slot bebas lagi.
    pub fn finish(&mut self) {
        self.busy = false;
    }

    pub fn is_busy(&self) -> bool {
        self.busy
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // Slot bebas + pasangan lebih baru -> bisa diambil.
    #[test]
    fn test_can_take_when_free_and_newer() {
        let mut s = GenSlot::new();
        assert!(s.can_take(1));
        s.start(1);
        s.finish();
        assert!(s.can_take(2)); // lebih baru dari served=1
        assert!(!s.can_take(1)); // tidak lebih baru
    }

    // Slot sibuk -> tidak bisa diambil sampai finish.
    #[test]
    fn test_cannot_take_when_busy() {
        let mut s = GenSlot::new();
        s.start(1);
        assert!(s.is_busy());
        assert!(!s.can_take(2));
        s.finish();
        assert!(!s.is_busy());
        assert!(s.can_take(2));
    }

    // Generasi berurutan: served ter-update tiap start; seq lama ditolak.
    #[test]
    fn test_sequential_generations() {
        let mut s = GenSlot::new();
        for seq in 1..=5u64 {
            assert!(s.can_take(seq), "seq {seq} harus bisa diambil");
            s.start(seq);
            s.finish();
        }
        assert!(!s.can_take(5));
        assert!(s.can_take(6));
    }
}