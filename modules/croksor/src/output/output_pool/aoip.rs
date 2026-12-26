//! Opt-in in-process Inferno backend. Control configuration crosses the ABI;
//! PCM ownership stays inside Rust from DSP through packet encoding.
use super::{
    Block,
    aoip_source::{Adapter, Message, Metrics, PrepareError, Publisher},
};
use inferno_aoip::device_server::{DeviceServer, PacketSource, PacketSourceError, Settings};
use std::{
    collections::BTreeMap,
    net::Ipv4Addr,
    sync::{
        Arc, Mutex, Weak,
        atomic::{AtomicBool, Ordering},
        mpsc,
    },
    thread::{self, JoinHandle},
    time::{Duration, Instant},
};

#[cfg(windows)]
mod mmcss {
    use super::Metrics;
    use std::{
        ffi::c_void,
        marker::PhantomData,
        rc::Rc,
        sync::{Arc, atomic::Ordering},
    };

    #[link(name = "avrt")]
    unsafe extern "system" {
        fn AvSetMmThreadCharacteristicsW(name: *const u16, index: *mut u32) -> *mut c_void;
        fn AvSetMmThreadPriority(handle: *mut c_void, priority: i32) -> i32;
        fn AvRevertMmThreadCharacteristics(handle: *mut c_void) -> i32;
    }

    pub struct Guard {
        handle: *mut c_void,
        metrics: Arc<Metrics>,
        _thread: PhantomData<Rc<()>>,
    }

    impl Guard {
        pub fn enter(metrics: Arc<Metrics>) -> Self {
            let name: Vec<u16> = "Pro Audio\0".encode_utf16().collect();
            let mut index = 0u32;
            let handle = unsafe { AvSetMmThreadCharacteristicsW(name.as_ptr(), &mut index) };
            let registered = !handle.is_null();
            if registered {
                let _ = unsafe { AvSetMmThreadPriority(handle, 1) };
            }
            metrics
                .mmcss_registered
                .store(registered, Ordering::Release);
            Self {
                handle,
                metrics,
                _thread: PhantomData,
            }
        }
    }

