//! Peredang laporan lengkap (Task 9) — murni, host-testable. Dipakai thread
//! engine saat `done`; state `running` tetap berisi hitungan yang sudah ada
//! (Review Focus #5: polling tidak pernah menggantung tanpa state).

/// Data polos laporan (mirror EngineState pada saat done).
pub struct ReportStats {
    pub phase: &'static str, // running / done / failed
    pub reason: String,
    pub duration_s: f64,
    pub presented_real: u64,
    pub presented_gen: u64,
    pub presented_repeat: u64,
    pub skipped_gen: u64,
    pub captured: u64,
    pub violations: u64,
    pub capture_repeats: u64,
    pub gap_count: u64,
    pub gap_max_ms: f64,
    pub period_ns: i64,
    pub missed: u64,
    pub depth_max: i64,
    pub depth_at_stop: i64,
    pub gen_wall_us: Vec<i64>,
    pub latency_real_us: Vec<i64>,
    pub latency_gen_us: Vec<i64>,
    pub t_samples: Vec<f32>,
}

/// Persentil nearest-rank, bentuk sama dengan ProbeRunner.pct Java: ceil(q*n)-1.
fn pct_ms(v: &[i64], q: f64) -> f64 {
    if v.is_empty() {
        return 0.0;
    }
    let idx = ((q * v.len() as f64).ceil() as usize)
        .saturating_sub(1)
        .min(v.len() - 1);
    v[idx] as f64 / 1000.0
}

