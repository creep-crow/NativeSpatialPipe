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
impl Spatial {
    pub fn new(n: u32, path: &str) -> Result<Self, String> {
        Self::new_layout(n, path, 714)
    }
    pub fn new_layout(n: u32, path: &str, code: u32) -> Result<Self, String> {
        let channels = crate::layouts::get(code)?.labels.len();
        if !(1..=4096).contains(&n) || !std::path::Path::new(path).is_absolute() {
            return Err("Spatial renderer needs absolute DLL path and valid frames".into());
        }
        let wide: Vec<u16> = path.encode_utf16().chain(Some(0)).collect();
        unsafe {
            let module = LoadLibraryExW(wide.as_ptr(), std::ptr::null_mut(), 0x1100);
            if module.is_null() {
                return Err("Spatial renderer DLL load failed".into());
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
            self.resync_count.fetch_add(1, Ordering::Relaxed);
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
            let fade = self.n.min(64);
            for frame in 0..fade {
                let gain = frame as f32 / fade as f32;
                let base = frame * self.channels;
                for sample in &mut output[base..base + self.channels] {
                    *sample *= gain;
                }
            }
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
            if seq == 11 {
                // Fade-in starts at 0.0 and reaches full amplitude well within 1 block (<= 20 ms).
                assert_eq!(output[0], 0.0);
                assert!((output[64 * 12] - 0.5).abs() < 1e-6);
            } else {
                assert!((output[0] - 0.5).abs() < 1e-6);
                assert!((output[479 * 12] - 0.5).abs() < 1e-6);
            }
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
}
