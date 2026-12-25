//! Control-thread JSON and lock-free block snapshots; no file IO on audio threads.
use std::sync::{
    Arc, Mutex, OnceLock, Weak,
    atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering::Relaxed},
};
static GAIN: AtomicU64 = AtomicU64::new(0);
static LIVE: OnceLock<Mutex<Weak<Meter>>> = OnceLock::new();
#[derive(Default)]
pub struct Meter {
    pub gain: AtomicU64,
    pub pre: AtomicU64,
    pub post: AtomicU64,
    pub reduction: AtomicU64,
    pub max_reduction: AtomicU64,
    pub hold: AtomicU64,
    pub percent: AtomicU64,
    pub frames: AtomicU64,
    pub master: AtomicU64,
    pub ceiling: AtomicU64,
    pub ahead: AtomicU32,
    pub use_true_peak: AtomicBool,
    pub loudness_gain: [AtomicU64; 2],
}
impl Meter {
    pub fn update_config(&self, master: f64, ceiling: f64, ahead: u32, use_true_peak: bool) {
        self.master.store(master.to_bits(), Relaxed);
        self.ceiling.store(ceiling.to_bits(), Relaxed);
        self.ahead.store(ahead, Relaxed);
        self.use_true_peak.store(use_true_peak, Relaxed);
    }
}
fn value(x: &AtomicU64) -> f64 {
    f64::from_bits(x.load(Relaxed))
}
#[cfg(test)]
pub fn set_gain(db: f64) {
    if db.is_finite() && (-12.0..=12.0).contains(&db) {
        GAIN.store(db.to_bits(), Relaxed);
    }
}
pub fn gain() -> f64 {
    f64::from_bits(GAIN.load(Relaxed))
}
pub fn register(master: f64, ceiling: f64, ahead: u32) -> Arc<Meter> {
    let meter = Arc::new(Meter {
        master: AtomicU64::new(master.to_bits()),
        ceiling: AtomicU64::new(ceiling.to_bits()),
        ahead: AtomicU32::new(ahead),
        use_true_peak: AtomicBool::new(ahead >= crate::output_processing::TRUE_PEAK_GROUP_DELAY),
        ..Meter::default()
    });
    *LIVE.get_or_init(|| Mutex::new(Weak::new())).lock().unwrap() = Arc::downgrade(&meter);
    meter
}
pub fn status() -> String {
    let meter = LIVE.get().and_then(|m| m.lock().ok()?.upgrade());
    if let Some(m) = meter {
        let db = |x: f64| 20. * x.max(1e-6).log10();
        let detector = if m.use_true_peak.load(Relaxed) {
            "linked-true-peak-4x"
        } else {
            "linked-sample-peak"
        };
        format!(
            "{{\"gainDb\":{},\"appliedGainDb\":{},\"masterDb\":{},\"ceilingDbfs\":{},\"lookaheadMs\":{},\"prePeakDbfs\":{},\"postPeakDbfs\":{},\"peakHoldDbfs\":{},\"reductionDb\":{},\"maxReductionDb\":{},\"limitedPercent\":{},\"frames\":{},\"loudnessGainDb\":[{},{}],\"detector\":\"{}\"}}",
            gain(),
            value(&m.gain),
            db(value(&m.master)),
            db(value(&m.ceiling)),
            m.ahead.load(Relaxed) as f64 / 48.,
            db(value(&m.pre)),
            db(value(&m.post)),
            db(value(&m.hold)),
            value(&m.reduction),
            value(&m.max_reduction),
            value(&m.percent),
            m.frames.load(Relaxed),
            value(&m.loudness_gain[0]),
            value(&m.loudness_gain[1]),
            detector
        )
    } else {
        "null".into()
    }
}
