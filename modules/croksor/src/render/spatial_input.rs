//! Optional autonomous backend. Uses the same N03 raw view, no OLR policy.
use crate::capture_input::CaptureInput;
use std::ffi::{CStr, c_char, c_void};
use std::sync::atomic::{AtomicU64, Ordering};
#[link(name = "kernel32")]
unsafe extern "system" {
    fn LoadLibraryExW(path: *const u16, file: *mut c_void, flags: u32) -> *mut c_void;
    fn GetProcAddress(module: *mut c_void, name: *const c_char) -> *mut c_void;
    fn FreeLibrary(module: *mut c_void) -> i32;
}
struct Module(*mut c_void);
impl Drop for Module {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe {
                FreeLibrary(self.0);
            }
        }
    }
}
pub struct Spatial {
    pub layout_code: u32,
    channels: usize,
    _module: Module,
    handle: *mut c_void,
    n: usize,
    last: Option<u64>,
    discontinuities: AtomicU64,
    resync_count: AtomicU64,
    process:
        unsafe extern "C" fn(*mut c_void, u64, u32, u32, *const u8, *const u8, *mut f32) -> i32,
    flush: unsafe extern "C" fn(*mut c_void, *mut f32, u32) -> i32,
    destroy: unsafe extern "C" fn(*mut c_void),
    error: unsafe extern "C" fn() -> *const c_char,
}
// Instance is moved to the renderer worker before use; never shared concurrently.
unsafe impl Send for Spatial {}
impl Drop for Spatial {
    fn drop(&mut self) {
        unsafe {
            if !self.handle.is_null() {
                (self.destroy)(self.handle);
            }
        }
    }
}
fn normalize_library_path(path: &str) -> String {
    #[cfg(windows)]
    {
        path.replace('/', "\\")
    }
    #[cfg(not(windows))]
    {
        path.to_owned()
    }
}