pub fn format_report(s: &ReportStats) -> String {
    let presented_total = s.presented_real + s.presented_gen + s.presented_repeat;
    let dur = if s.duration_s > 1e-9 { s.duration_s } else { 1e-9 };
    let mut out = String::with_capacity(1024);
    out.push_str(&format!("{}: {}\n", s.phase, s.reason));
    out.push_str(&format!(
        "presented: {:.1} fps (real {:.1}, gen {:.1}, repeat {:.1}) over {:.1} s\n",
        presented_total as f64 / dur,
        s.presented_real as f64 / dur,
        s.presented_gen as f64 / dur,
        s.presented_repeat as f64 / dur,
        s.duration_s));
    out.push_str(&format!(
        "frames: real {} gen {} repeat {} skipped {}\n",
        s.presented_real, s.presented_gen, s.presented_repeat, s.skipped_gen));
    let target = if s.period_ns > 0 { (1e9 / s.period_ns as f64) / 2.0 } else { 0.0 };
    out.push_str(&format!(
        "capture: {} in {:.1} s ({:.1}/s, target {:.1}/s) | gaps {} max {:.1} ms\n",
        s.captured,
        s.duration_s,
        s.captured as f64 / dur,
        target,
        s.gap_count,
        s.gap_max_ms));
    out.push_str(&format!(
        "order: violations {} | capture repeats {}\n",
        s.violations, s.capture_repeats));
    let period_txt = if s.period_ns > 0 {
        format!("{:.1} ms", s.period_ns as f64 / 1e6)
    } else {
        "unknown".to_string()
    };
    let missed_pct = if presented_total > 0 {
        s.missed as f64 * 100.0 / presented_total as f64
    } else {
        0.0
    };
    out.push_str(&format!(
        "missed vsync: {} of {} ({:.1}%) | period {}\n",
        s.missed, presented_total, missed_pct, period_txt));
    out.push_str(&format!(
        "depth: max {} at stop {}\n",
        s.depth_max, s.depth_at_stop));
    let budget = if s.period_ns > 0 { s.period_ns as f64 / 1e6 } else { 0.0 };
    out.push_str(&format!(
        "gen wall p50/p95: {:.1}/{:.1} ms (budget {:.1} ms)\n",
        pct_ms(&s.gen_wall_us, 0.50),
        pct_ms(&s.gen_wall_us, 0.95),
        budget));
    out.push_str(&format!(
        "latency real p50/p95: {:.1}/{:.1} ms | gen p50/p95: {:.1}/{:.1} ms\n",
        pct_ms(&s.latency_real_us, 0.50),
        pct_ms(&s.latency_real_us, 0.95),
        pct_ms(&s.latency_gen_us, 0.50),
        pct_ms(&s.latency_gen_us, 0.95)));
    if s.t_samples.is_empty() {
        out.push_str("t: no samples\n");
    } else {
        let mean = s.t_samples.iter().sum::<f32>() / s.t_samples.len() as f32;
        let min = s.t_samples.iter().cloned().fold(f32::INFINITY, f32::min);
        let max = s.t_samples.iter().cloned().fold(f32::NEG_INFINITY, f32::max);
        out.push_str(&format!(
            "t mean {:.2} ({:.2}..{:.2}), n={}\n",
            mean,
            min,
            max,
            s.t_samples.len()));
    }
    if s.phase != "running" {
        out.push_str("VERDICT\n");
        out.push_str(&format!(
            "  ORDER: {} ({} violations)\n",
            if s.violations == 0 { "OK" } else { "FAIL" },
            s.violations));
        out.push_str(&format!(
            "  QUEUE AT STOP: {} ({})\n",
            s.depth_at_stop,
            if s.depth_at_stop == 0 { "OK" } else { "FAIL" }));
        out.push_str("  OVERLAY ABOVE OTHER APPS: confirm manually\n");
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    // Fixture determinatif: 60 Hz, 30 dtk, ~900 capture, ~1800 present.
    fn fixture() -> ReportStats {
        ReportStats {
            phase: "done",
            reason: "duration reached".into(),
            duration_s: 30.0,
            presented_real: 900,
            presented_gen: 899,
            presented_repeat: 1,
            skipped_gen: 0,
            captured: 901,
            violations: 0,
            capture_repeats: 0,
            gap_count: 900,
            gap_max_ms: 17.2,
            period_ns: 16_666_667,
            missed: 23,
            depth_max: 2,
            depth_at_stop: 0,
            gen_wall_us: vec![5200, 6800],
            latency_real_us: vec![21300, 24100],
            latency_gen_us: vec![25000, 31200],
            t_samples: vec![0.5, 0.51, 0.49],
        }
    }

    #[test]
    fn test_done_report_lines() {
        let s = fixture();
        let r = format_report(&s);
        assert!(r.starts_with("done: duration reached\n"));
        assert!(
            r.contains("presented: 60.0 fps (real 30.0, gen 30.0, repeat 0.0) over 30.0 s"),
            "{r}"
        );
        assert!(r.contains("frames: real 900 gen 899 repeat 1 skipped 0"), "{r}");
        assert!(r.contains("capture: 901 in 30.0 s (30.0/s, target 30.0/s)"), "{r}");
        assert!(r.contains("order: violations 0 | capture repeats 0"), "{r}");
        assert!(r.contains("missed vsync: 23 of 1800 (1.3%) | period 16.7 ms"), "{r}");
        assert!(r.contains("depth: max 2 at stop 0"), "{r}");
    }

    #[test]
    fn test_verdict_lines_done() {
        let s = fixture();
        let r = format_report(&s);
        assert!(r.contains("VERDICT"), "{r}");
        assert!(r.contains("ORDER: OK (0 violations)"), "{r}");
        assert!(r.contains("QUEUE AT STOP: 0 (OK)"), "{r}");
        assert!(r.contains("OVERLAY ABOVE OTHER APPS: confirm manually"), "{r}");
    }

    #[test]
    fn test_running_state_has_no_verdict() {
        let mut s = fixture();
        s.phase = "running";
        let r = format_report(&s);
        assert!(r.starts_with("running: duration reached\n"));
        assert!(!r.contains("VERDICT"), "{r}");
        // Hitungan yang sudah ada tetap tampil saat running.
        assert!(r.contains("frames: real 900 gen 899 repeat 1 skipped 0"), "{r}");
    }

    #[test]
    fn test_violations_make_order_fail() {
        let mut s = fixture();
        s.violations = 2;
        let r = format_report(&s);
        assert!(r.contains("ORDER: FAIL (2 violations)"), "{r}");
    }

    #[test]
    fn test_depth_at_stop_makes_queue_fail() {
        let mut s = fixture();
        s.depth_at_stop = 1;
        let r = format_report(&s);
        assert!(r.contains("QUEUE AT STOP: 1 (FAIL)"), "{r}");
    }

    #[test]
    fn test_latency_and_t_lines() {
        let s = fixture();
        let r = format_report(&s);
        assert!(r.contains("latency real p50/p95: 21.3/24.1 ms | gen p50/p95: 25.0/31.2 ms"), "{r}");
        assert!(r.contains("gen wall p50/p95: 5.2/6.8 ms (budget 16.7 ms)"), "{r}");
        assert!(r.contains("t mean 0.50 (0.49..0.51), n=3"), "{r}");
    }

    #[test]
    fn test_empty_stats_do_not_panic() {
        let s = ReportStats {
            phase: "failed",
            reason: "surface lost".into(),
            duration_s: 1.0,
            presented_real: 0,
            presented_gen: 0,
            presented_repeat: 0,
            skipped_gen: 0,
            captured: 0,
            violations: 0,
            capture_repeats: 0,
            gap_count: 0,
            gap_max_ms: 0.0,
            period_ns: 0,
            missed: 0,
            depth_max: 0,
            depth_at_stop: 0,
            gen_wall_us: vec![],
            latency_real_us: vec![],
            latency_gen_us: vec![],
            t_samples: vec![],
        };
        let r = format_report(&s);
        assert!(r.starts_with("failed: surface lost\n"));
        assert!(r.contains("period unknown"), "{r}");
        assert!(r.contains("t: no samples"), "{r}");
    }
}