    impl Drop for Guard {
        fn drop(&mut self) {
            if !self.handle.is_null() {
                let reverted = unsafe { AvRevertMmThreadCharacteristics(self.handle) } != 0;
                self.metrics
                    .mmcss_reverted
                    .store(reverted, Ordering::Release);
                self.handle = std::ptr::null_mut();
            }
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct NativeConfig {
    pub size: u32,
    pub version: u32,
    pub interface_ip: [u8; 4],
    pub master_ip: [u8; 4],
    pub mac: [u8; 12],
    pub name: [u8; 32],
    pub prebuffer_frames: u32,
    pub tx_latency_us: u32,
    pub frames_per_packet: u32,
}
#[derive(Clone, PartialEq, Eq)]
pub struct Config {
    pub interface_ip: Ipv4Addr,
    pub master_ip: Ipv4Addr,
    pub mac: String,
    pub name: String,
    pub prebuffer_frames: usize,
    pub tx_latency_us: u32,
    pub frames_per_packet: u32,
}
impl Config {
    pub fn from_native(n: NativeConfig) -> Result<Self, String> {
        if n.size as usize != std::mem::size_of::<NativeConfig>() || n.version != 2 {
            return Err("AoIP configuration ABI version/size".into());
        }
        let end = n
            .name
            .iter()
            .position(|b| *b == 0)
            .ok_or("AoIP name not terminated")?;
        let c = Self {
            interface_ip: Ipv4Addr::from(n.interface_ip),
            master_ip: Ipv4Addr::from(n.master_ip),
            mac: String::from_utf8(n.mac.to_vec()).map_err(|e| e.to_string())?,
            name: String::from_utf8(n.name[..end].to_vec()).map_err(|e| e.to_string())?,
            prebuffer_frames: n.prebuffer_frames as usize,
            tx_latency_us: n.tx_latency_us,
            frames_per_packet: n.frames_per_packet,
        };
        if c.mac.len() != 12
            || !c.mac.bytes().all(|b| b.is_ascii_hexdigit())
            || c.name.is_empty()
            || c.name.len() > 31
            || !c.name.bytes().all(|b| (32..=126).contains(&b))
            || c.interface_ip.is_unspecified()
            || c.interface_ip.is_multicast()
            || c.interface_ip.is_loopback()
            || c.master_ip.is_multicast()
            || !(32..=4800).contains(&c.prebuffer_frames)
            || !(250..=100000).contains(&c.tx_latency_us)
            || (c.frames_per_packet != 0 && !(2..=256).contains(&c.frames_per_packet))
        {
            return Err("Invalid AoIP interface/master/MAC/name/prebuffer".into());
        }
        Ok(c)
    }
}
struct NativeSource(Adapter);
#[cfg(test)]
mod config_tests {
    use super::*;
    #[test]
    fn versioned_json_settings_are_validated_before_starting_network() {
        let mut n = NativeConfig {
            size: std::mem::size_of::<NativeConfig>() as u32,
            version: 2,
            interface_ip: [192, 168, 50, 1],
            master_ip: [192, 168, 50, 2],
            mac: *b"f0d7afd04b1d",
            name: [0; 32],
            prebuffer_frames: 960,
            tx_latency_us: 1200,
            frames_per_packet: 0,
        };
        n.name[..3].copy_from_slice(b"NSP");
        n.prebuffer_frames = 64;
        assert_eq!(std::mem::size_of::<NativeConfig>(), 72);
        let c = Config::from_native(n).unwrap();
        assert_eq!(c.prebuffer_frames, 64);
        assert_eq!(c.tx_latency_us, 1200);
        assert_eq!(c.frames_per_packet, 0);
        n.master_ip = [0; 4];
        assert!(Config::from_native(n).unwrap().master_ip.is_unspecified());
        n.prebuffer_frames = 31;
        assert!(Config::from_native(n).is_err());
        n.prebuffer_frames = 64;
        n.frames_per_packet = 1;
        assert!(Config::from_native(n).is_err());
        n.frames_per_packet = 257;
        assert!(Config::from_native(n).is_err());
        n.frames_per_packet = 32;
        n.tx_latency_us = 100001;
        assert!(Config::from_native(n).is_err());
        n.tx_latency_us = 4000;
        n.version = 1;
        assert!(Config::from_native(n).is_err());
    }
}
impl PacketSource for NativeSource {
    fn poll(&mut self) {
        self.0.poll();
    }
    fn prepare(
        &mut self,
        flow: usize,
        timestamp: u64,
        frames: usize,
        channels: &[Option<usize>],
        bytes: usize,
        payload: &mut [u8],
    ) -> Result<bool, PacketSourceError> {
        self.0
            .prepare(flow, timestamp, frames, channels, bytes, payload)
            .map_err(|err| match err {
                PrepareError::Recoverable(msg) => PacketSourceError::Recoverable(msg),
                PrepareError::InvalidConfiguration(msg) => {
                    PacketSourceError::InvalidConfiguration(msg)
                }
            })
    }
    fn commit(&mut self, flow: usize) {
        self.0.commit(flow);
    }
    fn remove(&mut self, flow: usize) {
        self.0.remove(flow);
    }
}
struct Runtime {
    publisher: Publisher,
    stop: Arc<AtomicBool>,
    thread: Option<JoinHandle<()>>,
    config: Config,
    channels: usize,
    active: AtomicBool,
}
impl Runtime {
    pub fn start(config: Config, channels: usize) -> Result<Self, String> {
        let key = config.clone();
        let (tx, rx) = mpsc::sync_channel(32);
        let metrics = Arc::new(Metrics::default());
        let source = Adapter::new(channels, 32, config.prebuffer_frames, rx, metrics.clone())?;
        let stop = Arc::new(AtomicBool::new(false));
        let worker_stop = stop.clone();
        let worker_metrics = metrics.clone();
        let (ready_tx, ready_rx) = mpsc::sync_channel(1);
        let worker = thread::Builder::new()
            .name("NSP AoIP control".into())
            .spawn(move || {
                #[cfg(windows)]
                let _mmcss = mmcss::Guard::enter(worker_metrics.clone());
                let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                    let runtime = tokio::runtime::Builder::new_current_thread()
                        .enable_all()
                        .build()
                        .unwrap();
                    runtime.block_on(async move {
                        let mut map = BTreeMap::new();
                        let master = if config.master_ip.is_unspecified() {
                            String::new()
                        } else {
                            config.master_ip.to_string()
                        };
                        map.insert(
                            "CLOCK_PATH".into(),
                            format!("{},{master},{}", config.interface_ip, config.mac),
                        );
                        map.insert("NAME".into(), config.name);
                        map.insert("ALT_PORT".into(), "18000".into());
                        map.insert("PROCESS_ID".into(), "2".into());
                        map.insert(
                            "TX_LATENCY_NS".into(),
                            (config.tx_latency_us * 1000).to_string(),
                        );
                        map.insert(
                            "TX_FRAMES_PER_PACKET".into(),
                            config.frames_per_packet.to_string(),
                        );
                        let mut settings = Settings::new(
                            "NSP Native AoIP",
                            "NSPNative",
                            Some(config.interface_ip),
                            &map,
                        );
                        settings.make_tx_channels(channels);
                        settings.make_rx_channels(0);
                        let mut server = DeviceServer::start(settings).await;
                        server
                            .transmit_packet_source(Box::new(NativeSource(source)))
                            .await;
                        let _ = ready_tx.send(());
                        while !worker_stop.load(Ordering::Acquire) {
                            tokio::time::sleep(Duration::from_millis(2)).await;
                        }
                        server.shutdown().await;
                    });
                }));
                if result.is_err() {
                    worker_metrics.fail(6);
                }
            })
            .map_err(|e| e.to_string())?;
        let out = Self {
            publisher: Publisher { tx, metrics },
            stop,
            thread: Some(worker),
            config: key,
            channels,
            active: AtomicBool::new(false),
        };
        if ready_rx.recv_timeout(Duration::from_secs(15)).is_err() {
            // Retain/join the owning runtime on all startup failures.
            out.stop.store(true, Ordering::Release);
            return Err("AoIP control startup failed; inspect ports and PTP log".into());
        }
        Ok(out)
    }
    pub fn publish(
        &self,
        block: Box<Block>,
        first: u64,
        frames: usize,
        tail: bool,
    ) -> Result<(), String> {
        self.publisher.publish(first, frames, tail, block)
    }
    pub fn finish(&self) -> Result<(), String> {
        let deadline = Instant::now() + Duration::from_secs(3);
        loop {
            match self.publisher.tx.try_send(Message::Finish) {
                Ok(()) => break,
                Err(mpsc::TrySendError::Full(_)) if Instant::now() < deadline => {
                    thread::sleep(Duration::from_millis(2))
                }
                Err(_) => return Err("AoIP EOF handoff failed".into()),
            }
        }
        while !self.publisher.metrics.drained.load(Ordering::Acquire) && Instant::now() < deadline {
            if self.publisher.metrics.fault.load(Ordering::Acquire) != 0 {
                break;
            }
            thread::sleep(Duration::from_millis(2));
        }
        let m = &self.publisher.metrics;
        if m.fault.load(Ordering::Acquire) != 0 {
            return Err(format!(
                "AoIP source fault {}",
                m.fault.load(Ordering::Acquire)
            ));
        }
        if !m.drained.load(Ordering::Acquire) {
            return Err("AoIP EOF drain timed out (PTP or receiver unavailable)".into());
        }
        Ok(())
    }
    pub fn metrics(&self) -> Arc<Metrics> {
        self.publisher.metrics.clone()
    }
}
impl Drop for Runtime {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Release);
        if let Some(worker) = self.thread.take() {
            let _ = worker.join();
        }
    }
}