impl Spatial {
    pub fn new(n: u32, path: &str) -> Result<Self, String> {
        Self::new_layout(n, path, 714)
    }
    pub fn new_layout(n: u32, path: &str, code: u32) -> Result<Self, String> {
        let channels = crate::layouts::get(code)?.labels.len();
        let load_path = normalize_library_path(path);
        if !(1..=4096).contains(&n) || !std::path::Path::new(&load_path).is_absolute() {
            return Err("Spatial renderer needs absolute DLL path and valid frames".into());
        }
        let wide: Vec<u16> = load_path.encode_utf16().chain(Some(0)).collect();
        unsafe {
            let module = LoadLibraryExW(wide.as_ptr(), std::ptr::null_mut(), 0x1100);
            if module.is_null() {
                let os_err = std::io::Error::last_os_error();
                return Err(format!(
                    "Spatial renderer DLL load failed for '{load_path}': {os_err}"
                ));
            }
            let owned = Module(module);
            let symbol = |name: &[u8]| -> Result<*mut c_void, String> {
                let p = GetProcAddress(module, name.as_ptr().cast());
                if p.is_null() {
                    Err("Spatial renderer export missing".into())
                } else {
                    Ok(p)
                }
            };
            (|| -> Result<Self, String> {
                let abi: unsafe extern "C" fn() -> u32 =
                    std::mem::transmute(symbol(b"nsp_spatial_abi\0")?);
                if abi() != 1 {
                    return Err("Spatial renderer ABI mismatch".into());
                }
                let create: unsafe extern "C" fn() -> *mut c_void =
                    std::mem::transmute(symbol(b"nsp_spatial_create\0")?);
                let mut s = Self {
                    layout_code: code,
                    channels,
                    _module: owned,
                    handle: std::ptr::null_mut(),
                    n: n as usize,
                    last: None,
                    discontinuities: AtomicU64::new(0),
                    resync_count: AtomicU64::new(0),
                    process: std::mem::transmute::<
                        *mut c_void,
                        unsafe extern "C" fn(
                            *mut c_void,
                            u64,
                            u32,
                            u32,
                            *const u8,
                            *const u8,
                            *mut f32,
                        ) -> i32,
                    >(symbol(b"nsp_spatial_process\0")?),
                    flush: std::mem::transmute::<
                        *mut c_void,
                        unsafe extern "C" fn(*mut c_void, *mut f32, u32) -> i32,
                    >(symbol(b"nsp_spatial_flush\0")?),
                    destroy: std::mem::transmute::<*mut c_void, unsafe extern "C" fn(*mut c_void)>(
                        symbol(b"nsp_spatial_destroy\0")?,
                    ),
                    error: std::mem::transmute::<*mut c_void, unsafe extern "C" fn() -> *const i8>(
                        symbol(b"nsp_spatial_error\0")?,
                    ),
                };
                s.handle = if code == 714 {
                    create()
                } else {
                    let create_layout: unsafe extern "C" fn(u32) -> *mut c_void =
                        std::mem::transmute(symbol(b"nsp_spatial_create_layout\0")?);
                    create_layout(code)
                };
                if s.handle.is_null() {
                    return Err(s.message());
                }
                Ok(s)
            })()
        }
    }
    fn message(&self) -> String {
        unsafe {
            CStr::from_ptr((self.error)())
                .to_string_lossy()
                .into_owned()
        }
    }
    pub fn discontinuities(&self) -> u64 {
        self.discontinuities.load(Ordering::Relaxed)
    }
    pub fn resync_count(&self) -> u64 {
        self.resync_count.load(Ordering::Relaxed)
    }
    /// LIRA writes interleaved PCM directly into the caller's owned output pool.
    pub fn process_into(
        &mut self,
        seq: u64,
        count: usize,
        data: &[u8],
        output: &mut [f32],
    ) -> Result<(), String> {
        if output.len() != self.n * self.channels {
            return Err("Invalid LIRA output length".into());
        }
        let input = CaptureInput::new(data, count, self.n).map_err(str::to_string)?;
        let discontinuity = self.last.is_some_and(|v| v.checked_add(1) != Some(seq));
        if discontinuity {
            self.discontinuities.fetch_add(1, Ordering::Relaxed);
        }
        for slot in 0..count {
            input.property(slot).map_err(str::to_string)?;
            for bytes in input.pcm_bytes(slot).as_chunks::<4>().0 {
                if !f32::from_le_bytes(*bytes).is_finite() {
                    return Err("Nonfinite PCM".into());
                }
            }
        }
        if unsafe {
            (self.process)(
                self.handle,
                seq,
                count as u32,
                self.n as u32,
                data.as_ptr(),
                data[count * 32..].as_ptr(),
                output.as_mut_ptr(),
            )
        } != 0
        {
            return Err(self.message());
        }
        if !output.iter().all(|s| s.is_finite()) {
            return Err("Nonfinite rendered output".into());
        }
        if discontinuity {
            self.resync_count.fetch_add(1, Ordering::Relaxed);
        }
        self.last = Some(seq);
        Ok(())
    }
    pub fn finish(&mut self) -> Result<Vec<f32>, String> {
        let mut tail = vec![0.; 512 * self.channels];
        let frames = unsafe { (self.flush)(self.handle, tail.as_mut_ptr(), 512) };
        if frames < 0 {
            return Err(self.message());
        }
        tail.truncate(frames as usize * self.channels);
        Ok(tail)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    unsafe extern "C" fn stub_process(
        _handle: *mut c_void,
        _seq: u64,
        _count: u32,
        frames: u32,
        _props: *const u8,
        pcm: *const u8,
        out: *mut f32,
    ) -> i32 {
        let frames = frames as usize;
        let channels = 12usize;
        let input = unsafe { std::slice::from_raw_parts(pcm.cast::<f32>(), frames) };
        let output = unsafe { std::slice::from_raw_parts_mut(out, frames * channels) };
        for frame in 0..frames {
            for ch in 0..channels {
                output[frame * channels + ch] = input[frame];
            }
        }
        0
    }

    unsafe extern "C" fn stub_flush(_handle: *mut c_void, _out: *mut f32, _cap: u32) -> i32 {
        0
    }

    unsafe extern "C" fn stub_destroy(_handle: *mut c_void) {}

    unsafe extern "C" fn stub_error() -> *const c_char {
        c"stub spatial error".as_ptr()
    }

    fn stub_spatial(n: usize) -> Spatial {
        Spatial {
            layout_code: 714,
            channels: 12,
            _module: Module(std::ptr::null_mut()),
            handle: std::ptr::null_mut(),
            n,
            last: None,
            discontinuities: AtomicU64::new(0),
            resync_count: AtomicU64::new(0),
            process: stub_process,
            flush: stub_flush,
            destroy: stub_destroy,
            error: stub_error,
        }
    }

    fn make_packet(n: usize, sample: f32) -> Vec<u8> {
        let mut bytes = Vec::with_capacity(32 + n * 4);
        for field in [1u32, n as u32, 2u32, 0u32] {
            bytes.extend(field.to_le_bytes());
        }
        for field in [0.0f32, 0.0, 0.0, 1.0] {
            bytes.extend(field.to_le_bytes());
        }
        for _ in 0..n {
            bytes.extend(sample.to_le_bytes());
        }
        bytes
    }

    #[test]
    fn spatial_resyncs_across_single_sequence_gap_with_bounded_concealment() {
        let mut spatial = stub_spatial(480);
        let packet = make_packet(480, 0.5);
        let mut output = vec![0.0f32; 480 * 12];

        for seq in (0u64..10).chain(11u64..=30) {
            spatial
                .process_into(seq, 1, &packet, &mut output)
                .unwrap_or_else(|e| panic!("seq {seq} should recover cleanly: {e}"));
            assert!(output.iter().all(|s| s.is_finite()));
            assert!((output[0] - 0.5).abs() < 1e-6);
            assert!((output[479 * 12] - 0.5).abs() < 1e-6);
        }
        assert_eq!(spatial.discontinuities(), 1);
        assert_eq!(spatial.resync_count(), 1);
    }

    #[test]
    fn spatial_rejects_nonfinite_pcm_as_fatal_error() {
        let mut spatial = stub_spatial(480);
        let bad = make_packet(480, f32::NAN);
        let mut output = vec![0.0f32; 480 * 12];
        let err = spatial.process_into(0, 1, &bad, &mut output).unwrap_err();
        assert!(err.contains("Nonfinite"));
    }

    unsafe extern "C" fn failing_process(
        _handle: *mut c_void,
        _seq: u64,
        _count: u32,
        _frames: u32,
        _props: *const u8,
        _pcm: *const u8,
        _out: *mut f32,
    ) -> i32 {
        -1
    }

    #[test]
    fn spatial_does_not_increment_resync_count_when_recovery_fails() {
        let mut spatial = stub_spatial(480);
        let good = make_packet(480, 0.5);
        let mut output = vec![0.0f32; 480 * 12];
        spatial.process_into(0, 1, &good, &mut output).unwrap();

        // Simulate renderer failure on a skipped sequence.
        spatial.process = failing_process;
        let err = spatial.process_into(2, 1, &good, &mut output).unwrap_err();
        assert!(err.contains("stub spatial error"));
        assert_eq!(spatial.discontinuities(), 1);
        assert_eq!(spatial.resync_count(), 0);
        assert_eq!(spatial.last, Some(0));
    }

    fn make_sine_packet(n: usize, seq: u64, gain: f32, flags: u32) -> Vec<u8> {
        let mut bytes = Vec::with_capacity(32 + n * 4);
        for field in [1u32, n as u32, 1u32, flags] {
            bytes.extend(field.to_le_bytes());
        }
        for field in [0.3f32, 0.6, -0.8, gain] {
            bytes.extend(field.to_le_bytes());
        }
        for frame in 0..n {
            let phase = (seq as usize * n + frame) as f32 * 0.03;
            let sample = 0.25 * phase.sin();
            bytes.extend(sample.to_le_bytes());
        }
        bytes
    }

    fn real_spatial_renderer_path() -> Option<std::path::PathBuf> {
        if let Ok(path) = std::env::var("NSP_SPATIAL_RENDERER_DLL") {
            let p = std::path::PathBuf::from(path);
            if p.is_file() {
                return Some(p);
            }
        }
        let manifest_dir = std::path::PathBuf::from(env!("CARGO_MANIFEST_DIR"));
        let root = manifest_dir.parent()?.parent()?;
        let candidate = root
            .join("build")
            .join("backend-relocation-20261022")
            .join("lira")
            .join("NSP.SpatialRenderer.dll");
        candidate.is_file().then_some(candidate)
    }

    #[test]
    fn spatial_load_failure_reports_path_and_os_error() {
        let missing = std::env::temp_dir().join("nsp-missing-spatial-renderer-nonexistent.dll");
        let missing_str = missing.to_str().expect("temp path must be UTF-8");
        let err = Spatial::new_layout(480, missing_str, 714)
            .err()
            .expect("loading missing DLL must fail");
        assert!(
            err.contains("Spatial renderer DLL load failed"),
            "unexpected error: {err}"
        );
        let expected_path = normalize_library_path(missing_str);
        assert!(
            err.contains(&expected_path),
            "error should contain attempted absolute path '{expected_path}': {err}"
        );
        assert!(
            err.contains("(os error") || err.contains("code "),
            "error should include OS error details: {err}"
        );
    }

    #[test]
    fn spatial_real_renderer_recovers_from_gap_and_rejects_fatal_inputs() {
        let Some(dll_path) = real_spatial_renderer_path() else {
            assert!(
                std::env::var_os("CI").is_none(),
                "NSP.SpatialRenderer.dll must be built before running CI croksor tests"
            );
            return;
        };
        #[cfg(windows)]
        if std::env::var_os("NSP_SPATIAL_RENDERER_DLL").is_none() {
            let dir = dll_path
                .parent()
                .expect("renderer DLL must have parent dir");
            for runtime in ["libc++.dll", "libunwind.dll"] {
                assert!(
                    dir.join(runtime).is_file(),
                    "missing sibling runtime {runtime} beside {}",
                    dll_path.display()
                );
            }
        }
        let path_str = dll_path.to_str().expect("renderer path must be UTF-8");

        // 1. Consecutive packets -> skip one packet -> subsequent consecutive packets -> flush.
        let mut spatial =
            Spatial::new_layout(480, path_str, 714).expect("real spatial renderer should load");
        let mut output = vec![0.0f32; 480 * 12];
        let mut post_gap_energy = 0.0f32;
        for seq in (0u64..4).chain(5u64..=10) {
            let packet = make_sine_packet(480, seq, 0.5, 7);
            spatial
                .process_into(seq, 1, &packet, &mut output)
                .unwrap_or_else(|e| panic!("real renderer seq {seq} should succeed: {e}"));
            assert!(output.iter().all(|s| s.is_finite()));
            if seq == 5 {
                // Fade-in starts at exact zero on the first frame after resync.
                assert!(output[..12].iter().all(|&s| s == 0.0));
                assert_eq!(spatial.discontinuities(), 1);
                assert_eq!(spatial.resync_count(), 1);
            }
            if seq >= 7 {
                // After the 512-frame inherent delay, rendered output must carry non-zero energy.
                post_gap_energy += output.iter().map(|s| s.abs()).sum::<f32>();
            }
        }
        assert!(
            post_gap_energy > 0.1,
            "expected non-zero rendered energy after discontinuity recovery, got {post_gap_energy}"
        );
        assert_eq!(spatial.discontinuities(), 1);
        assert_eq!(spatial.resync_count(), 1);
        let tail = spatial
            .finish()
            .expect("flush should succeed after recoverable discontinuity");
        assert_eq!(tail.len(), 512 * 12);
        assert!(tail.iter().all(|s| s.is_finite()));

        // 1b. Refreshed post-gap metadata fades in smoothly starting at frame 32 of the
        //     post-gap block (after 512 frames of reset priming), while unrefreshed flags == 0
        //     slots stay silent across a dropped packet (lost mute regression).
        let mut refreshed =
            Spatial::new_layout(480, path_str, 714).expect("real spatial renderer should load");
        let make_fl_packet = |frames: usize, id: u32, flags: u32, gain: f32| -> Vec<u8> {
            let mut bytes = Vec::with_capacity(32 + frames * 4);
            for field in [id, frames as u32, 2u32, flags] {
                bytes.extend(field.to_le_bytes());
            }
            for field in [0.0f32, 0.0, 0.0, gain] {
                bytes.extend(field.to_le_bytes());
            }
            for _ in 0..frames {
                bytes.extend(0.8f32.to_le_bytes());
            }
            bytes
        };
        let init_pkt = make_fl_packet(480, 1, 3, 0.5);
        let cont_pkt = make_fl_packet(480, 1, 0, 0.0);
        for seq in (0u64..4).chain(5u64..=8) {
            let pkt = if seq == 0 || seq == 5 {
                &init_pkt
            } else {
                &cont_pkt
            };
            refreshed
                .process_into(seq, 1, pkt, &mut output)
                .unwrap_or_else(|e| panic!("refreshed seq {seq} should succeed: {e}"));
            assert!(output.iter().all(|s| s.is_finite()));
            if seq == 5 {
                assert!(output.iter().all(|&s| s == 0.0));
            } else if seq == 6 {
                // Frames 0..32 are priming silence, frame 32 is faded by 0/64, and frames 33..96
                // ramp linearly by (f - 32) / 64 toward the steady 0.4 FL level.
                for frame in 0..=32 {
                    assert_eq!(output[frame * 12], 0.0);
                }
                for k in 0..64 {
                    let expected = 0.4 * (k as f32 / 64.0);
                    let got = output[(32 + k) * 12];
                    assert!(
                        (got - expected).abs() < 1e-5,
                        "frame {} expected {expected}, got {got}",
                        32 + k
                    );
                }
                assert!((output[96 * 12] - 0.4).abs() < 1e-5);
            } else if seq >= 7 {
                assert!((output[0] - 0.4).abs() < 1e-5);
                assert!((output[479 * 12] - 0.4).abs() < 1e-5);
            }
        }
        assert_eq!(refreshed.discontinuities(), 1);
        assert_eq!(refreshed.resync_count(), 1);

        // 1c. Lost mute regression: dropping seq 1 (flags=2, gain=0) must not revive seq 0's
        //     gain=0.5 on unrefreshed seq 2..4 (flags=0).
        let mut lost_mute =
            Spatial::new_layout(512, path_str, 714).expect("real spatial renderer should load");
        let mut out512 = vec![0.0f32; 512 * 12];
        let mute_seq0 = make_fl_packet(512, 42, 3, 0.5);
        let mute_cont = make_fl_packet(512, 42, 0, 0.0);
        lost_mute
            .process_into(0, 1, &mute_seq0, &mut out512)
            .expect("lost mute seq 0 should succeed");
        for seq in 2u64..=4 {
            lost_mute
                .process_into(seq, 1, &mute_cont, &mut out512)
                .unwrap_or_else(|e| panic!("lost mute seq {seq} should succeed: {e}"));
            assert!(
                out512.iter().all(|&s| s == 0.0),
                "lost mute seq {seq} revived stale pre-gap gain"
            );
        }
        assert_eq!(out512[128 * 12], 0.0);
        assert_eq!(lost_mute.discontinuities(), 1);
        assert_eq!(lost_mute.resync_count(), 1);

        // 2. Truly invalid input (negative gain) on a discontinuity must fail fatally in C++
        //    without incrementing resync_count, and must latch r->failed = true.
        let mut fatal_spatial =
            Spatial::new_layout(480, path_str, 714).expect("real spatial renderer should load");
        let good = make_sine_packet(480, 0, 0.5, 7);
        fatal_spatial
            .process_into(0, 1, &good, &mut output)
            .expect("initial packet should succeed");
        let bad_gain = make_sine_packet(480, 2, -1.0, 7);
        let err = fatal_spatial
            .process_into(2, 1, &bad_gain, &mut output)
            .expect_err("negative gain must fail fatally in real renderer");
        assert!(!err.is_empty());
        assert_eq!(fatal_spatial.discontinuities(), 1);
        assert_eq!(fatal_spatial.resync_count(), 0);
        // Subsequent valid packet and flush must also fail because r->failed is latched.
        let next_good = make_sine_packet(480, 3, 0.5, 7);
        assert!(
            fatal_spatial
                .process_into(3, 1, &next_good, &mut output)
                .is_err()
        );
        assert!(fatal_spatial.finish().is_err());

        // 3. Nonfinite PCM on a discontinuity must fail before resync_count increments.
        let mut nan_spatial =
            Spatial::new_layout(480, path_str, 714).expect("real spatial renderer should load");
        nan_spatial
            .process_into(0, 1, &good, &mut output)
            .expect("initial packet should succeed");
        let bad_pcm = make_packet(480, f32::NAN);
        let err = nan_spatial
            .process_into(2, 1, &bad_pcm, &mut output)
            .expect_err("nonfinite PCM must fail fatally");
        assert!(err.contains("Nonfinite"));
        assert_eq!(nan_spatial.discontinuities(), 1);
        assert_eq!(nan_spatial.resync_count(), 0);
    }
}
