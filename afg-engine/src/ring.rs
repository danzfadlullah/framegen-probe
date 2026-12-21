//! Ring capture/pacing/statistik murni — host-testable, tanpa Vulkan/JNI.
//! Dipakai thread engine (Task 6): pasangan frame nyata terbaru + generasi
//! sedang jalan + antrean present + penghitung laporan.

/// Satu frame capture nyata (handle = pointer `AHardwareBuffer` sebagai u64).
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Frame {
    pub handle: u64,
    pub stamp_ns: i64,
    pub seq: u64,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Action {
    /// Frame tersimpan (masih ada slot kosong).
    Stored,
    /// Ring penuh: frame yang masuk menjadi B baru, A tertua terbuang.
    ReplacedOlder,
    /// Slot/antrean penuh dan frame tidak disimpan (dipakai antrean present, Task 6).
    DroppedFull,
}

/// Batas frame `retired` (menunggu pelepasan engine). Overflow = referensi
/// bocor (dihitung `retired_overflow`) — lebih baik bocor terhitung daripada
/// use-after-free.
pub const RETIRED_MAX: usize = 16;

/// Ring dua frame nyata terbaru + penanda generasi sedang jalan + statistik.
///
/// **Kepemilikan referensi AHB:** ring memiliki referensi frame di `a`/`b`
/// (diakuisisi saat push JNI). Ring tidak pernah melepas; frame ter-evict
/// pindah ke `retired` dan hanya thread engine yang melepasnya (setelah
/// generasi terkait selesai — importnya memegang memori selama generasi) atau
/// saat `drain()` (mesin selesai). Dengan begitu setiap handle rilis tepat
/// sekali dan tidak pernah di-import setelah referensinya lepas.
pub struct FrameRing {
    a: Option<Frame>,
    b: Option<Frame>,
    generating: Option<(Frame, Frame)>,
    retired: Vec<Frame>,
    /// Evict melewati `RETIRED_MAX`: referensi bocor (statistik jujur).
    pub retired_overflow: u64,
    last_seq: u64,
    have_seq: bool,
    last_handle: u64,
    have_handle: bool,
    last_stamp_ns: i64,
    have_stamp: bool,
    /// Target interval capture (ns) untuk t_calc; engine mengkalibrasi dari gap.
    pub interval_target_ns: i64,
    /// seq mundur dari high-water mark (harus 0 di laporan engine).
    pub violations: u64,
    /// handle sama dengan capture sebelumnya (buffer duplikat).
    pub repeats: u64,
    /// generasi terlambat: selesai setelah B yang lebih baru datang.
    pub skipped: u64,
    pub captured: u64,
    /// Statistik jarak antar capture (metrik v26).
    pub gap_count: u64,
    pub gap_sum_ns: i64,
    pub gap_max_ns: i64,
}

impl FrameRing {
    pub fn new(interval_target_ns: i64) -> Self {
        Self {
            a: None,
            b: None,
            generating: None,
            retired: Vec::new(),
            retired_overflow: 0,
            last_seq: 0,
            have_seq: false,
            last_handle: 0,
            have_handle: false,
            last_stamp_ns: 0,
            have_stamp: false,
            interval_target_ns,
            violations: 0,
            repeats: 0,
            skipped: 0,
            captured: 0,
            gap_count: 0,
            gap_sum_ns: 0,
            gap_max_ns: 0,
        }
    }

    pub fn push(&mut self, handle: u64, stamp_ns: i64, seq: u64) -> Action {
        self.captured += 1;
        if self.have_stamp {
            let g = stamp_ns - self.last_stamp_ns;
            if g > 0 {
                self.gap_count += 1;
                self.gap_sum_ns += g;
                if g > self.gap_max_ns {
                    self.gap_max_ns = g;
                }
            }
        }
        self.last_stamp_ns = stamp_ns;
        self.have_stamp = true;

        if self.have_seq && seq < self.last_seq {
            self.violations += 1;
        }
        self.last_seq = self.last_seq.max(seq);
        self.have_seq = true;

        if self.have_handle && handle == self.last_handle {
            self.repeats += 1;
        }
        self.last_handle = handle;
        self.have_handle = true;

        let frame = Frame {
            handle,
            stamp_ns,
            seq,
        };
        match (self.a, self.b) {
            (Some(old), Some(b)) => {
                // Evict: referensi TIDAK dilepas di sini — frame pindah ke
                // `retired`; engine yang melepas (lihat modul doc).
                self.retire(old);
                self.a = Some(b);
                self.b = Some(frame);
                Action::ReplacedOlder
            }
            (Some(_), None) | (None, Some(_)) => {
                self.b = Some(frame);
                Action::Stored
            }
            (None, None) => {
                self.a = Some(frame);
                Action::Stored
            }
        }
    }

    fn retire(&mut self, frame: Frame) {
        if self.retired.len() < RETIRED_MAX {
            self.retired.push(frame);
        } else {
            self.retired_overflow += 1;
        }
    }

    /// Handle yang menunggu pelepasan engine (tes + diagnosis).
    pub fn retired_handles(&self) -> Vec<u64> {
        self.retired.iter().map(|f| f.handle).collect()
    }

    /// Ambil semua frame retired (kepemilikan pindah ke pemanggil — engine
    /// melepas referensinya setelah generasi terkait selesai).
    pub fn take_retired(&mut self) -> Vec<Frame> {
        std::mem::take(&mut self.retired)
    }

    /// Kuras sisa kepemilikan saat mesin selesai: `a`, `b`, dan retired.
    /// Dipanggil engine hanya setelah `device_wait_idle` — tidak ada import
    /// yang masih membaca memori frame.
    pub fn drain(&mut self) -> Vec<Frame> {
        let mut out = Vec::with_capacity(self.retired.len() + 2);
        out.extend(self.retired.drain(..));
        out.extend(self.a.take());
        out.extend(self.b.take());
        out
    }

    /// Frame terbaru (B bila ada, selain itu A) — laporan dan test.
    pub fn latest(&self) -> Option<Frame> {
        self.b.or(self.a)
    }

    /// Ambil pasangan terbaru untuk generasi; tandai generasi sedang jalan.
    pub fn take_pair(&mut self) -> Option<(Frame, Frame)> {
        match (self.a, self.b) {
            (Some(a), Some(b)) => {
                self.generating = Some((a, b));
                Some((a, b))
            }
            _ => None,
        }
    }

    pub fn generating(&self) -> Option<&(Frame, Frame)> {
        self.generating.as_ref()
    }

    /// Selesaikan generasi dari pasangan (A,B). Mengembalikan true bila frame
    /// hasil masih relevan (tidak ada B lebih baru dari B pasangan itu);
    /// selain itu dihitung `skipped` — generasi terlambat tidak pernah menahan
    /// pasokan (pelajaran v26).
    pub fn finish_generated(&mut self, generated_b_seq: u64) -> bool {
        self.generating = None;
        match self.b {
            Some(b) if b.seq > generated_b_seq => {
                self.skipped += 1;
                false
            }
            _ => true,
        }
    }

    /// t = clamp(delta cap waktu / interval target, 0.05, 0.95); default 0.5.
    pub fn t_calc(&self) -> f32 {
        match (self.a, self.b) {
            (Some(a), Some(b)) if self.interval_target_ns > 0 => {
                let d = (b.stamp_ns - a.stamp_ns) as f32 / self.interval_target_ns as f32;
                d.clamp(0.05, 0.95)
            }
            _ => 0.5,
        }
    }
}

/// Antrean present: kedalaman + maksimum. Tanpa `VK_KHR_present_wait`,
/// kedalaman dijaga fence (Task 6); reap = fence lewat.
#[derive(Default)]
pub struct PresentQueue {
    depth: i64,
    depth_max: i64,
}

impl PresentQueue {
    pub fn new() -> Self {
        Self::default()
    }

    /// Satu submit masuk antrean.
    pub fn submit(&mut self) {
        self.depth += 1;
        if self.depth > self.depth_max {
            self.depth_max = self.depth;
        }
    }

    /// Satu present dipanen (fence-nya sudah lewat).
    pub fn reap(&mut self) {
        if self.depth > 0 {
            self.depth -= 1;
        }
    }

    pub fn depth(&self) -> i64 {
        self.depth
    }

    pub fn depth_max(&self) -> i64 {
        self.depth_max
    }
}

/// Missed vsync = gap present > 1,5 x periode refresh (metrik v10; strict).
pub fn missed_vsync(gap_ns: i64, period_ns: i64) -> bool {
    period_ns > 0 && gap_ns > period_ns + period_ns / 2
}

#[cfg(test)]
mod tests {
    use super::*;

    // 1. push seq mundur -> violations == 1, frame tetap tersimpan.
    #[test]
    fn test_seq_violation_counted() {
        let mut r = FrameRing::new(1_000_000);
        let a1 = r.push(100, 0, 5);
        let a2 = r.push(200, 1_000, 3); // seq 3 < 5 -> violation
        assert_eq!(a1, Action::Stored);
        assert_eq!(a2, Action::Stored);
        assert_eq!(r.violations, 1);
        assert_eq!(r.latest().map(|f| f.handle), Some(200));
    }

    // 2. push ketiga mengganti yang tertua; pasangan = dua terbaru; gap tercatat.
    #[test]
    fn test_replaces_older() {
        let mut r = FrameRing::new(1_000_000);
        let s1 = r.push(1, 0, 1);
        let s2 = r.push(2, 1_000, 2);
        let s3 = r.push(3, 2_000, 3);
        assert_eq!(s1, Action::Stored);
        assert_eq!(s2, Action::Stored);
        assert_eq!(s3, Action::ReplacedOlder);
        let (x, y) = r.take_pair().expect("pair tersedia");
        assert_eq!((x.handle, y.handle), (2, 3));
        assert_eq!(r.gap_count, 2);
        assert_eq!(r.gap_max_ns, 1_000);
    }

    // 3. take_pair mengembalikan dua terbaru + menandai generasi sedang jalan.
    #[test]
    fn test_take_pair_latest_two() {
        let mut r = FrameRing::new(1_000_000);
        r.push(1, 0, 1);
        r.push(2, 1_000, 2);
        assert!(r.take_pair().is_some());
        assert!(r.generating().is_some());
        let mut r2 = FrameRing::new(1_000_000);
        r2.push(1, 0, 1);
        assert!(r2.take_pair().is_none());
    }

    // 4. t di-clamp 0.05..0.95; tanpa pasangan -> 0.5.
    #[test]
    fn test_t_clamped() {
        let mut r = FrameRing::new(1_000);
        assert_eq!(r.t_calc(), 0.5);
        r.push(1, 0, 1);
        r.push(2, 100, 2); // 100/1000 = 0.1
        assert!((r.t_calc() - 0.1).abs() < 1e-6);
        let mut r2 = FrameRing::new(1_000);
        r2.push(1, 0, 1);
        r2.push(2, 10, 2); // 0.01 -> clamp 0.05
        assert!((r2.t_calc() - 0.05).abs() < 1e-6);
        let mut r3 = FrameRing::new(1_000);
        r3.push(1, 0, 1);
        r3.push(2, 5_000, 2); // 5.0 -> clamp 0.95
        assert!((r3.t_calc() - 0.95).abs() < 1e-6);
    }

    // 5. handle sama dua kali -> repeats == 1.
    #[test]
    fn test_duplicate_handle_repeat() {
        let mut r = FrameRing::new(1_000_000);
        r.push(7, 0, 1);
        r.push(7, 1_000, 2);
        assert_eq!(r.repeats, 1);
        r.push(8, 2_000, 3);
        assert_eq!(r.repeats, 1);
    }

    // 6. missed vsync: gap > 1.5x periode (strict).
    #[test]
    fn test_missed_vsync_threshold() {
        assert!(missed_vsync(1_600, 1_000));
        assert!(!missed_vsync(1_400, 1_000));
        assert!(!missed_vsync(1_500, 1_000));
    }

    // 7. kedalaman antrean present: setelah drain = 0; maksimum tercatat.
    #[test]
    fn test_depth_zero_after_drain() {
        let mut q = PresentQueue::new();
        q.submit();
        q.submit();
        q.submit();
        assert_eq!(q.depth(), 3);
        assert_eq!(q.depth_max(), 3);
        q.reap();
        q.reap();
        q.reap();
        assert_eq!(q.depth(), 0);
        assert_eq!(q.depth_max(), 3);
    }

    // ---- Kepemilikan referensi AHB (review C1): ring tidak pernah melepas;
    // frame ter-evict masuk `retired` (engine yang melepas), drain menguras
    // semua saat selesai. Setiap handle rilis tepat sekali. ----

    // 8. push ketiga meng-evict A -> retired; pasangan tetap dua terbaru.
    #[test]
    fn test_push_retires_evicted() {
        let mut r = FrameRing::new(1_000_000);
        r.push(1, 0, 1);
        r.push(2, 1_000, 2);
        let act = r.push(3, 2_000, 3);
        assert_eq!(act, Action::ReplacedOlder);
        assert_eq!(r.retired_handles(), vec![1]);
        let (a, b) = r.take_pair().expect("pasangan (2,3)");
        assert_eq!((a.handle, b.handle), (2, 3));
        // take_pair tidak menghapus a/b — pasangan berikutnya (B,C) masih mungkin.
        assert_eq!(r.latest().map(|f| f.handle), Some(3));
    }

    // 9. drain mengembalikan semua handle (a, b, retired) tepat sekali; ring
    // kosong sesudahnya.
    #[test]
    fn test_drain_returns_all_handles_once() {
        let mut r = FrameRing::new(1_000_000);
        r.push(1, 0, 1);
        r.push(2, 1_000, 2);
        r.push(3, 2_000, 3); // evict 1 -> retired
        let mut drained: Vec<u64> = r.drain().iter().map(|f| f.handle).collect();
        drained.sort_unstable();
        assert_eq!(drained, vec![1, 2, 3]);
        assert!(r.latest().is_none());
        assert!(r.take_pair().is_none());
        assert!(r.drain().is_empty());
    }

    // 10. overflow retired dihitung, tidak panic; drain tetap menguras yang ada.
    #[test]
    fn test_retired_overflow_counted() {
        let mut r = FrameRing::new(1_000_000);
        for i in 0..(RETIRED_MAX + 5) {
            r.push(i as u64 + 1, i as i64 * 1_000, i as u64 + 1);
        }
        assert_eq!(r.retired_handles().len(), RETIRED_MAX);
        assert!(r.retired_overflow >= 1);
        let all: Vec<u64> = r.drain().iter().map(|f| f.handle).collect();
        assert_eq!(all.len(), RETIRED_MAX + 2);
    }

    // 11. simulasi siklus penuh dengan ledger rilis: capture 1..5 dengan dua
    // generasi, termasuk evict framesi yang sedang generasi (race device).
    // Invarian: setiap akuisisi rilis tepat sekali.
    #[test]
    fn test_lifecycle_releases_each_handle_once() {
        let mut r = FrameRing::new(1_000_000);
        let mut acquired: Vec<u64> = Vec::new();
        let mut released: Vec<u64> = Vec::new();
        let mut stamp = 0i64;
        let mut seq = 0u64;
        macro_rules! cap {
            ($h:expr) => {{
                seq += 1;
                stamp += 33_000;
                acquired.push($h);
                r.push($h, stamp, seq);
            }};
        }
        macro_rules! release_retired {
            () => {{
                for f in r.take_retired() {
                    released.push(f.handle);
                }
            }};
        }

        cap!(11);
        cap!(12);
        // Slot: generasi (11,12) — import terjadi di engine, ring pegang refs.
        let pair = r.take_pair().expect("pair 1");
        assert_eq!((pair.0.handle, pair.1.handle), (11, 12));
        cap!(13); // evict 11 saat generasi in-flight -> retired (ref utuh)
        release_retired!(); // generasi selesai: import hancur -> 11 rilis
        // 13 lebih baru dari B pasangan -> generasi terlambat = skipped (spec).
        assert!(!r.finish_generated(pair.1.seq));

        // Slot: pasangan berikutnya (12,13) — pasangan bertumpuk sesuai spec;
        // generasi selesai sebelum capture berikutnya -> relevan.
        let pair2 = r.take_pair().expect("pair 2");
        assert_eq!((pair2.0.handle, pair2.1.handle), (12, 13));
        assert!(r.finish_generated(pair2.1.seq));

        cap!(14); // evict 12 (generasi sudah selesai) -> retired
        release_retired!();

        // Slot: pasangan (13,14) relevan; lalu capture 15 meng-evict 13.
        let pair3 = r.take_pair().expect("pair 3");
        assert_eq!((pair3.0.handle, pair3.1.handle), (13, 14));
        assert!(r.finish_generated(pair3.1.seq));
        cap!(15);
        release_retired!();

        // Mesin berhenti: kuras sisa ring (a=14, b=15).
        for f in r.drain() {
            released.push(f.handle);
        }

        assert_eq!(acquired.len(), released.len());
        for h in &acquired {
            assert_eq!(
                released.iter().filter(|x| **x == *h).count(),
                1,
                "handle {h} harus rilis tepat sekali"
            );
        }
    }
}