static RESIDENT: Mutex<Weak<Runtime>> = Mutex::new(Weak::new());
fn resident(config: Config, channels: usize) -> Result<Arc<Runtime>, String> {
    let mut guard = RESIDENT.lock().map_err(|_| "AoIP resident lock poisoned")?;
    if let Some(runtime) = guard.upgrade() {
        if runtime.config != config || runtime.channels != channels {
            return Err(
                "AoIP standby configuration differs; restart FSA to apply network/layout changes"
                    .into(),
            );
        }
        return Ok(runtime);
    }
    let runtime = Arc::new(Runtime::start(config, channels)?);
    *guard = Arc::downgrade(&runtime);
    Ok(runtime)
}
pub struct Output {
    runtime: Arc<Runtime>,
}
impl Output {
    pub fn start(config: Config, channels: usize) -> Result<Self, String> {
        let runtime = resident(config, channels)?;
        if runtime
            .active
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return Err("AoIP PCM source already attached".into());
        }
        if runtime.publisher.send_reset().is_err() {
            runtime.active.store(false, Ordering::Release);
            return Err("AoIP source reset handoff failed".into());
        }
        Ok(Self { runtime })
    }
    pub fn publish(
        &self,
        block: Box<Block>,
        first: u64,
        frames: usize,
        tail: bool,
    ) -> Result<(), String> {
        self.runtime.publish(block, first, frames, tail)
    }
    pub fn finish(&self) -> Result<(), String> {
        self.runtime.finish()
    }
    pub fn metrics(&self) -> Arc<Metrics> {
        self.runtime.metrics()
    }
}
impl Drop for Output {
    fn drop(&mut self) {
        self.runtime.active.store(false, Ordering::Release);
    }
}
struct Standby {
    _runtime: Arc<Runtime>,
}
struct RouteSession {
    runtime: Arc<Runtime>,
    router: super::output_route::Router,
}
impl Drop for RouteSession {
    fn drop(&mut self) {
        self.runtime.active.store(false, Ordering::Release);
    }
}
pub struct RoutedOutput {
    session: Arc<RouteSession>,
    source: usize,
}
impl RoutedOutput {
    pub unsafe fn attach(
        handle: *const std::ffi::c_void,
        source: usize,
        channels: usize,
        budget: usize,
    ) -> Result<Self, String> {
        if handle.is_null() || source >= 4 {
            return Err("Invalid output route handle/source".into());
        }
        let session = unsafe { &*handle.cast::<Arc<RouteSession>>() }.clone();
        if session.runtime.channels != channels {
            return Err("Output route channel mismatch".into());
        }
        if session.runtime.config.prebuffer_frames > budget {
            return Err("Output route prebuffer exceeds source pool".into());
        }
        Ok(Self { session, source })
    }
    pub fn publish(
        &self,
        block: Box<Block>,
        first: u64,
        frames: usize,
        tail: bool,
    ) -> Result<(), String> {
        self.session
            .router
            .publish(self.source, first, frames, tail, block)
    }
    pub fn finish(&self) -> Result<(), String> {
        if self.session.router.finish_source(self.source) {
            self.session.runtime.finish()
        } else {
            Ok(())
        }
    }
    pub fn metrics(&self) -> Arc<Metrics> {
        self.session.runtime.metrics()
    }
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_aoip_route_create(
    config: *const NativeConfig,
    channels: u32,
) -> *mut std::ffi::c_void {
    std::panic::catch_unwind(|| {
        if config.is_null() {
            return std::ptr::null_mut();
        }
        let Ok(runtime) =
            Config::from_native(unsafe { *config }).and_then(|c| resident(c, channels as usize))
        else {
            return std::ptr::null_mut();
        };
        if runtime
            .active
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return std::ptr::null_mut();
        }
        if runtime.publisher.send_reset().is_err() {
            runtime.active.store(false, Ordering::Release);
            return std::ptr::null_mut();
        }
        let router = super::output_route::Router::new(Publisher {
            tx: runtime.publisher.tx.clone(),
            metrics: runtime.metrics(),
        });
        Box::into_raw(Box::new(Arc::new(RouteSession { runtime, router }))).cast()
    })
    .unwrap_or(std::ptr::null_mut())
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_aoip_route_select(
    handle: *const std::ffi::c_void,
    source: u32,
) -> i32 {
    if handle.is_null() || (source >= 4 && source != u32::MAX) {
        return -1;
    }
    std::panic::catch_unwind(|| {
        let s = unsafe { &*handle.cast::<Arc<RouteSession>>() };
        s.router
            .select(if source == u32::MAX {
                None
            } else {
                Some(source as usize)
            })
            .map_or(-1, |_| 0)
    })
    .unwrap_or(-1)
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_aoip_route_destroy(handle: *mut std::ffi::c_void) {
    if !handle.is_null() {
        unsafe {
            drop(Box::from_raw(handle.cast::<Arc<RouteSession>>()));
        }
    }
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_aoip_standby_create(
    config: *const NativeConfig,
    channels: u32,
) -> *mut std::ffi::c_void {
    std::panic::catch_unwind(|| {
        if config.is_null() {
            return std::ptr::null_mut();
        }
        let result =
            Config::from_native(unsafe { *config }).and_then(|c| resident(c, channels as usize));
        match result {
            Ok(runtime) => Box::into_raw(Box::new(Standby { _runtime: runtime })).cast(),
            Err(_) => std::ptr::null_mut(),
        }
    })
    .unwrap_or(std::ptr::null_mut())
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_aoip_standby_destroy(handle: *mut std::ffi::c_void) {
    if !handle.is_null() {
        unsafe {
            drop(Box::from_raw(handle.cast::<Standby>()));
        }
    }
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_aoip_standby_status(
    handle: *const std::ffi::c_void,
    out: *mut u64,
) -> i32 {
    if handle.is_null() || out.is_null() {
        return -1;
    }
    let r = &unsafe { &*handle.cast::<Standby>() }._runtime;
    unsafe {
        super::aoip_source::write_standby_status_v1(
            &r.publisher.metrics,
            r.active.load(Ordering::Acquire),
            out,
        )
    }
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn nsp_aoip_standby_status_v2(
    handle: *const std::ffi::c_void,
    out: *mut u64,
    capacity: usize,
    written: *mut usize,
) -> i32 {
    if handle.is_null() {
        return -1;
    }
    let r = &unsafe { &*handle.cast::<Standby>() }._runtime;
    unsafe {
        super::aoip_source::write_standby_status_v2(
            &r.publisher.metrics,
            r.active.load(Ordering::Acquire),
            out,
            capacity,
            written,
        )
    }
}

#[cfg(test)]
mod loopback_recovery_tests {
    use super::super::output_route::Router;
    use super::*;
    use inferno_aoip::device_server::{KEEPALIVE_TIMEOUT_SECONDS, LoopbackTransmitterHarness};
    use std::net::UdpSocket;

    const CHANNELS: usize = 2;
    const FPP: usize = 32;
    const SAMPLE_RATE: u32 = 48_000;
    const PACKET_LEN: usize = 9 + FPP * CHANNELS * 3;
    const POOL_SIZE: usize = 16;

    fn make_pool() -> (mpsc::SyncSender<Box<Block>>, mpsc::Receiver<Box<Block>>) {
        let (free_tx, free_rx) = mpsc::sync_channel(POOL_SIZE);
        for _ in 0..POOL_SIZE {
            free_tx
                .send(Box::new(Block {
                    channels: CHANNELS,
                    data: vec![0.25; FPP * CHANNELS],
                    recycle: free_tx.clone(),
                }))
                .unwrap();
        }
        (free_tx, free_rx)
    }

    fn bind_loopback_peer() -> UdpSocket {
        let sock = UdpSocket::bind("127.0.0.1:0").unwrap();
        sock.set_read_timeout(Some(Duration::from_millis(200)))
            .unwrap();
        sock
    }

    fn recv_pcm_packet(peer: &UdpSocket) -> Vec<u8> {
        let mut buf = vec![0u8; 512];
        let n = peer
            .recv(&mut buf)
            .expect("expected loopback UDP AoIP packet");
        assert_eq!(n, PACKET_LEN);
        buf.truncate(n);
        buf[9..].to_vec()
    }

    fn count_returned_blocks(free_rx: &mpsc::Receiver<Box<Block>>) -> usize {
        let mut returned = 0usize;
        while free_rx.try_recv().is_ok() {
            returned += 1;
        }
        returned
    }

    #[test]
    fn loopback_router_select_recovers_unicast_and_multicast_after_nonfinite_fault() {
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        rt.block_on(async {
            let (tx, rx) = mpsc::sync_channel(32);
            let metrics = Arc::new(Metrics::default());
            let publisher = Publisher {
                tx,
                metrics: metrics.clone(),
            };
            let router = Router::new(publisher);
            let adapter = Adapter::new(CHANNELS, 16, FPP, rx, metrics.clone()).unwrap();
            let (_free_tx, free_rx) = make_pool();

            let mut harness = LoopbackTransmitterHarness::new(
                SAMPLE_RATE,
                CHANNELS,
                Box::new(NativeSource(adapter)),
            );
            let unicast_peer = bind_loopback_peer();
            let multicast_peer = bind_loopback_peer();
            let unicast_idx = harness
                .add_unicast_flow(
                    unicast_peer.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            let multicast_idx = harness
                .add_multicast_flow(
                    multicast_peer.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            let mut now = 0u64;
            harness.set_flow_next_ts(unicast_idx, now);
            harness.set_flow_next_ts(multicast_idx, now);

            // Register both flows on Adapter before streaming.
            harness.transmit(now);
            assert!(recv_pcm_packet(&unicast_peer).iter().all(|&b| b == 0));
            assert!(recv_pcm_packet(&multicast_peer).iter().all(|&b| b == 0));
            now += FPP as u64;

            // Pre-fault: select source 0 and verify 10 / 10 non-zero UDP packets on both flows.
            router.select(Some(0)).unwrap();
            let mut src0_frame = 0u64;
            for _ in 0..10 {
                let mut blk = free_rx.try_recv().unwrap();
                blk.data.fill(0.25);
                router.publish(0, src0_frame, FPP, false, blk).unwrap();
                src0_frame += FPP as u64;
                harness.transmit(now);
                let u_pcm = recv_pcm_packet(&unicast_peer);
                let m_pcm = recv_pcm_packet(&multicast_peer);
                assert_eq!(&u_pcm[..3], &[0x20, 0, 0]);
                assert_eq!(&m_pcm[..3], &[0x20, 0, 0]);
                now += FPP as u64;
            }
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

            // Fault window: inject a NonFinite block -> Fault 2, flows stay attached and emit silence.
            let mut bad = free_rx.try_recv().unwrap();
            bad.data.fill(0.25);
            bad.data[0] = f32::NAN;
            router.publish(0, src0_frame, FPP, false, bad).unwrap();
            for _ in 0..3 {
                harness.transmit(now);
                assert_eq!(metrics.fault.load(Ordering::Acquire), 2);
                assert_eq!(harness.flow_expired(unicast_idx), Some(false));
                assert_eq!(harness.flow_expired(multicast_idx), Some(false));
                let u_pcm = recv_pcm_packet(&unicast_peer);
                let m_pcm = recv_pcm_packet(&multicast_peer);
                assert!(u_pcm.iter().all(|&b| b == 0));
                assert!(m_pcm.iter().all(|&b| b == 0));
                now += FPP as u64;
            }

            // Calling scan_expired after recoverable fault must retain both flows.
            harness.scan_expired().await;
            assert!(harness.has_flow(unicast_idx));
            assert!(harness.has_flow(multicast_idx));
            assert_eq!(harness.flow_expired(unicast_idx), Some(false));
            assert_eq!(harness.flow_expired(multicast_idx), Some(false));

            // Recovery via Router::select(Some(1)): 10 / 10 unicast and 10 / 10 multicast UDP packets.
            router.select(Some(1)).unwrap();
            let mut src1_frame = 0u64;
            let mut unicast_recovered = 0usize;
            let mut multicast_recovered = 0usize;
            for _ in 0..10 {
                let mut blk = free_rx.try_recv().unwrap();
                blk.data.fill(0.5);
                router.publish(1, src1_frame, FPP, false, blk).unwrap();
                src1_frame += FPP as u64;
                harness.transmit(now);
                let u_pcm = recv_pcm_packet(&unicast_peer);
                let m_pcm = recv_pcm_packet(&multicast_peer);
                assert_eq!(&u_pcm[..3], &[0x40, 0, 0]);
                assert_eq!(&m_pcm[..3], &[0x40, 0, 0]);
                unicast_recovered += 1;
                multicast_recovered += 1;
                now += FPP as u64;
            }
            assert_eq!(unicast_recovered, 10);
            assert_eq!(multicast_recovered, 10);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

            // Unicast keepalive timeout still expires and removes unicast while retaining multicast.
            let future = Instant::now() + Duration::from_secs(KEEPALIVE_TIMEOUT_SECONDS as u64 + 1);
            harness.poll_keepalives(future);
            assert_eq!(harness.flow_expired(unicast_idx), Some(true));
            assert_eq!(harness.flow_expired(multicast_idx), Some(false));
            harness.scan_expired().await;
            assert!(!harness.has_flow(unicast_idx));
            assert!(harness.has_flow(multicast_idx));

            // Teardown and verify zero leaked blocks.
            harness.remove_all_flows();
            assert_eq!(count_returned_blocks(&free_rx), POOL_SIZE);
        });
    }

    #[test]
    fn loopback_send_reset_recovers_unicast_and_multicast_after_discontinuity_fault() {
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        rt.block_on(async {
            let (tx, rx) = mpsc::sync_channel(32);
            let metrics = Arc::new(Metrics::default());
            let publisher = Publisher {
                tx,
                metrics: metrics.clone(),
            };
            let adapter = Adapter::new(CHANNELS, 16, FPP, rx, metrics.clone()).unwrap();
            let (_free_tx, free_rx) = make_pool();

            let mut harness = LoopbackTransmitterHarness::new(
                SAMPLE_RATE,
                CHANNELS,
                Box::new(NativeSource(adapter)),
            );
            let unicast_peer = bind_loopback_peer();
            let multicast_peer = bind_loopback_peer();
            let unicast_idx = harness
                .add_unicast_flow(
                    unicast_peer.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            let multicast_idx = harness
                .add_multicast_flow(
                    multicast_peer.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            let mut now = 0u64;
            harness.set_flow_next_ts(unicast_idx, now);
            harness.set_flow_next_ts(multicast_idx, now);

            // Register both flows on Adapter before streaming.
            harness.transmit(now);
            assert!(recv_pcm_packet(&unicast_peer).iter().all(|&b| b == 0));
            assert!(recv_pcm_packet(&multicast_peer).iter().all(|&b| b == 0));
            now += FPP as u64;

            // Pre-fault: publish 10 contiguous blocks and verify 10 / 10 packets on both flows.
            let mut next_frame = 0u64;
            for _ in 0..10 {
                let mut blk = free_rx.try_recv().unwrap();
                blk.data.fill(0.25);
                publisher.publish(next_frame, FPP, false, blk).unwrap();
                next_frame += FPP as u64;
                harness.transmit(now);
                let u_pcm = recv_pcm_packet(&unicast_peer);
                let m_pcm = recv_pcm_packet(&multicast_peer);
                assert_eq!(&u_pcm[..3], &[0x20, 0, 0]);
                assert_eq!(&m_pcm[..3], &[0x20, 0, 0]);
                now += FPP as u64;
            }
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

            // Fault window: inject a discontinuous block -> Fault 2, flows stay attached and emit silence.
            let mut gap_blk = free_rx.try_recv().unwrap();
            gap_blk.data.fill(0.25);
            publisher
                .publish(next_frame + 5 * FPP as u64, FPP, false, gap_blk)
                .unwrap();
            for _ in 0..3 {
                harness.transmit(now);
                assert_eq!(metrics.fault.load(Ordering::Acquire), 2);
                assert_eq!(harness.flow_expired(unicast_idx), Some(false));
                assert_eq!(harness.flow_expired(multicast_idx), Some(false));
                let u_pcm = recv_pcm_packet(&unicast_peer);
                let m_pcm = recv_pcm_packet(&multicast_peer);
                assert!(u_pcm.iter().all(|&b| b == 0));
                assert!(m_pcm.iter().all(|&b| b == 0));
                now += FPP as u64;
            }

            // Calling scan_expired after recoverable fault must retain both flows.
            harness.scan_expired().await;
            assert!(harness.has_flow(unicast_idx));
            assert!(harness.has_flow(multicast_idx));
            assert_eq!(harness.flow_expired(unicast_idx), Some(false));
            assert_eq!(harness.flow_expired(multicast_idx), Some(false));

            // Recovery via Publisher::send_reset(): 10 / 10 unicast and 10 / 10 multicast UDP packets.
            publisher.send_reset().unwrap();
            let mut reset_frame = 0u64;
            let mut unicast_recovered = 0usize;
            let mut multicast_recovered = 0usize;
            for _ in 0..10 {
                let mut blk = free_rx.try_recv().unwrap();
                blk.data.fill(0.5);
                publisher.publish(reset_frame, FPP, false, blk).unwrap();
                reset_frame += FPP as u64;
                harness.transmit(now);
                let u_pcm = recv_pcm_packet(&unicast_peer);
                let m_pcm = recv_pcm_packet(&multicast_peer);
                assert_eq!(&u_pcm[..3], &[0x40, 0, 0]);
                assert_eq!(&m_pcm[..3], &[0x40, 0, 0]);
                unicast_recovered += 1;
                multicast_recovered += 1;
                now += FPP as u64;
            }
            assert_eq!(unicast_recovered, 10);
            assert_eq!(multicast_recovered, 10);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

            // Teardown and verify zero leaked blocks.
            harness.remove_all_flows();
            assert_eq!(count_returned_blocks(&free_rx), POOL_SIZE);
        });
    }

    #[test]
    fn loopback_empty_channel_update_pauses_first_flow_without_faulting_second_flow_across_resets()
    {
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        rt.block_on(async {
            let (tx, rx) = mpsc::sync_channel(32);
            let metrics = Arc::new(Metrics::default());
            let publisher = Publisher {
                tx,
                metrics: metrics.clone(),
            };
            let adapter = Adapter::new(CHANNELS, 16, FPP, rx, metrics.clone()).unwrap();
            let (_free_tx, free_rx) = make_pool();

            let mut harness = LoopbackTransmitterHarness::new(
                SAMPLE_RATE,
                CHANNELS,
                Box::new(NativeSource(adapter)),
            );
            let peer0 = bind_loopback_peer();
            peer0
                .set_read_timeout(Some(Duration::from_millis(30)))
                .unwrap();
            let peer1 = bind_loopback_peer();
            let flow0_idx = harness
                .add_unicast_flow(
                    peer0.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            let flow1_idx = harness
                .add_unicast_flow(
                    peer1.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            assert!(
                flow0_idx < flow1_idx,
                "flow 0 must be visited before flow 1 in transmit loop"
            );
            let flow0_handle = harness.flow_handle(flow0_idx).unwrap();
            let mut now = 0u64;
            harness.set_flow_next_ts(flow0_idx, now);
            harness.set_flow_next_ts(flow1_idx, now);

            // Register both flows on Adapter before pausing flow 0.
            harness.transmit(now);
            assert!(recv_pcm_packet(&peer0).iter().all(|&b| b == 0));
            assert!(recv_pcm_packet(&peer1).iter().all(|&b| b == 0));
            now += FPP as u64;

            // Transition flow 0 to a zero-channel update (paused) while flow 1 remains valid.
            harness.set_channels(flow0_handle, vec![]).await.unwrap();

            // Across 3 repetitions of send_reset + 2 good blocks, visiting paused flow 0 before
            // valid flow 1 must never trigger Fault 5, and flow 1 must receive non-zero audio.
            for rep in 0..3u64 {
                publisher.send_reset().unwrap();
                for blk_idx in 0..2u64 {
                    let mut blk = free_rx.try_recv().unwrap();
                    blk.data.fill(0.5);
                    publisher
                        .publish(blk_idx * FPP as u64, FPP, false, blk)
                        .unwrap();
                }
                for _ in 0..2 {
                    harness.transmit(now);
                    assert_eq!(
                        metrics.fault.load(Ordering::Acquire),
                        0,
                        "empty paused flow must not trigger Fault 5 on repetition {rep}"
                    );
                    assert_eq!(harness.flow_expired(flow0_idx), Some(false));
                    assert_eq!(harness.flow_expired(flow1_idx), Some(false));
                    assert!(
                        peer0.recv(&mut [0u8; 512]).is_err(),
                        "paused flow 0 must not send UDP packets"
                    );
                    let pcm1 = recv_pcm_packet(&peer1);
                    assert_eq!(&pcm1[..3], &[0x40, 0, 0]);
                    now += FPP as u64;
                }
            }

            // Re-enabling valid channels on flow 0 re-registers flow 0 and resumes audio on both flows.
            harness
                .set_channels(flow0_handle, vec![Some(0), Some(1)])
                .await
                .unwrap();
            harness.set_flow_next_ts(flow0_idx, now);
            harness.transmit(now);
            assert!(recv_pcm_packet(&peer0).iter().all(|&b| b == 0));
            assert!(recv_pcm_packet(&peer1).iter().all(|&b| b == 0));
            now += FPP as u64;
            publisher.send_reset().unwrap();
            let mut blk = free_rx.try_recv().unwrap();
            blk.data.fill(0.25);
            publisher.publish(0, FPP, false, blk).unwrap();
            harness.transmit(now);
            assert_eq!(&recv_pcm_packet(&peer0)[..3], &[0x20, 0, 0]);
            assert_eq!(&recv_pcm_packet(&peer1)[..3], &[0x20, 0, 0]);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

            harness.remove_all_flows();
            assert_eq!(count_returned_blocks(&free_rx), POOL_SIZE);
        });
    }

    #[test]
    fn loopback_invalid_config_flow_expires_so_other_flow_recovers_across_resets() {
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        rt.block_on(async {
            let (tx, rx) = mpsc::sync_channel(32);
            let metrics = Arc::new(Metrics::default());
            let publisher = Publisher {
                tx,
                metrics: metrics.clone(),
            };
            let adapter = Adapter::new(CHANNELS, 16, FPP, rx, metrics.clone()).unwrap();
            let (_free_tx, free_rx) = make_pool();

            let mut harness = LoopbackTransmitterHarness::new(
                SAMPLE_RATE,
                CHANNELS,
                Box::new(NativeSource(adapter)),
            );
            let bad_peer = bind_loopback_peer();
            bad_peer
                .set_read_timeout(Some(Duration::from_millis(30)))
                .unwrap();
            let good_peer = bind_loopback_peer();
            let bad_idx = harness
                .add_unicast_flow(
                    bad_peer.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            let good_idx = harness
                .add_unicast_flow(
                    good_peer.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            assert!(
                bad_idx < good_idx,
                "invalid flow must be visited before valid flow in transmit loop"
            );
            let mut now = 0u64;
            harness.set_flow_next_ts(bad_idx, now);
            harness.set_flow_next_ts(good_idx, now);

            // Register both flows on Adapter before injecting invalid configuration on flow 0.
            harness.transmit(now);
            assert!(recv_pcm_packet(&bad_peer).iter().all(|&b| b == 0));
            assert!(recv_pcm_packet(&good_peer).iter().all(|&b| b == 0));
            now += FPP as u64;

            // Corrupt flow 0's sample width so Adapter::prepare rejects it as InvalidConfiguration.
            harness.set_flow_bytes_per_sample(bad_idx, 2);

            // First transmit hits InvalidConfiguration on flow 0: records Fault 5 and detaches/expires flow 0.
            harness.transmit(now);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 5);
            assert_eq!(harness.flow_expired(bad_idx), Some(true));
            assert_eq!(harness.flow_expired(good_idx), Some(false));
            assert!(bad_peer.recv(&mut [0u8; 512]).is_err());
            // Flow 1 received silence on the faulting cycle before reset.
            assert!(recv_pcm_packet(&good_peer).iter().all(|&b| b == 0));
            now += FPP as u64;

            // Across 3 repetitions of send_reset + 2 good blocks, expired flow 0 is skipped and
            // flow 1 recovers with full non-zero 24-bit PCM audio.
            for _ in 0..3 {
                publisher.send_reset().unwrap();
                for blk_idx in 0..2u64 {
                    let mut blk = free_rx.try_recv().unwrap();
                    blk.data.fill(0.5);
                    publisher
                        .publish(blk_idx * FPP as u64, FPP, false, blk)
                        .unwrap();
                }
                for _ in 0..2 {
                    harness.transmit(now);
                    assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
                    assert_eq!(harness.flow_expired(bad_idx), Some(true));
                    assert_eq!(harness.flow_expired(good_idx), Some(false));
                    assert!(bad_peer.recv(&mut [0u8; 512]).is_err());
                    let pcm = recv_pcm_packet(&good_peer);
                    assert_eq!(&pcm[..3], &[0x40, 0, 0]);
                    now += FPP as u64;
                }
            }

            // scan_expired cleans up the expired invalid flow while retaining the valid flow.
            harness.scan_expired().await;
            assert!(!harness.has_flow(bad_idx));
            assert!(harness.has_flow(good_idx));

            harness.remove_all_flows();
            assert_eq!(count_returned_blocks(&free_rx), POOL_SIZE);
        });
    }

    #[test]
    fn loopback_mixed_paused_and_healthy_flows_catchup_and_deferred_queue() {
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        rt.block_on(async {
            let (tx, rx) = mpsc::sync_channel(32);
            let metrics = Arc::new(Metrics::default());
            let publisher = Publisher {
                tx,
                metrics: metrics.clone(),
            };
            // Use a tight queue depth (2 blocks) so publishing 3 blocks exercises #99's deferred
            // queue handling (pending_msg) across in-flight multi-flow RTP catch-up rounds.
            let adapter = Adapter::new(CHANNELS, 2, FPP, rx, metrics.clone()).unwrap();
            let (_free_tx, free_rx) = make_pool();

            let mut harness = LoopbackTransmitterHarness::new(
                SAMPLE_RATE,
                CHANNELS,
                Box::new(NativeSource(adapter)),
            );
            let paused_peer = bind_loopback_peer();
            paused_peer
                .set_read_timeout(Some(Duration::from_millis(30)))
                .unwrap();
            let healthy_peer1 = bind_loopback_peer();
            let healthy_peer2 = bind_loopback_peer();

            let paused_idx = harness
                .add_unicast_flow(
                    paused_peer.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            let healthy1_idx = harness
                .add_unicast_flow(
                    healthy_peer1.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            let healthy2_idx = harness
                .add_multicast_flow(
                    healthy_peer2.local_addr().unwrap().port(),
                    vec![Some(0), Some(1)],
                    FPP,
                )
                .await
                .unwrap();
            let paused_handle = harness.flow_handle(paused_idx).unwrap();
            let mut now = 0u64;
            harness.set_flow_next_ts(paused_idx, now);
            harness.set_flow_next_ts(healthy1_idx, now);
            harness.set_flow_next_ts(healthy2_idx, now);

            // Register all 3 flows, then pause flow 0 (empty channel mapping).
            harness.transmit(now);
            assert!(recv_pcm_packet(&paused_peer).iter().all(|&b| b == 0));
            assert!(recv_pcm_packet(&healthy_peer1).iter().all(|&b| b == 0));
            assert!(recv_pcm_packet(&healthy_peer2).iter().all(|&b| b == 0));
            now += FPP as u64;

            harness.set_channels(paused_handle, vec![]).await.unwrap();
            // Give the paused flow an earlier next_ts than healthy flows to verify selection skips it.
            harness.set_flow_next_ts(paused_idx, 0);

            // Publish 2 distinct blocks into a depth-2 queue and catch up 2 RTP timestamps
            // in a single transmit() call while flow 0 is paused with an earlier next_ts.
            let amplitudes = [0.25f32, 0.5f32, 0.75f32];
            let expected_hi = [0x20u8, 0x40u8, 0x60u8];
            for idx in 0..2 {
                let mut blk = free_rx.try_recv().unwrap();
                blk.data.fill(amplitudes[idx]);
                publisher
                    .publish(idx as u64 * FPP as u64, FPP, false, blk)
                    .unwrap();
            }

            // Advance now by 2 * FPP so healthy1 and healthy2 each catch up 2 rounds in timestamp order.
            now += FPP as u64;
            harness.transmit(now);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
            assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
            assert_eq!(harness.flow_expired(paused_idx), Some(false));
            assert_eq!(harness.flow_expired(healthy1_idx), Some(false));
            assert_eq!(harness.flow_expired(healthy2_idx), Some(false));
            assert!(paused_peer.recv(&mut [0u8; 512]).is_err());

            for &hi in &expected_hi[..2] {
                let pcm1 = recv_pcm_packet(&healthy_peer1);
                let pcm2 = recv_pcm_packet(&healthy_peer2);
                assert_eq!(&pcm1[..3], &[hi, 0, 0]);
                assert_eq!(&pcm2[..3], &[hi, 0, 0]);
            }

            // Publish and transmit the 3rd block cleanly to both healthy flows while flow 0 stays paused.
            let mut blk = free_rx.try_recv().unwrap();
            blk.data.fill(amplitudes[2]);
            publisher.publish(2 * FPP as u64, FPP, false, blk).unwrap();
            now += FPP as u64;
            harness.transmit(now);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);
            assert!(paused_peer.recv(&mut [0u8; 512]).is_err());
            assert_eq!(
                &recv_pcm_packet(&healthy_peer1)[..3],
                &[expected_hi[2], 0, 0]
            );
            assert_eq!(
                &recv_pcm_packet(&healthy_peer2)[..3],
                &[expected_hi[2], 0, 0]
            );

            // Unpause flow 0 and verify all 3 flows stream cleanly after reset with zero leaked blocks.
            harness
                .set_channels(paused_handle, vec![Some(0), Some(1)])
                .await
                .unwrap();
            now += FPP as u64;
            harness.set_flow_next_ts(paused_idx, now);
            harness.transmit(now);
            assert!(recv_pcm_packet(&paused_peer).iter().all(|&b| b == 0));
            assert!(recv_pcm_packet(&healthy_peer1).iter().all(|&b| b == 0));
            assert!(recv_pcm_packet(&healthy_peer2).iter().all(|&b| b == 0));

            publisher.send_reset().unwrap();
            let mut blk = free_rx.try_recv().unwrap();
            blk.data.fill(0.5);
            publisher.publish(0, FPP, false, blk).unwrap();
            now += FPP as u64;
            harness.transmit(now);
            assert_eq!(&recv_pcm_packet(&paused_peer)[..3], &[0x40, 0, 0]);
            assert_eq!(&recv_pcm_packet(&healthy_peer1)[..3], &[0x40, 0, 0]);
            assert_eq!(&recv_pcm_packet(&healthy_peer2)[..3], &[0x40, 0, 0]);
            assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

            harness.remove_all_flows();
            assert_eq!(count_returned_blocks(&free_rx), POOL_SIZE);
        });
    }

    #[test]
    fn loopback_live_set_channels_updates_in_place_without_eviction_or_silence() {
        const TEST_CHANNELS: usize = 4;
        const TEST_FPP: usize = 48;
        const BLOCK_FRAMES: usize = 480;
        const TEST_POOL_BLOCKS: usize = 32;
        // Distinct per-channel 24-bit PCM amplitudes so each channel is uniquely identifiable.
        const CH_AMPS: [f32; TEST_CHANNELS] = [0.125, 0.25, 0.5, 0.75];

        let recv_var_pcm = |peer: &UdpSocket, expected_channels: usize| -> Vec<u8> {
            let mut buf = vec![0u8; 2048];
            let n = peer
                .recv(&mut buf)
                .expect("expected loopback UDP AoIP packet");
            assert_eq!(n, 9 + TEST_FPP * expected_channels * 3);
            buf.truncate(n);
            buf[9..].to_vec()
        };
        let decode_s24_be = |bytes: &[u8]| -> f32 {
            let raw =
                ((bytes[0] as i32) << 24 | (bytes[1] as i32) << 16 | (bytes[2] as i32) << 8) >> 8;
            (raw as f32) / 8_388_608.0
        };
        let assert_channels = |pcm: &[u8], expected: &[usize], label: &str| {
            let nch = expected.len();
            assert_eq!(
                pcm.len(),
                TEST_FPP * nch * 3,
                "{label}: unexpected payload len"
            );
            for (slot, &ch) in expected.iter().enumerate() {
                let off = slot * 3;
                let sample = decode_s24_be(&pcm[off..off + 3]);
                assert!(
                    (sample - CH_AMPS[ch]).abs() < 1e-4,
                    "{label}: slot {slot} (ch {ch}) got {sample}, expected {}",
                    CH_AMPS[ch]
                );
            }
        };

        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        rt.block_on(async {
            for prebuffer_frames in [960usize, 4800usize] {
                let (tx, rx) = mpsc::sync_channel(TEST_POOL_BLOCKS);
                let metrics = Arc::new(Metrics::default());
                let publisher = Publisher {
                    tx,
                    metrics: metrics.clone(),
                };
                let adapter = Adapter::new(
                    TEST_CHANNELS,
                    TEST_POOL_BLOCKS,
                    prebuffer_frames,
                    rx,
                    metrics.clone(),
                )
                .unwrap();
                let prebuffer_blocks = prebuffer_frames / BLOCK_FRAMES;
                let pool_blocks = prebuffer_blocks + 2;
                let (free_tx, free_rx) = mpsc::sync_channel(pool_blocks);
                for _ in 0..pool_blocks {
                    free_tx
                        .send(Box::new(Block {
                            channels: TEST_CHANNELS,
                            data: vec![0.0; BLOCK_FRAMES * TEST_CHANNELS],
                            recycle: free_tx.clone(),
                        }))
                        .unwrap();
                }

                let mut harness = LoopbackTransmitterHarness::new(
                    SAMPLE_RATE,
                    TEST_CHANNELS,
                    Box::new(NativeSource(adapter)),
                );
                let peer = bind_loopback_peer();
                let flow_idx = harness
                    .add_unicast_flow(
                        peer.local_addr().unwrap().port(),
                        vec![Some(0), Some(1)],
                        TEST_FPP,
                    )
                    .await
                    .unwrap();
                let handle = harness.flow_handle(flow_idx).unwrap();

                let mut now = 0u64;
                harness.set_flow_next_ts(flow_idx, now);

                // Register flow on Adapter at tick 0 (initial silence packet before blocks arrive).
                harness.transmit(now);
                assert!(recv_var_pcm(&peer, 2).iter().all(|&b| b == 0));
                now += TEST_FPP as u64;

                // Publish enough 480-frame blocks to fill the prebuffer plus 2 cadence blocks.
                let mut next_in = 0u64;
                let fill_block = |blk: &mut Block| {
                    for f in 0..BLOCK_FRAMES {
                        for c in 0..TEST_CHANNELS {
                            blk.data[f * TEST_CHANNELS + c] = CH_AMPS[c];
                        }
                    }
                };
                for _ in 0..pool_blocks {
                    let mut blk = free_rx.try_recv().unwrap();
                    fill_block(&mut blk);
                    publisher
                        .publish(next_in, BLOCK_FRAMES, false, blk)
                        .unwrap();
                    next_in += BLOCK_FRAMES as u64;
                }

                // Stream 13 ticks (1 full 480-frame block + 3 packets into the next block)
                // so we are in steady state mid-block with prebuffer queued.
                for _ in 0..13usize {
                    harness.transmit(now);
                    let pcm = recv_var_pcm(&peer, 2);
                    assert_channels(&pcm, &[0, 1], "pre-edit");
                    now += TEST_FPP as u64;
                    while let Ok(mut blk) = free_rx.try_recv() {
                        fill_block(&mut blk);
                        publisher
                            .publish(next_in, BLOCK_FRAMES, false, blk)
                            .unwrap();
                        next_in += BLOCK_FRAMES as u64;
                    }
                }

                // Snapshot silence count and confirm no blocks are sitting in free_rx before edit.
                let silence_before_edit = metrics.silence_packets.load(Ordering::Relaxed);
                assert!(
                    free_rx.try_recv().is_err(),
                    "prebuffer={prebuffer_frames}: expected 0 idle blocks mid-block before edit"
                );

                // Perform live non-empty Dante SetChannels edit (remap & expand to channels [2, 3, 0]).
                harness
                    .set_channels(handle, vec![Some(2), Some(3), Some(0)])
                    .await
                    .unwrap();

                // 0 queued blocks must be evicted by SetChannels.
                let mut evicted = 0usize;
                while free_rx.try_recv().is_ok() {
                    evicted += 1;
                }
                assert_eq!(
                    evicted, 0,
                    "prebuffer={prebuffer_frames}: live non-empty SetChannels must evict 0 queued blocks"
                );

                // Very first transmitted packet after SetChannels must carry the new channels
                // immediately with 0 silence packets.
                harness.transmit(now);
                let update_pcm = recv_var_pcm(&peer, 3);
                assert_channels(&update_pcm, &[2, 3, 0], "update tick");
                assert_eq!(
                    metrics.silence_packets.load(Ordering::Relaxed),
                    silence_before_edit,
                    "prebuffer={prebuffer_frames}: update tick must emit 0 silence packets"
                );
                now += TEST_FPP as u64;

                // Continue streaming for 30 more ticks (30 ms / 3 producer blocks) to confirm
                // 0 silence packets, 0 underflows, and continuous updated channel audio.
                for _ in 0..30 {
                    while let Ok(mut blk) = free_rx.try_recv() {
                        fill_block(&mut blk);
                        publisher
                            .publish(next_in, BLOCK_FRAMES, false, blk)
                            .unwrap();
                        next_in += BLOCK_FRAMES as u64;
                    }
                    harness.transmit(now);
                    let pcm = recv_var_pcm(&peer, 3);
                    assert_channels(&pcm, &[2, 3, 0], "post-edit");
                    now += TEST_FPP as u64;
                }

                assert_eq!(
                    metrics.silence_packets.load(Ordering::Relaxed),
                    silence_before_edit,
                    "prebuffer={prebuffer_frames}: expected 0 silence packets after live SetChannels"
                );
                assert_eq!(metrics.underflows.load(Ordering::Acquire), 0);
                assert_eq!(metrics.overflows.load(Ordering::Acquire), 0);
                assert_eq!(metrics.fault.load(Ordering::Acquire), 0);

                // Teardown must recycle all allocated blocks cleanly.
                harness.remove_all_flows();
                assert_eq!(count_returned_blocks(&free_rx), pool_blocks);
            }
        });
    }
}
